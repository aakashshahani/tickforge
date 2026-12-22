#include <algorithm>
#include <random>
#include <tuple>
#include <vector>

#include "doctest/doctest.h"
#include "tickforge/matching_engine.hpp"

using namespace tickforge;

namespace {

struct Trade {
  OrderId maker, taker;
  Price price;
  Qty qty;
  bool operator==(const Trade& o) const {
    return std::tie(maker, taker, price, qty) == std::tie(o.maker, o.taker, o.price, o.qty);
  }
};

struct Recorder {
  std::vector<Trade> trades;
  std::vector<std::pair<OrderId, Qty>> accepts, cancels;
  std::vector<std::pair<OrderId, Reason>> rejects;
  void on_accept(OrderId id, Side, Price, Qty q) { accepts.push_back({id, q}); }
  void on_trade(OrderId m, OrderId t, Side, Price p, Qty q) { trades.push_back({m, t, p, q}); }
  void on_cancel(OrderId id, Qty q, Reason) { cancels.push_back({id, q}); }
  void on_reject(OrderId id, Reason r) { rejects.push_back({id, r}); }
};

constexpr Price px(double dollars) { return static_cast<Price>(dollars * kPriceScale + 0.5); }

}  // namespace

TEST_CASE("a crossing order trades at the resting price, oldest first") {
  Recorder r;
  MatchingEngine<Recorder> e(r, 1024);
  e.submit({1, Side::Sell, px(10.00), 100});
  e.submit({2, Side::Sell, px(10.00), 50});
  e.submit({3, Side::Sell, px(10.01), 100});
  e.submit({4, Side::Buy, px(10.05), 180});

  REQUIRE(r.trades.size() == 3);
  CHECK(r.trades[0] == Trade{1, 4, px(10.00), 100});
  CHECK(r.trades[1] == Trade{2, 4, px(10.00), 50});
  CHECK(r.trades[2] == Trade{3, 4, px(10.01), 30});
  // 70 left on order 3, nothing of the buyer rests
  CHECK(e.book().best_ask() == px(10.01));
  CHECK(e.book().level(Side::Sell, 0).total == 70);
  CHECK_FALSE(e.book().has_bid());
}

TEST_CASE("the unfilled part of a limit order rests at its own price") {
  Recorder r;
  MatchingEngine<Recorder> e(r, 1024);
  e.submit({1, Side::Sell, px(5.00), 10});
  e.submit({2, Side::Buy, px(5.00), 25});
  CHECK(r.trades.size() == 1);
  CHECK(e.book().best_bid() == px(5.00));
  CHECK(e.book().level(Side::Buy, 0).total == 15);
  CHECK(r.accepts.back() == std::pair<OrderId, Qty>{2, 15});
}

TEST_CASE("IOC and market orders never rest") {
  Recorder r;
  MatchingEngine<Recorder> e(r, 1024);
  e.submit({1, Side::Sell, px(1.00), 10});
  e.submit({2, Side::Buy, px(1.00), 30, TimeInForce::IOC});
  CHECK(r.trades.size() == 1);
  CHECK(r.cancels.back() == std::pair<OrderId, Qty>{2, 20});
  CHECK_FALSE(e.book().has_bid());

  e.submit({3, Side::Sell, 0, 5, TimeInForce::Day, true});  // market sell into nothing
  CHECK(r.cancels.back() == std::pair<OrderId, Qty>{3, 5});
  CHECK_FALSE(e.book().has_ask());
}

TEST_CASE("FOK fills completely or not at all") {
  Recorder r;
  MatchingEngine<Recorder> e(r, 1024);
  e.submit({1, Side::Sell, px(2.00), 40});
  e.submit({2, Side::Sell, px(2.10), 40});
  e.submit({3, Side::Buy, px(2.05), 50, TimeInForce::FOK});  // only 40 at or below 2.05
  CHECK(r.trades.empty());
  CHECK(e.book().level(Side::Sell, 0).total == 40);
  e.submit({4, Side::Buy, px(2.10), 50, TimeInForce::FOK});
  CHECK(r.trades.size() == 2);
  CHECK(e.book().level(Side::Sell, 0).total == 30);
}

TEST_CASE("shrinking keeps queue priority, repricing loses it") {
  Recorder r;
  MatchingEngine<Recorder> e(r, 1024);
  e.submit({1, Side::Buy, px(3.00), 100});
  e.submit({2, Side::Buy, px(3.00), 100});
  e.modify(1, px(3.00), 60);  // still first in line
  e.submit({3, Side::Sell, px(3.00), 50});
  CHECK(r.trades.back() == Trade{1, 3, px(3.00), 50});

  e.modify(1, px(3.01), 10);  // better price, new queue position (alone at 3.01)
  e.modify(2, px(3.01), 100); // joins 3.01 behind order 1
  e.submit({4, Side::Sell, px(3.01), 20});
  CHECK(r.trades[r.trades.size() - 2] == Trade{1, 4, px(3.01), 10});
  CHECK(r.trades.back() == Trade{2, 4, px(3.01), 10});
}

