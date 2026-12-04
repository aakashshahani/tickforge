#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "tickforge/itch.hpp"

using namespace tickforge;

namespace {

// Minimal ITCH encoder for tests: big-endian fields, 2-byte length prefix.
struct Msg {
  std::vector<std::uint8_t> b;
  Msg(char type, std::uint16_t locate, std::uint64_t ts) {
    b.push_back(static_cast<std::uint8_t>(type));
    u16(locate);
    u16(0);  // tracking number
    for (int i = 5; i >= 0; --i) b.push_back(static_cast<std::uint8_t>(ts >> (8 * i)));
  }
  Msg& u8(std::uint8_t v) { b.push_back(v); return *this; }
  Msg& u16(std::uint16_t v) { u8(v >> 8); return u8(v & 0xff); }
  Msg& u32(std::uint32_t v) { u16(v >> 16); return u16(v & 0xffff); }
  Msg& u64(std::uint64_t v) { u32(v >> 32); return u32(v & 0xffffffff); }
  Msg& sym(const std::string& s) {
    for (int i = 0; i < 8; ++i) u8(i < static_cast<int>(s.size()) ? s[i] : ' ');
    return *this;
  }
  void append_to(std::vector<std::uint8_t>& out) const {
    out.push_back(static_cast<std::uint8_t>(b.size() >> 8));
    out.push_back(static_cast<std::uint8_t>(b.size() & 0xff));
    out.insert(out.end(), b.begin(), b.end());
  }
};

struct Seen : itch::NullHandler {
  std::vector<std::string> log;
  void on_stock(const itch::Header& h, const std::string& s, std::uint32_t lot) {
    log.push_back("R " + std::to_string(h.locate) + " " + s + " " + std::to_string(lot));
  }
  void on_add(const itch::Header& h, OrderId id, Side s, Qty q, Price p) {
    log.push_back("A " + std::to_string(h.ts) + " " + std::to_string(id) +
                  (s == Side::Buy ? " B " : " S ") + std::to_string(q) + " " + std::to_string(p));
  }
  void on_executed(const itch::Header&, OrderId id, Qty q, std::uint64_t match) {
    log.push_back("E " + std::to_string(id) + " " + std::to_string(q) + " " + std::to_string(match));
  }
  void on_cancel(const itch::Header&, OrderId id, Qty q) {
    log.push_back("X " + std::to_string(id) + " " + std::to_string(q));
  }
  void on_delete(const itch::Header&, OrderId id) { log.push_back("D " + std::to_string(id)); }
  void on_replace(const itch::Header&, OrderId a, OrderId b, Qty q, Price p) {
    log.push_back("U " + std::to_string(a) + " " + std::to_string(b) + " " + std::to_string(q) +
                  " " + std::to_string(p));
  }
};

std::vector<std::uint8_t> sample_feed() {
  std::vector<std::uint8_t> feed;
  Msg('R', 7, 1).sym("AAPL").u8('Q').u8('N').u32(100).u8('N').u8('C').u16(0x5a20)
      .u8('P').u8('N').u8('N').u8('1').u8('N').u32(0).u8('N').append_to(feed);
  // 9:30:00 exactly, in nanoseconds since midnight
  const std::uint64_t open = 34'200'000'000'000ull;
  Msg('A', 7, open).u64(42).u8('B').u32(300).sym("AAPL").u32(1'650'000).append_to(feed);
  Msg('E', 7, open + 5).u64(42).u32(100).u64(9001).append_to(feed);
  Msg('X', 7, open + 6).u64(42).u32(50).append_to(feed);
  Msg('U', 7, open + 7).u64(42).u64(43).u32(150).u32(1'650'100).append_to(feed);
  Msg('D', 7, open + 8).u64(43).append_to(feed);
  return feed;
}

}  // namespace

TEST_CASE("decodes the book-building messages field by field") {
  auto feed = sample_feed();
  Seen h;
  itch::Stats st;
  std::size_t used = itch::parse(feed.data(), feed.size(), h, st);
  CHECK(used == feed.size());
  CHECK(st.size_mismatches == 0);
  REQUIRE(h.log.size() == 6);
  CHECK(h.log[0] == "R 7 AAPL 100");
  CHECK(h.log[1] == "A 34200000000000 42 B 300 1650000");  // $165.00
  CHECK(h.log[2] == "E 42 100 9001");
  CHECK(h.log[3] == "X 42 50");
  CHECK(h.log[4] == "U 42 43 150 1650100");
  CHECK(h.log[5] == "D 43");
}

TEST_CASE("leaves a message split across reads for the next call") {
  auto feed = sample_feed();
  for (std::size_t cut = 1; cut < feed.size(); ++cut) {
    Seen h;
    itch::Stats st;
    std::vector<std::uint8_t> buf(feed.begin(), feed.begin() + cut);
    std::size_t used = itch::parse(buf.data(), buf.size(), h, st);
    // feed the rest, starting from where the first call stopped
    buf.erase(buf.begin(), buf.begin() + used);
    buf.insert(buf.end(), feed.begin() + cut, feed.end());
    itch::parse(buf.data(), buf.size(), h, st);
    REQUIRE(h.log.size() == 6);
    CHECK(st.messages == 6);
  }
}

TEST_CASE("skips unknown message types by their length") {
  std::vector<std::uint8_t> feed;
  Msg('Z', 1, 1).u32(0xdeadbeef).u32(1).append_to(feed);  // not a real ITCH type
  Msg('D', 1, 2).u64(5).append_to(feed);
  Seen h;
  itch::Stats st;
  itch::parse(feed.data(), feed.size(), h, st);
  REQUIRE(h.log.size() == 1);
  CHECK(h.log[0] == "D 5");
}
