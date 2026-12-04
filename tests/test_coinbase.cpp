#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "tickforge/coinbase.hpp"

using namespace tickforge;

namespace {

// keeps what the reader hands it
struct Book : coinbase::NullHandler {
  LevelBook book;
  std::vector<std::uint64_t> trades;
  int snapshots = 0, reconnects = 0;
  void on_snapshot(std::string_view) {
    book.clear();
    ++snapshots;
  }
  void on_level(std::string_view, Side s, Price p, Size n) { book.set(s, p, n); }
  void on_trade(std::string_view, Price, Size, Side, std::uint64_t id) { trades.push_back(id); }
  void on_reconnect() { ++reconnects; }
};

std::string l2(int t, int c, int seq, const char* type, const std::string& updates) {
  std::string conn = c < 0 ? "" : ",\"c\":" + std::to_string(c);
  return "{\"t\":" + std::to_string(t) + conn + ",\"m\":{\"channel\":\"l2_data\",\"sequence_num\":" +
         std::to_string(seq) + ",\"events\":[{\"type\":\"" + type + "\",\"product_id\":\"X-USD\",\"updates\":[" +
         updates + "]}]}}";
}

std::string level(const char* side, const char* px, const char* qty) {
  return std::string("{\"side\":\"") + side + "\",\"event_time\":\"\",\"price_level\":\"" + px +
         "\",\"new_quantity\":\"" + qty + "\"}";
}

std::string trade(int t, int c, int seq, int id) {
  return "{\"t\":" + std::to_string(t) + ",\"c\":" + std::to_string(c) +
         ",\"m\":{\"channel\":\"market_trades\",\"sequence_num\":" + std::to_string(seq) +
         ",\"events\":[{\"type\":\"update\",\"trades\":[{\"trade_id\":\"" + std::to_string(id) +
         "\",\"product_id\":\"X-USD\",\"price\":\"100.00\",\"size\":\"0.5\",\"side\":\"SELL\",\"time\":\"\"}]}]}}";
}

std::string heartbeat(int t, int c, int seq) {
  return "{\"t\":" + std::to_string(t) + ",\"c\":" + std::to_string(c) +
         ",\"m\":{\"channel\":\"heartbeats\",\"sequence_num\":" + std::to_string(seq) + ",\"events\":[]}}";
}

void feed(coinbase::Reader<Book>& r, const std::string& s) { r.line(s.data(), s.size()); }

}  // namespace

TEST_CASE("prices and sizes are parsed exactly and the book follows the feed") {
  Book h;
  coinbase::Reader<Book> r(h);
  feed(r, l2(1, -1, 0, "snapshot", level("bid", "50123.45", "0.00019977") + "," + level("offer", "50123.46", "1.5")));
  feed(r, l2(2, -1, 1, "update", level("bid", "50123.45", "0")));
  CHECK(r.counters.bad_lines == 0);
  CHECK_FALSE(h.book.has_bid());
  CHECK(h.book.best_ask() == 501234600);
  CHECK(h.book.level(Side::Sell, 0).size == 150'000'000);
}

TEST_CASE("one connection: a reconnect tells the handler its book is stale") {
  Book h;
  coinbase::Reader<Book> r(h);
  feed(r, l2(1, -1, 0, "snapshot", level("bid", "100.00", "1")));
  feed(r, l2(2, -1, 1, "update", level("bid", "100.00", "2")));
  feed(r, l2(3, -1, 0, "snapshot", level("bid", "99.00", "1")));  // the feed restarted
  CHECK(h.reconnects == 1);
  CHECK(h.book.best_bid() == 990000);
}

TEST_CASE("A/B: the other connection takes over without a gap, and trades aren't doubled") {
  Book h;
  coinbase::Reader<Book> r(h);
  const std::string snap = level("bid", "100.00", "1") + "," + level("offer", "101.00", "2");
  feed(r, l2(1, 0, 0, "snapshot", snap));
  feed(r, l2(1, 1, 0, "snapshot", snap));
  feed(r, l2(2, 0, 1, "update", level("bid", "100.00", "3")));
  feed(r, l2(2, 1, 1, "update", level("bid", "100.00", "3")));
  feed(r, trade(3, 0, 2, 10));
  feed(r, trade(3, 1, 2, 10));  // the same trade from B
  CHECK(h.trades == std::vector<std::uint64_t>{10});

  // A drops and comes back: its sequence starts from zero, so its book can't be trusted
  feed(r, heartbeat(4, 0, 0));
  CHECK(r.counters.failovers == 1);
  CHECK(h.reconnects == 0);  // nothing stale: B took over
  CHECK(h.book.best_bid() == 1000000);
  CHECK(h.book.level(Side::Buy, 0).size == 300'000'000);

  // while A is still waiting for its snapshot, B carries on, including a trade A missed
  feed(r, l2(5, 1, 3, "update", level("bid", "99.00", "1")));
  feed(r, l2(5, 0, 1, "update", level("bid", "98.00", "7")));  // A, not followed any more
  feed(r, trade(6, 1, 4, 11));
  feed(r, trade(7, 0, 2, 11));
  CHECK(h.book.depth(Side::Buy) == 2);
  CHECK(h.book.level(Side::Buy, 1).price == 990000);
  CHECK(h.trades == std::vector<std::uint64_t>{10, 11});
  CHECK(r.counters.duplicate_trades == 2);
  CHECK(r.counters.bad_lines == 0);
}