TEST_CASE("rejects bad input and unknown ids") {
  Recorder r;
  MatchingEngine<Recorder> e(r, 1024);
  e.submit({1, Side::Buy, px(1.00), 0});
  e.submit({2, Side::Buy, -5, 10});
  e.submit({3, Side::Buy, px(1.00), 10});
  e.submit({3, Side::Buy, px(1.00), 10});
  e.cancel(99);
  REQUIRE(r.rejects.size() == 4);
  CHECK(r.rejects[0].second == Reason::BadQuantity);
  CHECK(r.rejects[1].second == Reason::BadPrice);
  CHECK(r.rejects[2].second == Reason::DuplicateId);
  CHECK(r.rejects[3].second == Reason::UnknownOrder);
}

TEST_CASE("a modify to a bad price is rejected and the order keeps resting") {
  Recorder r;
  MatchingEngine<Recorder> e(r, 1024);
  e.submit({1, Side::Buy, px(100.00), 10});
  e.modify(1, -5, 10);
  e.modify(1, kMaxPrice, 10);
  REQUIRE(r.rejects.size() == 2);
  CHECK(r.rejects[0] == std::pair<OrderId, Reason>{1, Reason::BadPrice});
  CHECK(r.rejects[1] == std::pair<OrderId, Reason>{1, Reason::BadPrice});
  const Order* o = e.book().find(1);
  REQUIRE(o != nullptr);
  CHECK(o->price == px(100.00));
  CHECK(o->qty == 10);
  CHECK(e.book().level(Side::Buy, 0).total == 10);
  CHECK(r.cancels.empty());
}

TEST_CASE("the order pool grows past its starting size") {
  OrderBook b(4, 4);
  for (OrderId id = 1; id <= 1000; ++id) {
    REQUIRE(b.add(id, Side::Buy, px(1.00) + static_cast<Price>(id % 7), 1) == Reason::None);
  }
  CHECK(b.order_count() == 1000);
  std::uint64_t total = 0;
  for (std::size_t i = 0; i < b.depth(Side::Buy); ++i) total += b.level(Side::Buy, i).total;
  CHECK(total == 1000);
  // every order is still reachable and the queues are intact after the pool moved
  for (OrderId id = 1; id <= 1000; ++id) {
    const Order* o = b.find(id);
    REQUIRE(o != nullptr);
    CHECK(o->id == id);
  }
  for (OrderId id = 1; id <= 1000; id += 2) REQUIRE(b.remove(id) == Reason::None);
  CHECK(b.order_count() == 500);
  for (OrderId id = 2; id <= 1000; id += 2) CHECK(b.find(id) != nullptr);
}

TEST_CASE("reducing an order by its full size removes it and its level") {
  OrderBook b(16);
  REQUIRE(b.add(1, Side::Sell, px(2.00), 30) == Reason::None);
  REQUIRE(b.add(2, Side::Sell, px(2.00), 20) == Reason::None);
  REQUIRE(b.add(3, Side::Sell, px(2.01), 5) == Reason::None);
  CHECK(b.reduce(1, 10) == Reason::None);
  CHECK(b.level(Side::Sell, 0).total == 40);
  CHECK(b.reduce(1, 20) == Reason::None);  // exactly what is left
  CHECK(b.find(1) == nullptr);
  CHECK(b.level(Side::Sell, 0).total == 20);
  CHECK(b.level(Side::Sell, 0).count == 1);
  CHECK(b.reduce(3, 50) == Reason::None);  // more than is left
  CHECK(b.find(3) == nullptr);
  CHECK(b.depth(Side::Sell) == 1);
  CHECK(b.reduce(2, 20) == Reason::None);
  CHECK_FALSE(b.has_ask());
  CHECK(b.order_count() == 0);
  CHECK(b.reduce(2, 1) == Reason::UnknownOrder);
}

