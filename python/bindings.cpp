// Python access to the C++ side, for research: everything comes back as NumPy arrays.
//
//   import tickforge
//   s = tickforge.book_series(files, "BTC-USD", step_ms=1000)   # sampled book + flow
//   t = tickforge.trades(files, "BTC-USD")
//   m = tickforge.agent_market(minutes=60, seed=1)
//
// Built by CMake with -DTICKFORGE_PYTHON=ON (see README).
#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "tickforge/agents.hpp"
#include "tickforge/coinbase.hpp"

namespace py = pybind11;
using namespace tickforge;

namespace {

template <class T>
py::array_t<T> to_numpy(const std::vector<T>& v) {
  py::array_t<T> a(static_cast<py::ssize_t>(v.size()));
  std::copy(v.begin(), v.end(), a.mutable_data());
  return a;
}

py::array_t<double> to_numpy_2d(const std::vector<double>& v, std::size_t cols) {
  py::array_t<double> a({static_cast<py::ssize_t>(v.size() / cols), static_cast<py::ssize_t>(cols)});
  std::copy(v.begin(), v.end(), a.mutable_data());
  return a;
}

double px(Price p) { return static_cast<double>(p) / kPriceScale; }
double sz(Size s) { return static_cast<double>(s) / kSizeScale; }

// Bands (in basis points from the mid) over which resting size is summed for the depth
// features. The touch alone is useless on a crypto book full of dust.
const std::vector<double> kBands = {1, 2, 5, 10, 25};

struct Series : coinbase::NullHandler {
  std::string product;
  std::int64_t step;
  LevelBook book;
  std::int64_t next = 0;
  double buy_vol = 0, sell_vol = 0;
  std::int64_t n_trades = 0;
  bool paused = false;  // after a reconnect: the book is stale until the next snapshot
  std::int64_t holes = 0;
  // output
  std::vector<std::int64_t> t;
  std::vector<double> bid, ask, bid_depth, ask_depth, buys, sells;
  std::vector<std::int64_t> count;

  void sample(std::int64_t at) {
    const double b = px(book.best_bid()), a = px(book.best_ask()), m = (a + b) / 2;
    t.push_back(at);
    bid.push_back(b);
    ask.push_back(a);
    for (Side s : {Side::Buy, Side::Sell}) {
      std::vector<double> sums(kBands.size(), 0.0);
      for (std::size_t i = 0; i < book.depth(s); ++i) {
        const auto& l = book.level(s, i);
        const double d = std::abs(px(l.price) - m) / m * 1e4;
        if (d > kBands.back()) break;
        for (std::size_t k = 0; k < kBands.size(); ++k) {
          if (d <= kBands[k]) sums[k] += sz(l.size);
        }
      }
      auto& out = s == Side::Buy ? bid_depth : ask_depth;
      out.insert(out.end(), sums.begin(), sums.end());
    }
    // aggressive volume since the previous sample
    buys.push_back(buy_vol);
    sells.push_back(sell_vol);
    count.push_back(n_trades);
    buy_vol = sell_vol = 0;
    n_trades = 0;
  }

  // Start sampling again from the next whole step, dropping whatever flow was counted for
  // a step that will never be emitted.
  void restart() {
    next = 0;
    buy_vol = sell_vol = 0;
    n_trades = 0;
  }

