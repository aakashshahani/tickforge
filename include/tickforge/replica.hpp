#pragma once
// A matching engine driven by journal records, which folds every event it produces into a
// running hash. Two replicas that applied the same records have the same hash, and any
// divergence (a different trade, a different order resting) changes it, so "the backup is
// an exact copy of the primary" is something we can check rather than hope.
#include <cstdint>

#include "journal.hpp"
#include "matching_engine.hpp"

namespace tickforge {

struct HashingListener {
  std::uint64_t hash = 0x6A09E667F3BCC908ull;
  std::uint64_t events = 0, trades = 0;

  void mix(std::uint64_t v) {
    // splitmix64 finaliser over (hash ^ v): cheap, and every bit of v reaches every bit
    std::uint64_t z = (hash ^ v) + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    hash = z ^ (z >> 31);
    ++events;
  }
  void on_accept(OrderId id, Side s, Price p, Qty q) {
    mix(1), mix(id), mix(static_cast<std::uint64_t>(s)), mix(static_cast<std::uint64_t>(p)), mix(q);
  }
  void on_trade(OrderId maker, OrderId taker, Side s, Price p, Qty q) {
    ++trades;
    mix(2), mix(maker), mix(taker), mix(static_cast<std::uint64_t>(s)), mix(static_cast<std::uint64_t>(p)), mix(q);
  }
  void on_cancel(OrderId id, Qty left, Reason r) { mix(3), mix(id), mix(left), mix(static_cast<std::uint64_t>(r)); }
  void on_reject(OrderId id, Reason r) { mix(4), mix(id), mix(static_cast<std::uint64_t>(r)); }
  void on_reduce(OrderId id, Qty by, Qty left) { mix(5), mix(id), mix(by), mix(left); }
};

class Replica {
 public:
  explicit Replica(std::size_t max_orders = 1 << 20) : engine_(out_, max_orders) {}

  void apply(const journal::Record& r) {
    switch (r.type) {
      case journal::Type::New:
        engine_.submit(NewOrder{r.order_id, r.side, r.price, r.qty, r.tif, r.market != 0, r.owner, r.self_trade});
        break;
      case journal::Type::Cancel:
        engine_.cancel(r.order_id);
        break;
      case journal::Type::Modify:
        engine_.modify(r.order_id, r.price, r.qty);
        break;
    }
    applied_ = r.seq;
  }

  std::uint64_t hash() const { return out_.hash; }
  std::uint64_t applied() const { return applied_; }
  std::uint64_t trades() const { return out_.trades; }
  const OrderBook& book() const { return engine_.book(); }

 private:
  HashingListener out_;
  MatchingEngine<HashingListener> engine_;
  std::uint64_t applied_ = 0;
};

}  // namespace tickforge
