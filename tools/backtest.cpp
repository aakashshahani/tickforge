// Backtests a simple market maker on recorded Coinbase data, three times over in one pass:
// once per queue model (queue_sim.hpp), all on the same replayed book. The point is the
// gap between them: the naive model is what a price-only backtest would tell you.
//
//   backtest [options] data/coinbase/*.jsonl.gz
//     --product BTC-USD   --qty 0.001      --max-inv 0.01   --latency-ms 50
//     --requote-ms 200    --fee-bps 0      --skew-ticks 2   --improve
//     --csv out.csv       (P&L every minute, per model)
//
// The strategy quotes one order a side at the touch (or a tick inside it with --improve
// when the spread allows), leans its quotes against its inventory, and stops buying or
// selling at the inventory limit. It is deliberately plain: the subject here is how
// fills are simulated, not alpha.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "tickforge/coinbase.hpp"
#include "tickforge/queue_sim.hpp"

using namespace tickforge;
using sim::QueueModel;

namespace {

struct Params {
  std::string product = "BTC-USD";
  double qty = 0.001;
  double max_inv = 0.01;
  std::int64_t latency_ms = 50;
  std::int64_t requote_ms = 200;
  double fee_bps = 0.0;  // charged on every fill's notional; negative is a rebate
  double skew_ticks = 2.0;  // how far quotes lean at the inventory limit
  bool improve = false;
  Price tick = 100;  // $0.01
  std::string csv;
};

const char* name(QueueModel m) {
  return m == QueueModel::Naive ? "naive" : m == QueueModel::RiskAverse ? "risk-averse" : "pro-rata";
}

double px(Price p) { return static_cast<double>(p) / kPriceScale; }
double sz(Size s) { return static_cast<double>(s) / kSizeScale; }

struct FillRecord {
  std::int64_t t;
  Side side;
  double price, size;
  bool swept;
};

// One market maker trading against one simulated exchange.
struct Maker {
  const Params& p;
  const LevelBook& book;
  QueueModel model;
  sim::Exchange ex;
  Size inv = 0;
  double cash = 0, notional = 0, fees = 0;
  Size max_abs_inv = 0;
  std::uint64_t bid_id = 0, ask_id = 0, quotes = 0;
  Price bid_px = 0, ask_px = 0;
  std::int64_t last_quote = 0;
  std::vector<FillRecord> fills;
  std::vector<double> pnl_by_minute;

  Maker(const Params& params, const LevelBook& b, QueueModel m)
      : p(params), book(b), model(m), ex(b, m, params.latency_ms) {}

  void step(std::int64_t now) {
    take_fills();
    if (!book.has_bid() || !book.has_ask() || now - last_quote < p.requote_ms) return;
    const Size qty = static_cast<Size>(std::llround(p.qty * kSizeScale));
    const Size limit = static_cast<Size>(std::llround(p.max_inv * kSizeScale));
    const Price bb = book.best_bid(), ba = book.best_ask();
    const bool room = ba - bb >= 2 * p.tick;
    // lean against inventory: long -> both quotes lower, short -> higher
    const Price lean = static_cast<Price>(std::llround(-p.skew_ticks * static_cast<double>(inv) / limit)) * p.tick;
    Price want_bid = (p.improve && room ? bb + p.tick : bb) + lean;
    Price want_ask = (p.improve && room ? ba - p.tick : ba) + lean;
    want_bid = std::min(want_bid, ba - p.tick);  // never cross: post-only would reject it
    want_ask = std::max(want_ask, bb + p.tick);
    if (inv + qty > limit) want_bid = 0;
    if (inv - qty < -limit) want_ask = 0;

    bool changed = false;
    auto requote = [&](std::uint64_t& id, Price& cur, Price want, Side side) {
      if (id && cur == want) return;
      if (id) ex.cancel(id, now);
      id = 0;
      cur = 0;
      if (want > 0) {
        id = ex.submit(side, want, qty, now);
        cur = want;
        ++quotes;
      }
      changed = true;
    };
    requote(bid_id, bid_px, want_bid, Side::Buy);
    requote(ask_id, ask_px, want_ask, Side::Sell);
    if (changed) last_quote = now;
  }

