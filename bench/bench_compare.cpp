// The engine against the order book most people would write first: a std::map of price
// levels, each a std::list of orders, and a hash map from order id to its place in a list.
// Both get the same order flow and must produce exactly the same events (checked with
// the same running hash the crash drills use); then they're timed.
//
//   ./bench_compare [orders=5000000] [seed=1]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <random>
#include <unordered_map>
#include <vector>

#include "tickforge/replica.hpp"

using namespace tickforge;
using Clock = std::chrono::steady_clock;

namespace {

// ---- the textbook version, same rules as MatchingEngine ----
class MapEngine {
 public:
  explicit MapEngine(HashingListener& out) : out_(out) {}

  void submit(const NewOrder& in) {
    if (in.qty == 0) return out_.on_reject(in.id, Reason::BadQuantity);
    if (!in.market && (in.price <= 0 || in.price >= kMaxPrice)) return out_.on_reject(in.id, Reason::BadPrice);
    if (where_.count(in.id)) return out_.on_reject(in.id, Reason::DuplicateId);
    const Price limit = in.market ? (in.side == Side::Buy ? kMaxPrice - 1 : 1) : in.price;
    const TimeInForce tif = in.market ? TimeInForce::IOC : in.tif;
    if (tif == TimeInForce::FOK && available(in.side, limit) < in.qty) {
      return out_.on_cancel(in.id, in.qty, Reason::CannotFillInFull);
    }
    Qty left = in.side == Side::Buy ? take(asks_, in, limit) : take(bids_, in, limit);
    if (left == 0) return;
    if (tif != TimeInForce::Day) return out_.on_cancel(in.id, left, Reason::Unfilled);
    auto& level = in.side == Side::Buy ? bids_[limit] : asks_[limit];
    level.push_back({in.id, left});
    where_[in.id] = {in.side, limit, std::prev(level.end())};
    out_.on_accept(in.id, in.side, limit, left);
  }

  void cancel(OrderId id) {
    auto it = where_.find(id);
    if (it == where_.end()) return out_.on_reject(id, Reason::UnknownOrder);
    const auto [side, price, pos] = it->second;
    const Qty left = pos->qty;
    if (side == Side::Buy) erase(bids_, price, pos);
    else erase(asks_, price, pos);
    where_.erase(it);
    out_.on_cancel(id, left, Reason::Cancelled);
  }

 private:
  struct Resting {
    OrderId id;
    Qty qty;
  };
  using Level = std::list<Resting>;
  struct Where {
    Side side;
    Price price;
    Level::iterator pos;
  };

  HashingListener& out_;
  std::map<Price, Level, std::greater<>> bids_;  // best (highest) first
  std::map<Price, Level> asks_;                  // best (lowest) first
  std::unordered_map<OrderId, Where> where_;

  template <class Book>
  static void erase(Book& book, Price price, Level::iterator pos) {
    auto lv = book.find(price);
    lv->second.erase(pos);
    if (lv->second.empty()) book.erase(lv);
  }

  template <class Book>
  Qty take(Book& book, const NewOrder& in, Price limit) {
    Qty left = in.qty;
    while (left > 0 && !book.empty()) {
      auto lv = book.begin();
      const bool crosses = in.side == Side::Buy ? lv->first <= limit : lv->first >= limit;
      if (!crosses) break;
      Resting& maker = lv->second.front();
      const Qty q = std::min(left, maker.qty);
      maker.qty -= q;
      left -= q;
      const OrderId maker_id = maker.id;
      const Price px = lv->first;
      if (maker.qty == 0) {
        where_.erase(maker_id);
        lv->second.pop_front();
        if (lv->second.empty()) book.erase(lv);
      }
      out_.on_trade(maker_id, in.id, in.side, px, q);
    }
    return left;
  }

