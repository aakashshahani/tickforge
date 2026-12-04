#include <doctest/doctest.h>

#include "tickforge/surveillance.hpp"

using namespace tickforge;
using surveil::FlashDetector;

namespace {

// $100 a coin, so 1 coin = $100 of notional
constexpr Price kPx = 100 * kPriceScale;
constexpr Size coins(double n) { return static_cast<Size>(n * kSizeScale); }

surveil::Params params() {
  surveil::Params p;
  p.min_notional = 10'000;  // 100 coins
  p.max_distance_bps = 10;
  p.max_life_ms = 1000;
  return p;
}

}  // namespace

TEST_CASE("a wall added and pulled quickly is flagged") {
  FlashDetector d(params());
  d.on_level(Side::Buy, kPx, coins(5), coins(205), 0, 100.0);
  d.on_level(Side::Buy, kPx, coins(205), coins(5), 300, 100.0);
  REQUIRE(d.alerts.size() == 1);
  CHECK(d.alerts[0].t_pull - d.alerts[0].t_add == 300);
  CHECK(d.alerts[0].size == coins(200));
}

TEST_CASE("small, slow, far or traded walls are not") {
  SUBCASE("too small") {
    FlashDetector d(params());
    d.on_level(Side::Buy, kPx, 0, coins(50), 0, 100.0);
    d.on_level(Side::Buy, kPx, coins(50), 0, 100, 100.0);
    CHECK(d.alerts.empty());
  }
  SUBCASE("stayed too long") {
    FlashDetector d(params());
    d.on_level(Side::Sell, kPx, 0, coins(200), 0, 100.0);
    d.expire(1500);
    d.on_level(Side::Sell, kPx, coins(200), 0, 1500, 100.0);
    CHECK(d.alerts.empty());
  }
  SUBCASE("too far from the mid") {
    FlashDetector d(params());
    d.on_level(Side::Buy, kPx, 0, coins(200), 0, 101.0);  // ~99 bp away
    d.on_level(Side::Buy, kPx, coins(200), 0, 100, 101.0);
    CHECK(d.alerts.empty());
  }
  SUBCASE("someone traded against it") {
    FlashDetector d(params());
    d.on_level(Side::Buy, kPx, 0, coins(200), 0, 100.0);
    d.on_trade(kPx, Side::Buy);
    d.on_level(Side::Buy, kPx, coins(200), 0, 100, 100.0);
    CHECK(d.alerts.empty());
  }
  SUBCASE("only partly pulled") {
    FlashDetector d(params());
    d.on_level(Side::Buy, kPx, 0, coins(200), 0, 100.0);
    d.on_level(Side::Buy, kPx, coins(200), coins(100), 100, 100.0);  // half of it is still there
    CHECK(d.alerts.empty());
  }
}
