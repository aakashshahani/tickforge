// Fuzz target: arbitrary bytes as an ITCH 5.0 stream, applied to real order books the way
// tools/itch_replay.cpp does. Garbage lengths, unknown references, duplicate ids, absurd
// prices and quantities: none of it may crash, read out of bounds, or overflow.
#include <cstddef>
#include <cstdint>
#include <memory>

#include "tickforge/itch.hpp"
#include "tickforge/order_book.hpp"

using namespace tickforge;

namespace {

struct Books : itch::NullHandler {
  static constexpr int kBooks = 8;  // locate codes fold onto a few books
  std::unique_ptr<OrderBook> books[kBooks];
  OrderBook& book(std::uint16_t locate) {
    auto& b = books[locate % kBooks];
    if (!b) b = std::make_unique<OrderBook>(16);
    return *b;
  }
  void on_add(const itch::Header& h, OrderId ref, Side s, Qty q, Price px) { book(h.locate).add(ref, s, px, q); }
  void on_executed(const itch::Header& h, OrderId ref, Qty q, std::uint64_t) { book(h.locate).reduce(ref, q); }
  void on_executed_at(const itch::Header& h, OrderId ref, Qty q, std::uint64_t, Price) {
    book(h.locate).reduce(ref, q);
  }
  void on_cancel(const itch::Header& h, OrderId ref, Qty q) { book(h.locate).reduce(ref, q); }
  void on_delete(const itch::Header& h, OrderId ref) { book(h.locate).remove(ref); }
  void on_replace(const itch::Header& h, OrderId old_ref, OrderId new_ref, Qty q, Price px) {
    OrderBook& b = book(h.locate);
    const Order* o = b.find(old_ref);
    if (!o) return;
    const Side s = o->side;
    b.remove(old_ref);
    b.add(new_ref, s, px, q);
  }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  auto h = std::make_unique<Books>();
  itch::Stats stats;
  const std::size_t used = itch::parse(data, size, *h, stats);
  if (used > size) __builtin_trap();  // the parser may never claim more than it was given
  // whatever happened, the books must still answer sensibly
  for (auto& b : h->books) {
    if (!b) continue;
    for (Side s : {Side::Buy, Side::Sell}) {
      std::uint64_t sum = 0;
      for (std::size_t i = 0; i < b->depth(s); ++i) sum += b->level(s, i).total;
      if (b->depth(s) && sum == 0) __builtin_trap();  // a level that exists holds something
    }
  }
  return 0;
}