  std::uint64_t available(Side taker, Price limit) const {
    std::uint64_t sum = 0;
    auto add = [&](const auto& book) {
      for (const auto& [px, lv] : book) {
        if (taker == Side::Buy ? px > limit : px < limit) break;
        for (const auto& o : lv) sum += o.qty;
      }
    };
    if (taker == Side::Buy) add(asks_);
    else add(bids_);
    return sum;
  }
};

// ---- the same order flow as bench_match ----
struct Op {
  bool cancel;
  NewOrder order;
};

std::vector<Op> make_flow(std::size_t n, std::uint32_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<Op> ops;
  ops.reserve(n);
  std::vector<OrderId> resting;
  Price mid = 100 * kPriceScale;
  const Price tick = 100;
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
    if (aggressive) off = -tick * static_cast<Price>(rng() % 3);
    o.price = o.side == Side::Buy ? mid - off : mid + off;
    ops.push_back({false, o});
    if (!aggressive) resting.push_back(o.id);
  }
  return ops;
}

struct Result {
  double secs = 0;
  std::uint64_t hash = 0, trades = 0;
  std::vector<std::uint32_t> ns;
  std::vector<std::uint32_t> by_kind[3];  // resting order, order that traded, cancel
};

template <class Engine, class Make>
Result measure(const std::vector<Op>& ops, Make make) {
  Result r;
  {
    HashingListener out;
    auto e = make(out);
    const auto t0 = Clock::now();
    for (const Op& op : ops) {
      if (op.cancel) e->cancel(op.order.id);
      else e->submit(op.order);
    }
    r.secs = std::chrono::duration<double>(Clock::now() - t0).count();
    r.hash = out.hash;
    r.trades = out.trades;
  }
  {
    HashingListener out;
    auto e = make(out);
    r.ns.resize(ops.size());
    for (std::size_t i = 0; i < ops.size(); ++i) {
      const std::uint64_t before = out.trades;
      const auto t0 = Clock::now();
      if (ops[i].cancel) e->cancel(ops[i].order.id);
      else e->submit(ops[i].order);
      r.ns[i] = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
      const int kind = ops[i].cancel ? 2 : out.trades != before ? 1 : 0;
      r.by_kind[kind].push_back(r.ns[i]);
    }
    std::sort(r.ns.begin(), r.ns.end());
    for (auto& v : r.by_kind) std::sort(v.begin(), v.end());
  }
  return r;
}

}  // namespace

int main(int argc, char** argv) {
  const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 5'000'000;
  const std::uint32_t seed = argc > 2 ? static_cast<std::uint32_t>(std::atoi(argv[2])) : 1;
  const auto ops = make_flow(n, seed);

  const Result ours = measure<MatchingEngine<HashingListener>>(
      ops, [](HashingListener& out) { return std::make_unique<MatchingEngine<HashingListener>>(out, 1 << 22); });
  const Result map = measure<MapEngine>(ops, [](HashingListener& out) { return std::make_unique<MapEngine>(out); });

  auto pct = [](const Result& r, double p) { return r.ns[std::min(r.ns.size() - 1, static_cast<std::size_t>(p * r.ns.size()))]; };
  std::printf("%zu operations, %llu trades; event streams %s\n\n", n, (unsigned long long)ours.trades,
              ours.hash == map.hash ? "identical" : "DIFFERENT");
  std::printf("%-28s %12s %8s %8s %8s %8s\n", "", "ops/s", "p50 ns", "p99 ns", "p99.9", "max");
  for (const auto& [label, r] : {std::pair{"tickforge engine", &ours}, std::pair{"std::map + std::list book", &map}}) {
    std::printf("%-28s %10.2f M %8u %8u %8u %8u\n", label, n / r->secs / 1e6, pct(*r, 0.5), pct(*r, 0.99),
                pct(*r, 0.999), r->ns.back());
  }
  std::printf("\nmedian by kind of operation (ns):  %-14s %-14s %-14s\n", "rests", "trades", "cancel");
  for (const auto& [label, r] : {std::pair{"tickforge engine", &ours}, std::pair{"std::map + std::list book", &map}}) {
    std::printf("%-34s", label);
    for (const auto& v : r->by_kind) std::printf(" %5u (n=%zu)", v.empty() ? 0 : v[v.size() / 2], v.size());
    std::printf("\n");
  }
  std::printf("\n%.1fx the throughput, %.1fx lower p99\n", map.secs / ours.secs,
              static_cast<double>(pct(map, 0.99)) / pct(ours, 0.99));
  return ours.hash == map.hash ? 0 : 1;
}
