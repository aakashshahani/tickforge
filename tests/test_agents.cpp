#include <vector>

#include "doctest/doctest.h"
#include "tickforge/agents.hpp"

using namespace tickforge;
using agents::Market;

namespace {

struct Run {
  std::vector<double> fair;
  std::size_t trades;
};

// Two minutes of market; `busy` has the player trade all the way through.
Run run(agents::Config c, bool busy) {
  Market m(c);
  Run r;
  for (int s = 0; s < 120; ++s) {
    if (busy) m.market(0, s % 2 ? Side::Buy : Side::Sell, 500);
    m.advance(1000);
    r.fair.push_back(m.fair());
  }
  r.trades = m.prints.size();
  return r;
}

}  // namespace

TEST_CASE("with a value seed, the fair value ignores what the traders do") {
  for (std::uint64_t seed : {1, 2, 3}) {
    agents::Config c;
    c.seed = seed;
    c.value_seed = seed + 100;
    const Run quiet = run(c, false), busy = run(c, true);
    CHECK(quiet.fair == busy.fair);
    CHECK(quiet.trades != busy.trades);  // the market itself did react
  }
  // without one they share random numbers, as before, and the paths part
  CHECK(run({}, false).fair != run({}, true).fair);
}

TEST_CASE("the player never trades with itself") {
  Market m;
  m.advance(20'000);
  const Price ask = m.book().best_ask();
  m.limit(0, Side::Sell, ask - agents::kTick, 300);  // now the best ask, or it traded
  m.market(0, Side::Buy, 1000);
  for (int i = 0; i < 200; ++i) {
    m.limit(0, i % 2 ? Side::Buy : Side::Sell, m.book().best_bid() + (i % 3) * agents::kTick, 200);
    if (i % 5 == 0) m.market(0, i % 2 ? Side::Sell : Side::Buy, 400);
    m.advance(50);
  }
  std::size_t mine = 0;
  for (const auto& p : m.prints) {
    CHECK_FALSE((p.maker == 0 && p.taker == 0));
    mine += p.maker == 0 || p.taker == 0;
  }
  CHECK(mine > 50);
}

TEST_CASE("shares ahead of an order") {
  OrderBook b(16);
  b.add(1, Side::Buy, 100, 300);
  b.add(2, Side::Buy, 100, 200);
  b.add(3, Side::Buy, 100, 50);
  b.add(4, Side::Buy, 99, 70);
  CHECK(b.ahead_of(1) == 0);
  CHECK(b.ahead_of(3) == 500);
  CHECK(b.ahead_of(4) == 0);  // first at its own price
  b.reduce(1, 100);
  CHECK(b.ahead_of(3) == 400);
  b.remove(2);
  CHECK(b.ahead_of(3) == 200);
  CHECK(b.ahead_of(99) == 0);
}
