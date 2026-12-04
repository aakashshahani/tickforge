#include <doctest/doctest.h>

#include <limits>
#include <map>
#include <random>
#include <unordered_map>

#include "tickforge/id_map.hpp"
#include "tickforge/level_book.hpp"

using namespace tickforge;

TEST_CASE("parse_fixed is exact") {
  std::int64_t v = 0;
  CHECK(parse_fixed("50123.45", 4, v));
  CHECK(v == 501234500);
  CHECK(parse_fixed("0.00019977", 8, v));
  CHECK(v == 19977);
  CHECK(parse_fixed("12", 2, v));
  CHECK(v == 1200);
  CHECK(parse_fixed("1.239", 2, v));  // extra digits are truncated, never rounded up
  CHECK(v == 123);
  CHECK(parse_fixed(".5", 1, v));
  CHECK(v == 5);
  CHECK_FALSE(parse_fixed("", 2, v));
  CHECK_FALSE(parse_fixed("1.2.3", 2, v));
  CHECK_FALSE(parse_fixed("-1", 2, v));
  CHECK_FALSE(parse_fixed("1e5", 2, v));
}

TEST_CASE("level book keeps the touch at the front") {
  LevelBook b;
  b.set(Side::Buy, 100, 5);
  b.set(Side::Buy, 102, 7);
  b.set(Side::Buy, 101, 1);
  b.set(Side::Sell, 105, 3);
  b.set(Side::Sell, 104, 2);
  CHECK(b.best_bid() == 102);
  CHECK(b.best_ask() == 104);
  CHECK(b.level(Side::Buy, 1).price == 101);
  CHECK(b.level(Side::Sell, 1).price == 105);
  CHECK_FALSE(b.crossed());

  b.set(Side::Buy, 102, 0);  // removing the best level
  CHECK(b.best_bid() == 101);
  b.set(Side::Buy, 101, 9);  // replacing a size
  CHECK(b.level(Side::Buy, 0).size == 9);
  CHECK(b.size_at(Side::Sell, 105) == 3);
  CHECK(b.size_at(Side::Sell, 106) == 0);
  b.set(Side::Buy, 104, 1);
  CHECK(b.crossed());
  b.set(Side::Sell, 999, 0);  // removing a level that isn't there does nothing
  CHECK(b.depth(Side::Sell) == 2);
}

TEST_CASE("level book matches a std::map under random updates") {
  std::mt19937_64 rng(7);
  LevelBook b;
  std::map<Price, Size> bids, asks;
  for (int i = 0; i < 200'000; ++i) {
    const Side side = rng() & 1 ? Side::Buy : Side::Sell;
    const Price price = 1000 + static_cast<Price>(rng() % 400);
    const Size size = rng() % 4 == 0 ? 0 : static_cast<Size>(rng() % 1000 + 1);
    b.set(side, price, size);
    auto& ref = side == Side::Buy ? bids : asks;
    if (size) ref[price] = size;
    else ref.erase(price);

    if (i % 997 == 0) {
      REQUIRE(b.depth(Side::Buy) == bids.size());
      REQUIRE(b.depth(Side::Sell) == asks.size());
      std::size_t k = 0;
      for (auto it = bids.rbegin(); it != bids.rend(); ++it, ++k) {
        REQUIRE(b.level(Side::Buy, k).price == it->first);
        REQUIRE(b.level(Side::Buy, k).size == it->second);
      }
      k = 0;
      for (auto it = asks.begin(); it != asks.end(); ++it, ++k) {
        REQUIRE(b.level(Side::Sell, k).price == it->first);
        REQUIRE(b.level(Side::Sell, k).size == it->second);
      }
    }
  }
}

TEST_CASE("parse_fixed refuses numbers that don't fit instead of overflowing") {
  std::int64_t v = 0;
  // the largest value an int64 holds, written with 5 decimals, still parses ...
  CHECK(parse_fixed("92233720368547.75807", 5, v));
  CHECK(v == std::numeric_limits<std::int64_t>::max());
  // ... one more in the last place doesn't, and neither does a long run of digits
  CHECK_FALSE(parse_fixed("92233720368547.75808", 5, v));
  CHECK_FALSE(parse_fixed("99999999999999999999.5", 8, v));  // what the fuzzer found
  CHECK_FALSE(parse_fixed("1", 19, v));  // a scale that doesn't fit either
}

TEST_CASE("id map agrees with std::unordered_map through heavy churn") {
  // a tiny starting table, so probe runs are long and wrap around the end constantly,
  // which is where deletes that shift entries back can go wrong
  IdMap m(8);
  std::unordered_map<OrderId, std::uint32_t> ref;
  std::mt19937_64 rng(42);
  for (int i = 0; i < 1'000'000; ++i) {
    const OrderId id = rng() % 3000;  // a small id space: lots of hits, misses and repeats
    const auto op = rng() % 3;
    if (op == 0) {
      const auto v = static_cast<std::uint32_t>(rng());
      REQUIRE(m.insert(id, v) == ref.emplace(id, v).second);
    } else if (op == 1) {
      REQUIRE(m.erase(id) == (ref.erase(id) == 1));
    } else {
      auto it = ref.find(id);
      REQUIRE(m.find(id) == (it == ref.end() ? IdMap::kMissing : it->second));
    }
    REQUIRE(m.size() == ref.size());
  }
}
