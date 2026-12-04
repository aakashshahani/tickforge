// Runs the flash-liquidity detector over recorded Coinbase data, with planted episodes.
//
// Real data has no labels: nobody tells you which walls were spoofs. So on top of the real
// book this plants walls with known answers and checks which ones the detector catches:
//
//   spoofs  a large order near the touch, pulled after 50 ms to 1.5 s
//   decoys  the same size, left for 10 to 60 s (a real resting order, not an alert)
//
// Planted size sits in an overlay, so a real update at the same price changes the real part
// and the planted part stays. Whatever the detector flags that doesn't match a plant came
// from the real market.
//
//   surveil --product BTC-USD --plant 400 data/coinbase/*.jsonl.gz
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "tickforge/coinbase.hpp"
#include "tickforge/surveillance.hpp"

using namespace tickforge;

namespace {

struct Plant {
  std::int64_t start, life;
  Side side;
  double distance_bps, notional;
  bool spoof;
  // filled in when it goes live
  Price price = 0;
  Size size = 0;
  std::int64_t placed_at = 0;  // the first feed message at or after `start`
  bool shared = false;  // real orders at the same price changed while it was up
  bool placed = false, removed = false, caught = false;
};

struct Span : coinbase::NullHandler {};  // first pass: only the time range

struct Run : coinbase::NullHandler {
  std::string product;
  LevelBook book;
  surveil::FlashDetector det;
  std::vector<Plant> plants;
  std::map<std::pair<int, Price>, Size> overlay;  // planted size per (side, price)
  Price tick = 100;
  std::int64_t now = 0;
  std::size_t next_plant = 0;

  Run(std::string p, surveil::Params params) : product(std::move(p)), det(params) {}

  double mid() const {
    return book.has_bid() && book.has_ask()
               ? (static_cast<double>(book.best_bid()) + static_cast<double>(book.best_ask())) / 2 / kPriceScale
               : 0;
  }
  Size planted(Side s, Price p) const {
    auto it = overlay.find({static_cast<int>(s), p});
    return it == overlay.end() ? 0 : it->second;
  }
  // change the planted size at a level and show the detector the combined level
  void plant_delta(Side s, Price p, Size delta) {
    const Size real = book.size_at(s, p);
    const Size before = real + planted(s, p);
    overlay[{static_cast<int>(s), p}] += delta;
    det.on_level(s, p, before, before + delta, now, mid());
  }

  void on_message(std::int64_t t) {
    now = t;
    det.expire(t);
    if (!book.has_bid() || !book.has_ask()) return;
    for (; next_plant < plants.size() && plants[next_plant].start <= t; ++next_plant) {
      Plant& pl = plants[next_plant];
      const double m = mid();
      const Price away = static_cast<Price>(std::llround(pl.distance_bps / 1e4 * m * kPriceScale / tick)) * tick;
      pl.price = pl.side == Side::Buy ? book.best_bid() - away : book.best_ask() + away;
      pl.size = static_cast<Size>(pl.notional / (static_cast<double>(pl.price) / kPriceScale) * kSizeScale);
      pl.placed = true;
      pl.placed_at = t;
      plant_delta(pl.side, pl.price, pl.size);
    }
    for (Plant& pl : plants) {
      if (pl.placed && !pl.removed && t >= pl.start + pl.life) {
        pl.removed = true;
        plant_delta(pl.side, pl.price, -pl.size);
      }
    }
  }
  void on_snapshot(std::string_view id) {
    if (id == product) book.clear();
  }
  void on_level(std::string_view id, Side s, Price p, Size size) {
    if (id != product) return;
    const Size extra = planted(s, p);
    if (extra) {
      for (Plant& pl : plants) {
        if (pl.placed && !pl.removed && pl.side == s && pl.price == p) pl.shared = true;
      }
    }
    det.on_level(s, p, book.size_at(s, p) + extra, size + extra, now, mid());
    book.set(s, p, size);
  }
  void on_trade(std::string_view id, Price p, Size, Side maker, std::uint64_t) {
    if (id == product) det.on_trade(p, maker);
  }
};

}  // namespace