TEST_CASE("an order never trades with another of the same owner") {
  Recorder r;
  MatchingEngine<Recorder> e(r, 1024);
  auto order = [](OrderId id, Side s, Price p, Qty q, OwnerId owner, SelfTrade st, TimeInForce tif = TimeInForce::Day) {
    return NewOrder{id, s, p, q, tif, false, owner, st};
  };
  e.submit(order(1, Side::Sell, px(10.00), 10, 8, SelfTrade::CancelIncoming));
  e.submit(order(2, Side::Sell, px(10.00), 20, 7, SelfTrade::CancelIncoming));
  e.submit(order(3, Side::Sell, px(10.01), 30, 8, SelfTrade::CancelIncoming));

  SUBCASE("cancel incoming: fills what is ahead of its own order, then stops") {
    e.submit(order(4, Side::Buy, px(10.01), 50, 7, SelfTrade::CancelIncoming));
    REQUIRE(r.trades.size() == 1);
    CHECK(r.trades[0] == Trade{1, 4, px(10.00), 10});
    CHECK(r.cancels.back() == std::pair<OrderId, Qty>{4, 40});
    CHECK(e.book().find(2) != nullptr);
    CHECK_FALSE(e.book().has_bid());
  }
  SUBCASE("cancel resting: its own order goes, and matching carries on behind it") {
    e.submit(order(4, Side::Buy, px(10.01), 50, 7, SelfTrade::CancelResting));
    REQUIRE(r.trades.size() == 2);
    CHECK(r.trades[1] == Trade{3, 4, px(10.01), 30});
    CHECK(r.cancels.back() == std::pair<OrderId, Qty>{2, 20});
    CHECK(e.book().find(2) == nullptr);
    CHECK(e.book().level(Side::Buy, 0).total == 10);
  }
  SUBCASE("fill or kill does not count its own orders, and a kill cancels nothing") {
    e.submit(order(4, Side::Buy, px(10.01), 41, 7, SelfTrade::CancelResting, TimeInForce::FOK));
    CHECK(r.trades.empty());
    CHECK(e.book().find(2) != nullptr);
    e.submit(order(5, Side::Buy, px(10.01), 11, 7, SelfTrade::CancelIncoming, TimeInForce::FOK));
    CHECK(r.trades.empty());  // only 10 are ahead of its own order
    e.submit(order(6, Side::Buy, px(10.01), 40, 7, SelfTrade::CancelResting, TimeInForce::FOK));
    CHECK(r.trades.size() == 2);
  }
  SUBCASE("a repriced order keeps its owner") {
    e.submit(order(4, Side::Buy, px(9.00), 5, 8, SelfTrade::CancelIncoming));
    e.modify(4, px(10.00), 5);  // would now hit order 1, which has the same owner
    CHECK(r.trades.empty());
    CHECK(r.cancels.back() == std::pair<OrderId, Qty>{4, 5});
  }
  SUBCASE("orders without an owner trade as before") {
    e.submit(order(4, Side::Sell, px(9.99), 5, 0, SelfTrade::CancelIncoming));
    e.submit(order(5, Side::Buy, px(9.99), 5, 0, SelfTrade::CancelIncoming));
    CHECK(r.trades.size() == 1);
  }
}

// ---- the engine against a deliberately naive reference ---------------------------

namespace {

// Brute force: every resting order in one vector, scanned in full for every match.
// Too slow to be useful and too simple to be wrong, which is the point.
struct Reference {
  struct Resting {
    OrderId id;
    Side side;
    Price price;
    Qty qty;
    std::uint64_t seq;
    OwnerId owner;
  };
  std::vector<Resting> book;
  std::vector<Trade> trades;
  std::vector<OrderId> self_trade_cancels;
  std::uint64_t seq = 0;

  void submit(const NewOrder& o) {
    Qty left = o.qty;
    const Price limit = o.market ? (o.side == Side::Buy ? kMaxPrice - 1 : 1) : o.price;
    const TimeInForce tif = o.market ? TimeInForce::IOC : o.tif;
    auto crosses = [&](const Resting& r) {
      return r.side != o.side && (o.side == Side::Buy ? r.price <= limit : r.price >= limit);
    };
    auto own = [&](const Resting& r) { return o.owner != 0 && r.owner == o.owner; };
    if (tif == TimeInForce::FOK) {  // play it on a copy: did it fill completely?
      Reference copy = *this;
      NewOrder ioc = o;
      ioc.tif = TimeInForce::IOC;
      const std::size_t before = copy.trades.size();
      copy.submit(ioc);
      std::uint64_t filled = 0;
      for (std::size_t i = before; i < copy.trades.size(); ++i) filled += copy.trades[i].qty;
      if (filled < o.qty) return;
    }
    while (left > 0) {
      int best = -1;
      for (int i = 0; i < static_cast<int>(book.size()); ++i) {
        if (!crosses(book[i])) continue;
        if (best < 0) { best = i; continue; }
        const auto& a = book[i];
        const auto& b = book[best];
        bool better = o.side == Side::Buy ? a.price < b.price : a.price > b.price;
        if (better || (a.price == b.price && a.seq < b.seq)) best = i;
      }
      if (best < 0) break;
      if (own(book[best])) {
        const bool incoming = o.self_trade == SelfTrade::CancelIncoming;
        self_trade_cancels.push_back(incoming ? o.id : book[best].id);
        if (incoming) return;
        book.erase(book.begin() + best);
        continue;
      }
      Qty q = std::min(left, book[best].qty);
      trades.push_back({book[best].id, o.id, book[best].price, q});
      left -= q;
      book[best].qty -= q;
      if (book[best].qty == 0) book.erase(book.begin() + best);
    }
    if (left > 0 && tif == TimeInForce::Day) book.push_back({o.id, o.side, limit, left, seq++, o.owner});
  }

