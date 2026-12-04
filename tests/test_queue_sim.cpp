#include <doctest/doctest.h>

#include "tickforge/queue_sim.hpp"

using namespace tickforge;
using sim::Exchange;
using sim::QueueModel;

namespace {

// a book with 10 bid at 100 and 5 ask at 101
LevelBook make_book() {
  LevelBook b;
  b.set(Side::Buy, 100, 10);
  b.set(Side::Sell, 101, 5);
  return b;
}

// replay helper: the exchange sees the change before the book applies it
void level(Exchange& x, LevelBook& b, Side s, Price p, Size n) {
  x.before_level(s, p, n);
  b.set(s, p, n);
}

}  // namespace

TEST_CASE("orders only reach the book after the latency") {
  LevelBook b = make_book();
  Exchange x(b, QueueModel::RiskAverse, 50);
  x.submit(Side::Buy, 100, 3, 1000);
  x.on_time(1049);
  CHECK_FALSE(x.orders()[0].active);
  x.on_trade(100, 20, Side::Buy, 1049);  // a trade before we arrive can't fill us
  CHECK(x.fills.empty());
  x.on_time(1050);
  CHECK(x.orders()[0].active);
  CHECK(x.orders()[0].ahead == 10);
}

TEST_CASE("post-only orders that would cross are rejected") {
  LevelBook b = make_book();
  Exchange x(b, QueueModel::RiskAverse, 0);
  x.submit(Side::Buy, 101, 1, 0);
  x.on_time(0);
  CHECK(x.rejected == 1);
  CHECK(x.orders().empty());
}

TEST_CASE("trades eat the queue ahead before they reach us") {
  LevelBook b = make_book();
  Exchange x(b, QueueModel::RiskAverse, 0);
  x.submit(Side::Buy, 100, 4, 0);
  x.on_time(0);
  x.on_trade(100, 6, Side::Buy, 1);
  CHECK(x.fills.empty());
  CHECK(x.orders()[0].ahead == 4);
  x.on_trade(100, 7, Side::Buy, 2);  // 4 ahead, then 3 of ours
  REQUIRE(x.fills.size() == 1);
  CHECK(x.fills[0].size == 3);
  CHECK(x.orders()[0].qty == 1);
}

TEST_CASE("the naive model fills on any touch") {
  LevelBook b = make_book();
  Exchange x(b, QueueModel::Naive, 0);
  x.submit(Side::Buy, 100, 4, 0);
  x.on_time(0);
  x.on_trade(100, 1, Side::Buy, 1);
  REQUIRE(x.fills.size() == 1);
  CHECK(x.fills[0].size == 4);
}

TEST_CASE("a sweep through our price fills us whatever the queue") {
  LevelBook b = make_book();
  Exchange x(b, QueueModel::RiskAverse, 0);
  x.submit(Side::Buy, 100, 4, 0);
  x.on_time(0);
  x.on_trade(99, 1, Side::Buy, 1);
  REQUIRE(x.fills.size() == 1);
  CHECK(x.fills[0].size == 4);
}

TEST_CASE("risk-averse: cancels only help once the level is smaller than our place") {
  LevelBook b = make_book();
  Exchange x(b, QueueModel::RiskAverse, 0);
  x.submit(Side::Buy, 100, 1, 0);
  x.on_time(0);
  level(x, b, Side::Buy, 100, 14);  // someone joins behind us
  CHECK(x.orders()[0].ahead == 10);
  level(x, b, Side::Buy, 100, 12);  // cancels, assumed behind us
  CHECK(x.orders()[0].ahead == 10);
  level(x, b, Side::Buy, 100, 6);
  CHECK(x.orders()[0].ahead == 6);
}

TEST_CASE("pro-rata: cancels shrink the queue ahead proportionally, trades aren't counted twice") {
  LevelBook b = make_book();
  Exchange x(b, QueueModel::ProRata, 0);
  x.submit(Side::Buy, 100, 1, 0);
  x.on_time(0);
  level(x, b, Side::Buy, 100, 20);  // 10 join behind us
  level(x, b, Side::Buy, 100, 10);  // half the level cancels
  CHECK(x.orders()[0].ahead == 5);

  x.on_trade(100, 2, Side::Buy, 1);  // 2 trade: ahead 5 -> 3
  CHECK(x.orders()[0].ahead == 3);
  level(x, b, Side::Buy, 100, 8);  // the book removes the traded 2: not a cancel
  CHECK(x.orders()[0].ahead == 3);
}

TEST_CASE("cancels take effect after the latency, and we can be filled meanwhile") {
  LevelBook b = make_book();
  Exchange x(b, QueueModel::RiskAverse, 10);
  x.submit(Side::Buy, 100, 1, 0);
  x.on_time(10);
  x.cancel(1, 20);
  x.on_trade(99, 1, Side::Buy, 25);  // still live at 25
  CHECK(x.fills.size() == 1);
  x.on_time(30);
  CHECK(x.orders().empty());
}