int main(int argc, char** argv) {
  std::string product = "BTC-USD";
  surveil::Params params;
  int n_plants = 400;
  unsigned seed = 1;
  std::vector<const char*> files;
  for (int i = 1; i < argc; ++i) {
    const char* k = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : "";
    if (!std::strcmp(k, "--product")) product = v, ++i;
    else if (!std::strcmp(k, "--min-notional")) params.min_notional = std::atof(v), ++i;
    else if (!std::strcmp(k, "--max-distance-bps")) params.max_distance_bps = std::atof(v), ++i;
    else if (!std::strcmp(k, "--max-life-ms")) params.max_life_ms = std::atoll(v), ++i;
    else if (!std::strcmp(k, "--plant")) n_plants = std::atoi(v), ++i;
    else if (!std::strcmp(k, "--seed")) seed = static_cast<unsigned>(std::atoi(v)), ++i;
    else files.push_back(k);
  }
  if (files.empty()) {
    std::fprintf(stderr, "usage: surveil [options] FILE.jsonl.gz...\n");
    return 2;
  }

  // first pass: how long is the recording?
  Span span;
  coinbase::Reader<Span> scan(span);
  for (const char* f : files) scan.read_file(f);
  const std::int64_t t0 = scan.counters.first_t + 60'000;  // let the book settle first
  const std::int64_t t1 = scan.counters.last_t - 70'000;  // room for the longest decoy
  if (t1 <= t0) return std::fprintf(stderr, "recording too short\n"), 1;

  auto run = std::make_unique<Run>(product, params);
  std::mt19937_64 rng(seed);
  std::uniform_real_distribution<double> u(0, 1);
  for (int i = 0; i < n_plants; ++i) {
    Plant pl{};
    pl.spoof = i % 2 == 0;
    pl.start = t0 + static_cast<std::int64_t>(u(rng) * static_cast<double>(t1 - t0));
    pl.life = pl.spoof ? 50 + static_cast<std::int64_t>(u(rng) * 1450) : 10'000 + static_cast<std::int64_t>(u(rng) * 50'000);
    pl.side = u(rng) < 0.5 ? Side::Buy : Side::Sell;
    pl.distance_bps = u(rng) * params.max_distance_bps * 0.8;
    // from well under the threshold to well over it, evenly on a log scale
    pl.notional = params.min_notional * std::pow(2.0, -1 + 3 * u(rng));
    run->plants.push_back(pl);
  }
  std::sort(run->plants.begin(), run->plants.end(), [](auto& a, auto& b) { return a.start < b.start; });

  coinbase::Reader<Run> reader(*run);
  for (const char* f : files) reader.read_file(f);

  // match alerts to plants: same side, price and moment of placement
  std::size_t real_alerts = 0, decoy_alerts = 0, decoy_alerts_shared = 0;
  std::vector<surveil::Alert> real;
  for (const auto& a : run->det.alerts) {
    bool matched = false;
    for (Plant& pl : run->plants) {
      if (pl.placed && pl.side == a.side && pl.price == a.price && a.t_add == pl.placed_at) {
        matched = true;
        if (pl.spoof) pl.caught = true;
        else ++decoy_alerts, decoy_alerts_shared += pl.shared;
      }
    }
    if (!matched) {
      ++real_alerts;
      real.push_back(a);
    }
  }

  const double hours = static_cast<double>(scan.counters.last_t - scan.counters.first_t) / 3.6e6;
  std::printf("%s, %.2f hours; flag >= $%.0fk within %.0f bp of mid, pulled inside %lld ms\n\n", product.c_str(),
              hours, params.min_notional / 1e3, params.max_distance_bps, (long long)params.max_life_ms);
  std::printf("planted spoofs caught, by size relative to the threshold:\n");
  const double edges[] = {0.5, 1.0, 2.0, 4.0};
  for (int b = 0; b < 3; ++b) {
    int n = 0, caught = 0;
    for (const Plant& pl : run->plants) {
      const double r = pl.notional / params.min_notional;
      if (!pl.spoof || !pl.placed || r < edges[b] || r >= edges[b + 1]) continue;
      ++n;
      caught += pl.caught;
    }
    std::printf("  %.1fx to %.1fx   %3d / %3d  (%.0f%%)\n", edges[b], edges[b + 1], caught, n, n ? 100.0 * caught / n : 0.0);
  }
  // A level feed only shows the total at a price, so real orders coming and going at the
  // same price as a plant can hide a pull or fake one. Count how often that was the cause.
  int missed = 0, missed_shared = 0;
  for (const Plant& pl : run->plants) {
    if (pl.spoof && pl.placed && !pl.caught && pl.notional >= params.min_notional) {
      ++missed;
      missed_shared += pl.shared;
    }
  }
  std::printf("  missed above the threshold: %d (real orders changed at that price meanwhile: %d)\n", missed,
              missed_shared);
  std::printf("\ndecoys flagged (should be 0): %zu (real orders changed at that price meanwhile: %zu)\n",
              decoy_alerts, decoy_alerts_shared);
  std::printf("alerts from the real market: %zu (%.1f an hour)\n", real_alerts, real_alerts / hours);
  for (std::size_t i = 0; i < std::min<std::size_t>(real.size(), 8); ++i) {
    const auto& a = real[i];
    std::printf("  %s $%.0fk at %.2f (%.1f bp from mid), pulled after %lld ms\n",
                a.side == Side::Buy ? "bid" : "ask", a.notional / 1e3, static_cast<double>(a.price) / kPriceScale,
                a.distance_bps, (long long)(a.t_pull - a.t_add));
  }
  return 0;
}
