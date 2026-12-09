// Matching engine benchmark: throughput and per-order latency percentiles.
//
// The order flow (bench/flow.hpp, shared with bench_compare) is limit orders and cancels,
// generated up front so the timed loop only measures the engine.
//
//   ./bench_match [orders=5000000] [seed=1]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "flow.hpp"
#include "tickforge/matching_engine.hpp"

using namespace tickforge;
using bench::Op;
using Clock = std::chrono::steady_clock;

namespace {

struct Counter {
  std::uint64_t trades = 0, accepts = 0, cancels = 0, rejects = 0;
  void on_accept(OrderId, Side, Price, Qty) { ++accepts; }
  void on_trade(OrderId, OrderId, Side, Price, Qty) { ++trades; }
  void on_cancel(OrderId, Qty, Reason) { ++cancels; }
  void on_reject(OrderId, Reason) { ++rejects; }
};

}  // namespace

int main(int argc, char** argv) {
  const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 5'000'000;
  const std::uint32_t seed = argc > 2 ? std::atoi(argv[2]) : 1;
  auto ops = bench::make_flow(n, seed);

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
