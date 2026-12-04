// Matching engine benchmark: throughput and per-order latency percentiles.
//
// The order flow is generated up front so the timed loop only measures the engine.
// It is roughly shaped like a real book: most orders are passive and land within a few
// ticks of the mid, about a third of traffic is cancels, and some orders cross the
// spread and trade. The mid drifts as a random walk so levels keep being created and
// emptied.
//
//   ./bench_match [orders=5000000] [seed=1]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "tickforge/matching_engine.hpp"

using namespace tickforge;
using Clock = std::chrono::steady_clock;

namespace {

struct Counter {
  std::uint64_t trades = 0, accepts = 0, cancels = 0, rejects = 0;
  void on_accept(OrderId, Side, Price, Qty) { ++accepts; }
  void on_trade(OrderId, OrderId, Side, Price, Qty) { ++trades; }
  void on_cancel(OrderId, Qty, Reason) { ++cancels; }
  void on_reject(OrderId, Reason) { ++rejects; }
};

struct Op {
  bool cancel;
  NewOrder order;
};

std::vector<Op> make_flow(std::size_t n, std::uint32_t seed) {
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
    bool aggressive = rng() % 10 == 0;
    Price off = (1 + depth(rng)) * tick;
    if (aggressive) off = -tick * static_cast<Price>(rng() % 3);  // at or through the touch
    o.price = o.side == Side::Buy ? mid - off : mid + off;
    ops.push_back({false, o});
    if (!aggressive) resting.push_back(o.id);
  }
  return ops;
}

}  // namespace

int main(int argc, char** argv) {
  const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 5'000'000;
  const std::uint32_t seed = argc > 2 ? std::atoi(argv[2]) : 1;
  auto ops = make_flow(n, seed);

  // pass 1: raw throughput, nothing but the engine in the loop
  double secs;
  Counter c;
  {
    MatchingEngine<Counter> e(c, 1 << 22);
    auto t0 = Clock::now();
    for (const Op& op : ops) {
      if (op.cancel) e.cancel(op.order.id); else e.submit(op.order);
    }
    secs = std::chrono::duration<double>(Clock::now() - t0).count();
  }

  // pass 2: time every operation individually (adds the clock's own ~20 ns)
  std::vector<std::uint32_t> ns(ops.size());
  {
    Counter c2;
    MatchingEngine<Counter> e(c2, 1 << 22);
    for (std::size_t i = 0; i < ops.size(); ++i) {
      auto t0 = Clock::now();
      if (ops[i].cancel) e.cancel(ops[i].order.id); else e.submit(ops[i].order);
      ns[i] = static_cast<std::uint32_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    }
  }
  std::sort(ns.begin(), ns.end());
  auto pct = [&](double p) { return ns[std::min(ns.size() - 1, static_cast<std::size_t>(p * ns.size()))]; };

  std::printf("orders:      %zu (%llu trades, %llu rested, %llu cancels/unfilled)\n", n,
              (unsigned long long)c.trades, (unsigned long long)c.accepts,
              (unsigned long long)c.cancels);
  std::printf("throughput:  %.1f million ops/s (%.0f ns per op)\n", n / secs / 1e6, secs / n * 1e9);
  std::printf("latency ns:  p50 %u  p90 %u  p99 %u  p99.9 %u  max %u\n", pct(0.50), pct(0.90),
              pct(0.99), pct(0.999), ns.back());
  return 0;
}