  void on_message(std::int64_t now) {
    if (paused || !book.has_bid() || !book.has_ask()) return;
    if (!next) next = now - now % step + step;
    // Messages (heartbeats at least) arrive every second, so this much silence is a hole in
    // the recording, not a quiet market. Filling it would print the last book before the
    // hole once a step for hours; skip it, and let t_ms show the jump.
    if (now - next > std::max<std::int64_t>(5 * step, 5000)) {
      ++holes;
      restart();
      next = now - now % step + step;
      return;
    }
    while (now >= next) {
      sample(next);  // the book as it stood at `next`, before this message
      next += step;
    }
  }
  void on_snapshot(std::string_view id) {
    if (id != product) return;
    book.clear();
    if (paused) {
      paused = false;
      restart();
    }
  }
  void on_reconnect() {
    paused = true;
    restart();
  }
  void on_level(std::string_view id, Side s, Price p, Size n) {
    if (id == product) book.set(s, p, n);
  }
  void on_trade(std::string_view id, Price, Size n, Side maker, std::uint64_t) {
    if (id != product) return;
    // the maker side was hit, so the aggressor is the other one
    (maker == Side::Sell ? buy_vol : sell_vol) += sz(n);
    ++n_trades;
  }
};

py::dict book_series(const std::vector<std::string>& files, const std::string& product, std::int64_t step_ms) {
  if (step_ms <= 0) throw py::value_error("step_ms must be positive");
  auto s = std::make_unique<Series>();
  s->product = product;
  s->step = step_ms;
  {
    py::gil_scoped_release release;  // the replay is pure C++
    coinbase::Reader<Series> reader(*s);
    for (const auto& f : files) reader.read_file(f.c_str());
  }
  py::dict d;
  d["t_ms"] = to_numpy(s->t);
  d["bid"] = to_numpy(s->bid);
  d["ask"] = to_numpy(s->ask);
  d["bid_depth"] = to_numpy_2d(s->bid_depth, kBands.size());
  d["ask_depth"] = to_numpy_2d(s->ask_depth, kBands.size());
  d["bands_bps"] = to_numpy(kBands);
  d["buy_volume"] = to_numpy(s->buys);
  d["sell_volume"] = to_numpy(s->sells);
  d["trades"] = to_numpy(s->count);
  d["holes"] = s->holes;  // recording gaps skipped (rows on either side are far apart in t_ms)
  return d;
}

struct TradeList : coinbase::NullHandler {
  std::string product;
  std::int64_t now = 0;
  std::vector<std::int64_t> t;
  std::vector<double> price, size;
  std::vector<std::uint8_t> buyer_aggressor;
  void on_message(std::int64_t at) { now = at; }
  void on_trade(std::string_view id, Price p, Size n, Side maker, std::uint64_t) {
    if (id != product) return;
    t.push_back(now);
    price.push_back(px(p));
    size.push_back(sz(n));
    buyer_aggressor.push_back(maker == Side::Sell);
  }
};

py::dict trades(const std::vector<std::string>& files, const std::string& product) {
  auto s = std::make_unique<TradeList>();
  s->product = product;
  {
    py::gil_scoped_release release;
    coinbase::Reader<TradeList> reader(*s);
    for (const auto& f : files) reader.read_file(f.c_str());
  }
  py::dict d;
  d["t_ms"] = to_numpy(s->t);
  d["price"] = to_numpy(s->price);
  d["size"] = to_numpy(s->size);
  d["buyer_aggressor"] = to_numpy(s->buyer_aggressor);
  return d;
}

py::dict agent_market(int minutes, std::uint64_t seed) {
  agents::Config cfg;
  cfg.seed = seed;
  auto m = std::make_unique<agents::Market>(cfg);
  std::vector<double> mids, fair;
  {
    py::gil_scoped_release release;
    for (int s = 0; s < minutes * 60; ++s) {
      m->advance(1000);
      mids.push_back(m->mid());
      fair.push_back(m->fair());
    }
  }
  py::list board;
  for (const auto& a : m->accounts) {
    if (a.kind == agents::Kind::Player) continue;
    py::dict row;
    row["kind"] = agents::kind_name(a.kind);
    row["pnl"] = a.pnl(m->fair());
    row["volume"] = a.volume;
    row["position"] = a.position;
    board.append(row);
  }
  py::dict d;
  d["mid"] = to_numpy(mids);
  d["fair"] = to_numpy(fair);
  d["traders"] = board;
  d["trades"] = m->prints.size();
  return d;
}

}  // namespace

PYBIND11_MODULE(_tickforge, mod) {
  mod.doc() = "tickforge: replay recorded markets and run the bot market from Python";
  mod.def("book_series", &book_series, py::arg("files"), py::arg("product") = "BTC-USD", py::arg("step_ms") = 1000,
          "Replay Coinbase recordings and sample the book every step_ms: best bid/ask, size resting within "
          "1/2/5/10/25 bp of the mid on each side, and aggressive buy/sell volume since the last sample.");
  mod.def("trades", &trades, py::arg("files"), py::arg("product") = "BTC-USD",
          "Every trade in the recordings: receive time, price, size, and whether a buyer was the aggressor.");
  mod.def("agent_market", &agent_market, py::arg("minutes") = 60, py::arg("seed") = 1,
          "Run the bot market and return its mid and fair value once a second, plus each trader's result.");
}