  void cancel(OrderId id) {
    book.erase(std::remove_if(book.begin(), book.end(), [&](auto& r) { return r.id == id; }),
               book.end());
  }
};

}  // namespace

TEST_CASE("matches a brute-force reference on random order flow") {
  struct SelfTradeRecorder : Recorder {
    std::vector<OrderId> self_trade_cancels;
    void on_cancel(OrderId id, Qty q, Reason why) {
      Recorder::on_cancel(id, q, why);
      if (why == Reason::SelfTrade) self_trade_cancels.push_back(id);
    }
  };
  for (std::uint32_t seed = 1; seed <= 20; ++seed) {
    const bool owners = seed % 2 == 0;  // half the runs have three owners, half have none
    std::mt19937 rng(seed);
    SelfTradeRecorder r;
    MatchingEngine<SelfTradeRecorder> e(r, 1 << 14);
    Reference ref;
    std::vector<OrderId> live;
    OrderId next_id = 1;
    for (int step = 0; step < 5000; ++step) {
      int action = rng() % 10;
      if (action < 2 && !live.empty()) {
        OrderId id = live[rng() % live.size()];
        e.cancel(id);
        ref.cancel(id);
      } else {
        NewOrder o;
        o.id = next_id++;
        o.side = rng() % 2 ? Side::Buy : Side::Sell;
        o.price = px(100.0) + static_cast<Price>(rng() % 21) * 100 - 1000;  // +- 10 cents
        o.qty = 1 + rng() % 300;
        int kind = rng() % 20;
        o.tif = kind == 0 ? TimeInForce::IOC : kind == 1 ? TimeInForce::FOK : TimeInForce::Day;
        o.market = kind == 2;
        if (owners) {
          o.owner = static_cast<OwnerId>(rng() % 4);  // 0 is nobody
          o.self_trade = rng() % 2 ? SelfTrade::CancelResting : SelfTrade::CancelIncoming;
        }
        e.submit(o);
        ref.submit(o);
        live.push_back(o.id);
      }
    }
    REQUIRE(r.trades.size() == ref.trades.size());
    for (std::size_t i = 0; i < r.trades.size(); ++i) REQUIRE(r.trades[i] == ref.trades[i]);
    CHECK(r.self_trade_cancels == ref.self_trade_cancels);
    CHECK(r.self_trade_cancels.empty() == !owners);
    // and the books end up identical
    std::uint64_t ref_bid = 0, ref_ask = 0, bid = 0, ask = 0;
    for (auto& o : ref.book) (o.side == Side::Buy ? ref_bid : ref_ask) += o.qty;
    for (std::size_t i = 0; i < e.book().depth(Side::Buy); ++i) bid += e.book().level(Side::Buy, i).total;
    for (std::size_t i = 0; i < e.book().depth(Side::Sell); ++i) ask += e.book().level(Side::Sell, i).total;
    CHECK(bid == ref_bid);
    CHECK(ask == ref_ask);
    CHECK(e.book().order_count() == ref.book.size());
  }
}

TEST_CASE("shrinking an order in place is reported to a listener that asks for it") {
  struct Reduces : Recorder {
    std::vector<std::tuple<OrderId, Qty, Qty>> reduces;
    void on_reduce(OrderId id, Qty by, Qty left) { reduces.push_back({id, by, left}); }
  } r;
  MatchingEngine<Reduces> e(r, 1024);
  e.submit({1, Side::Buy, px(3.00), 100});
  e.modify(1, px(3.00), 60);
  e.modify(1, px(3.00), 60);  // nothing changes, nothing to report
  REQUIRE(r.reduces.size() == 1);
  CHECK(r.reduces[0] == std::tuple<OrderId, Qty, Qty>{1, 40, 60});
}
