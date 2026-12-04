// Fuzz target: arbitrary bytes as lines of a Coinbase recording, through the A/B reader
// into level books. Malformed JSON, wrong types, huge or odd numbers, out-of-order
// sequences, connections flapping: the reader must reject or survive all of it.
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "tickforge/coinbase.hpp"

using namespace tickforge;

namespace {

struct Books : coinbase::NullHandler {
  std::map<std::string, LevelBook, std::less<>> books;
  LevelBook& book(std::string_view id) {
    auto it = books.find(id);
    if (it == books.end()) it = books.emplace(std::string(id), LevelBook{}).first;
    return it->second;
  }
  void on_snapshot(std::string_view id) { book(id).clear(); }
  void on_level(std::string_view id, Side s, Price p, Size n) { book(id).set(s, p, n); }
  void on_trade(std::string_view, Price p, Size n, Side, std::uint64_t) {
    if (p < 0 || n < 0) __builtin_trap();  // parsed numbers are never negative
  }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  auto h = std::make_unique<Books>();
  coinbase::Reader<Books> reader(*h);
  const char* p = reinterpret_cast<const char*>(data);
  std::size_t start = 0;
  for (std::size_t i = 0; i <= size; ++i) {
    if (i == size || p[i] == '\n') {
      if (i > start) reader.line(p + start, i - start);
      start = i + 1;
    }
  }
  return 0;
}