  void take_fills() {
    for (const sim::Fill& f : ex.fills) {
      const double n = px(f.price) * sz(f.size);
      const double fee = n * p.fee_bps / 1e4;
      if (f.side == Side::Buy) {
        inv += f.size;
        cash -= n;
      } else {
        inv -= f.size;
        cash += n;
      }
      cash -= fee;
      fees += fee;
      notional += n;
      max_abs_inv = std::max(max_abs_inv, inv < 0 ? -inv : inv);
      fills.push_back({f.t, f.side, px(f.price), sz(f.size), f.swept});
      // an order that filled completely is no longer ours to cancel
      if (f.order == bid_id && ex.orders().end() == find(f.order)) bid_id = 0, bid_px = 0;
      if (f.order == ask_id && ex.orders().end() == find(f.order)) ask_id = 0, ask_px = 0;
    }
    ex.fills.clear();
  }

  std::vector<sim::SimOrder>::const_iterator find(std::uint64_t id) const {
    for (auto it = ex.orders().begin(); it != ex.orders().end(); ++it) {
      if (it->id == id && it->qty > 0) return it;
    }
    return ex.orders().end();
  }

  double pnl(double mid) const { return cash + sz(inv) * mid; }
};

struct Backtest : coinbase::NullHandler {
  Params p;
  LevelBook book;
  std::vector<std::unique_ptr<Maker>> makers;
  // the mid after every message, for marking fills to market later
  std::vector<std::int64_t> mid_t;
  std::vector<double> mid_v;
  std::int64_t now = 0, next_minute = 0;

  explicit Backtest(Params params) : p(std::move(params)) {
    for (QueueModel m : {QueueModel::Naive, QueueModel::RiskAverse, QueueModel::ProRata}) {
      makers.push_back(std::make_unique<Maker>(p, book, m));
    }
  }

  double mid() const { return (px(book.best_bid()) + px(book.best_ask())) / 2; }

  void on_message(std::int64_t t) {
    now = t;
    if (!book.has_bid() || !book.has_ask()) return;
    mid_t.push_back(t);
    mid_v.push_back(mid());
    if (!next_minute) next_minute = t - t % 60'000 + 60'000;
    while (t >= next_minute) {
      for (auto& m : makers) m->pnl_by_minute.push_back(m->pnl(mid()));
      next_minute += 60'000;
    }
    for (auto& m : makers) {
      m->ex.on_time(t);
      m->step(t);
    }
  }
  void on_snapshot(std::string_view id) {
    if (id == p.product) book.clear();
  }
  void on_level(std::string_view id, Side s, Price price, Size size) {
    if (id != p.product) return;
    for (auto& m : makers) m->ex.before_level(s, price, size);
    book.set(s, price, size);
  }
  void on_trade(std::string_view id, Price price, Size size, Side maker, std::uint64_t) {
    if (id != p.product) return;
    for (auto& m : makers) {
      m->ex.on_trade(price, size, maker, now);
      m->take_fills();
    }
  }

  /// mid `h` ms after `t` (the last known mid if the recording ends first)
  double mid_at(std::int64_t t) const {
    auto it = std::lower_bound(mid_t.begin(), mid_t.end(), t);
    if (it == mid_t.end()) return mid_v.back();
    return mid_v[static_cast<std::size_t>(it - mid_t.begin())];
  }
};

}  // namespace

