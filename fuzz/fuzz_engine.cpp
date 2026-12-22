// Fuzz target: arbitrary bytes decoded as a stream of orders, cancels and modifies for the
// matching engine. After every command the book has to be sane: never crossed, every
// level holding size, and every trade at a price both sides would accept, never between two
// orders of one owner.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#include "tickforge/matching_engine.hpp"

using namespace tickforge;

namespace {

// ids 1 to 64 belong to three owners and to nobody
OwnerId owner_of(OrderId id) { return static_cast<OwnerId>(id % 4); }

struct Check {
  Side taker_side{};
  Price taker_limit = 0;
  bool taker_market = false;
  void on_accept(OrderId, Side, Price, Qty) {}
  void on_trade(OrderId maker, OrderId taker, Side s, Price px, Qty q) {
    if (owner_of(maker) && owner_of(maker) == owner_of(taker)) __builtin_trap();  // a self-trade
    if (q == 0 || px <= 0) __builtin_trap();
    // a limit taker never trades worse than its limit
    if (!taker_market && (s == Side::Buy ? px > taker_limit : px < taker_limit)) __builtin_trap();
  }
  void on_cancel(OrderId, Qty, Reason) {}
  void on_reject(OrderId, Reason) {}
};

template <class T>
T take(const std::uint8_t*& p, const std::uint8_t* end) {
  T v{};
  const std::size_t n = std::min<std::size_t>(sizeof v, static_cast<std::size_t>(end - p));
  std::memcpy(&v, p, n);
  p += n;
  return v;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  auto check = std::make_unique<Check>();
  auto engine = std::make_unique<MatchingEngine<Check>>(*check, 64);
  const std::uint8_t* p = data;
  const std::uint8_t* end = data + size;
  while (p < end) {
    const auto op = take<std::uint8_t>(p, end);
    // a small id space, so cancels and modifies often hit live orders
    const OrderId id = take<std::uint8_t>(p, end) % 64 + 1;
    // prices mostly in a narrow band so orders actually meet, sometimes anywhere at all
    const auto raw = take<std::int32_t>(p, end);
    const Price px = op & 0x80 ? static_cast<Price>(raw) : 1'000'000 + (raw % 50) * 100;
    const Qty qty = take<std::uint16_t>(p, end);
    switch (op % 6) {
      case 0:
      case 1:
      case 2: {
        NewOrder o{id, op & 1 ? Side::Sell : Side::Buy, px, qty};
        o.tif = static_cast<TimeInForce>((op >> 2) % 3);
        o.market = (op >> 4) % 5 == 0;
        o.owner = owner_of(id);
        o.self_trade = op & 0x20 ? SelfTrade::CancelResting : SelfTrade::CancelIncoming;
        check->taker_side = o.side;
        check->taker_limit = px;
        check->taker_market = o.market;
        engine->submit(o);
        break;
      }
      case 3:
        engine->cancel(id);
        break;
      default:
        check->taker_limit = px;
        check->taker_market = false;
        engine->modify(id, px, qty);
        break;
    }
    const OrderBook& b = engine->book();
    if (b.has_bid() && b.has_ask() && b.best_bid() >= b.best_ask()) __builtin_trap();  // crossed
    for (Side s : {Side::Buy, Side::Sell}) {
      for (std::size_t i = 0; i < b.depth(s); ++i) {
        if (b.level(s, i).total == 0) __builtin_trap();
      }
    }
  }
  return 0;
}
