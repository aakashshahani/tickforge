// The synthetic order flow both benchmarks run, so their numbers describe the same thing.
//
// Generated up front, so a timed loop only measures the book. Only limit orders (Day) and
// cancels: most orders are passive and land a geometric number of ticks behind the touch,
// 1 in 10 is priced at or through the touch and trades, and 1 in 3 operations cancels a
// random resting order while there is one. The mid drifts as a random walk so levels keep
// being created and emptied.
#pragma once

#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

#include "tickforge/matching_engine.hpp"

namespace tickforge::bench {

struct Op {
  bool cancel;
  NewOrder order;
};

inline std::vector<Op> make_flow(std::size_t n, std::uint32_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<Op> ops;
  ops.reserve(n);
  std::vector<OrderId> resting;  // ids we might cancel later
  Price mid = 100 * kPriceScale;
  const Price tick = 100;  // one cent
  OrderId next = 1;
  std::geometric_distribution<int> depth(0.35);
  for (std::size_t i = 0; i < n; ++i) {
    if (rng() % 64 == 0) mid += (rng() % 2 ? tick : -tick);
    if (!resting.empty() && rng() % 3 == 0) {
      std::size_t k = rng() % resting.size();
      ops.push_back({true, NewOrder{resting[k], Side::Buy, 0, 0}});
      resting[k] = resting.back();
      resting.pop_back();
      continue;
    }
    NewOrder o;
    o.id = next++;
    o.side = rng() % 2 ? Side::Buy : Side::Sell;
    o.qty = 100 * (1 + rng() % 5);
    const bool aggressive = rng() % 10 == 0;
    Price off = (1 + depth(rng)) * tick;
    if (aggressive) off = -tick * static_cast<Price>(rng() % 3);  // at or through the touch
    o.price = o.side == Side::Buy ? mid - off : mid + off;
    ops.push_back({false, o});
    if (!aggressive) resting.push_back(o.id);
  }
  return ops;
}

}  // namespace tickforge::bench