int main(int argc, char** argv) {
  Params p;
  std::vector<const char*> files;
  for (int i = 1; i < argc; ++i) {
    const char* k = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : "";
    if (!std::strcmp(k, "--product")) p.product = v, ++i;
    else if (!std::strcmp(k, "--qty")) p.qty = std::atof(v), ++i;
    else if (!std::strcmp(k, "--max-inv")) p.max_inv = std::atof(v), ++i;
    else if (!std::strcmp(k, "--latency-ms")) p.latency_ms = std::atoll(v), ++i;
    else if (!std::strcmp(k, "--requote-ms")) p.requote_ms = std::atoll(v), ++i;
    else if (!std::strcmp(k, "--fee-bps")) p.fee_bps = std::atof(v), ++i;
    else if (!std::strcmp(k, "--skew-ticks")) p.skew_ticks = std::atof(v), ++i;
    else if (!std::strcmp(k, "--csv")) p.csv = v, ++i;
    else if (!std::strcmp(k, "--improve")) p.improve = true;
    else files.push_back(k);
  }
  if (files.empty()) {
    std::fprintf(stderr, "usage: backtest [options] FILE.jsonl.gz...\n");
    return 2;
  }

  auto bt = std::make_unique<Backtest>(p);
  coinbase::Reader<Backtest> reader(*bt);
  for (const char* f : files) reader.read_file(f);
  if (bt->mid_v.empty()) {
    std::fprintf(stderr, "no %s data in these files\n", p.product.c_str());
    return 1;
  }
  const double final_mid = bt->mid_v.back();
  const auto& c = reader.counters;
  std::printf("%s, %.1f minutes, quoting %g a side, inventory limit %g, latency %lld ms, fee %g bps%s\n\n",
              p.product.c_str(), (c.last_t - c.first_t) / 60000.0, p.qty, p.max_inv,
              (long long)p.latency_ms, p.fee_bps, p.improve ? ", improving the touch when it can" : "");
  std::printf("%-12s %7s %7s %10s %12s %11s %9s %9s %10s %10s\n", "queue model", "fills", "swept",
              "traded", "notional $", "P&L $", "P&L bps", "max inv", "0s mark", "1s mark");
  for (auto& m : bt->makers) {
    // marks: what the fill earned against the mid just after it (0s) and a second later (1s);
    // negative means the market tended to move against our fills
    double edge = 0, mark1 = 0, w = 0, traded = 0, swept = 0;
    for (const auto& f : m->fills) {
      const double sgn = f.side == Side::Buy ? 1 : -1;
      const double n = f.price * f.size;
      edge += sgn * (bt->mid_at(f.t) - f.price) / f.price * 1e4 * n;
      mark1 += sgn * (bt->mid_at(f.t + 1000) - f.price) / f.price * 1e4 * n;
      w += n;
      traded += f.size;
      if (f.swept) swept += f.size;
    }
    const double pnl = m->pnl(final_mid);
    std::printf("%-12s %7zu %6.0f%% %10.4f %12.0f %11.2f %9.2f %9.4f %10.2f %10.2f\n", name(m->model),
                m->fills.size(), traded ? swept / traded * 100 : 0.0, traded, m->notional, pnl, m->notional ? pnl / m->notional * 1e4 : 0.0,
                sz(m->max_abs_inv), w ? edge / w : 0.0, w ? mark1 / w : 0.0);
  }

  if (!p.csv.empty()) {
    FILE* out = std::fopen(p.csv.c_str(), "w");
    if (!out) return std::fprintf(stderr, "cannot write %s\n", p.csv.c_str()), 1;
    std::fprintf(out, "minute,naive,risk_averse,pro_rata\n");
    const std::size_t n = bt->makers[0]->pnl_by_minute.size();
    for (std::size_t i = 0; i < n; ++i) {
      std::fprintf(out, "%zu,%.4f,%.4f,%.4f\n", i + 1, bt->makers[0]->pnl_by_minute[i],
                   bt->makers[1]->pnl_by_minute[i], bt->makers[2]->pnl_by_minute[i]);
    }
    std::fclose(out);
  }
  return 0;
}
