// The agent market (agents.hpp) compiled to WebAssembly for the "trade against the bots"
// page and the bot lab. A plain C interface: JavaScript calls these and reads results out of a few static
// buffers in the module's memory, so there is no binding layer and no copying per call.
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>

#include "tickforge/agents.hpp"

using namespace tickforge;
using agents::Market;

namespace {

std::unique_ptr<Market> m;
std::size_t prints_read = 0;

constexpr int kWindow = 200;  // one-cent rows in a heatmap frame
double head[8];  // frame: bid, ask, lowest row (cents), fair value, mid
std::uint8_t rows[kWindow];
double ladder[40];  // 10 bid (price, size) then 10 ask
double prints[4096 * 6];  // t, price, qty, aggressor (0 buy 1 sell), maker kind, taker kind
double player[8];  // position, cash, P&L at mid, volume, open orders, avg cost
double orders[64 * 5];  // the player's open orders: side, price, qty, id, shares ahead in the queue
double board[5 * 3];  // per kind: P&L at fair value, volume, count

double dollars(Price p) { return Market::dollars(p); }

// Resting size per price (in cents), summed every 25 ms since the last frame. The makers
// re-quote many times a second, so a single snapshot flickers; the average shows the
// size that actually stays.
std::map<long, double> acc;
int acc_n = 0;

void accumulate() {
  const OrderBook& b = m->book();
  const long mid = std::lround(m->mid() * 100);
  for (Side s : {Side::Buy, Side::Sell}) {
    for (std::size_t i = 0; i < b.depth(s); ++i) {
      const Level& l = b.level(s, i);
      const long cents = std::lround(dollars(l.price) * 100);
      if (std::abs(cents - mid) > kWindow) break;  // best first: the rest are further out
      acc[cents] += l.total;
    }
  }
  ++acc_n;
}

}  // namespace

extern "C" {

void tf_init(double seed) {
  agents::Config c;
  c.seed = static_cast<std::uint64_t>(seed);
  m = std::make_unique<Market>(c);
  m->advance(20'000);  // let the bots build a book before anyone watches
  prints_read = m->prints.size();
}

/// A market for the bot lab: the fair value follows its own seed, so it takes the same path
/// whichever bot is playing. `makers` and `maker_half` set how crowded the stock is.
void tf_init_paired(double seed, int makers, int maker_half) {
  agents::Config c;
  c.seed = static_cast<std::uint64_t>(seed);
  c.value_seed = c.seed * 0x9E3779B97F4A7C15ull | 1;
  c.makers = makers;
  c.maker_half = maker_half;
  m = std::make_unique<Market>(c);
  m->advance(20'000);
  prints_read = m->prints.size();
}

/// Run the market without sampling the heatmap (the lab draws none).
void tf_step(int ms) { m->advance(ms); }

double tf_fair() { return m->fair(); }

/// The best ten levels a side, into `ladder` alone.
void tf_quote() {
  const OrderBook& b = m->book();
  for (double& x : ladder) x = 0;
  for (Side s : {Side::Buy, Side::Sell}) {
    for (std::size_t i = 0; i < b.depth(s) && i < 10; ++i) {
      const Level& l = b.level(s, i);
      ladder[(s == Side::Buy ? 0 : 20) + 2 * i] = dollars(l.price);
      ladder[(s == Side::Buy ? 0 : 20) + 2 * i + 1] = static_cast<double>(l.total);
    }
  }
}

void tf_advance(int ms) {
  while (ms > 0) {
    const int step = ms < 25 ? ms : 25;
    m->advance(step);
    ms -= step;
    accumulate();
  }
}
double tf_now() { return static_cast<double>(m->now()); }

double* tf_head() { return head; }
std::uint8_t* tf_rows() { return rows; }
double* tf_ladder() { return ladder; }
double* tf_prints() { return prints; }
double* tf_player() { return player; }
double* tf_orders() { return orders; }
double* tf_board() { return board; }

/// Sample the book into head/rows/ladder.
void tf_frame() {
  const OrderBook& b = m->book();
  head[0] = b.has_bid() ? dollars(b.best_bid()) : 0;
  head[1] = b.has_ask() ? dollars(b.best_ask()) : 0;
  const double mid = m->mid();
  const int lo = static_cast<int>(std::lround(mid * 100)) - kWindow / 2;
  head[2] = lo;
  head[3] = m->fair();
  head[4] = mid;
  for (int k = 0; k < kWindow; ++k) rows[k] = 0;
  for (double& x : ladder) x = 0;
  for (Side s : {Side::Buy, Side::Sell}) {
    const std::size_t n = b.depth(s);
    for (std::size_t i = 0; i < n; ++i) {
      const Level& l = b.level(s, i);
      if (i < 10) {
        ladder[(s == Side::Buy ? 0 : 20) + 2 * i] = dollars(l.price);
        ladder[(s == Side::Buy ? 0 : 20) + 2 * i + 1] = l.total;
      }
      if (acc_n) continue;
      // no samples yet (the very first frame): use the book as it stands
      const long row = std::lround(dollars(l.price) * 100) - lo;
      if (row < 0 || row >= kWindow) {
        if (i >= 10) break;  // levels come best first; everything after is further out
        continue;
      }
      const double v = std::log2(1.0 + l.total / 100.0) * 24.0;
      rows[row] = static_cast<std::uint8_t>(v > 255 ? 255 : v);
    }
  }
  if (acc_n) {
    for (const auto& [cents, sum] : acc) {
      const long row = cents - lo;
      if (row < 0 || row >= kWindow) continue;
      const double v = std::log2(1.0 + sum / acc_n / 100.0) * 24.0;
      rows[row] = static_cast<std::uint8_t>(v > 255 ? 255 : v);
    }
    acc.clear();
    acc_n = 0;
  }
}

/// Copy trades since the last call into `prints`; returns how many.
int tf_take_prints() {
  int n = 0;
  for (; prints_read < m->prints.size() && n < 4096; ++prints_read, ++n) {
    const agents::Print& p = m->prints[prints_read];
    double* o = prints + 6 * n;
    o[0] = static_cast<double>(p.t);
    o[1] = dollars(p.price);
    o[2] = p.qty;
    o[3] = p.aggressor == Side::Buy ? 0 : 1;
    o[4] = static_cast<double>(m->accounts[p.maker].kind);
    o[5] = static_cast<double>(m->accounts[p.taker].kind);
  }
  return n;
}

// ---- the player is account 0 ----
double tf_limit(int side, double price, int qty) {
  return static_cast<double>(m->limit(0, side ? Side::Sell : Side::Buy, Market::to_price(price), static_cast<Qty>(qty)));
}
double tf_market(int side, int qty) {
  return static_cast<double>(m->market(0, side ? Side::Sell : Side::Buy, static_cast<Qty>(qty)));
}
void tf_cancel_all() { m->cancel_all(0); }
/// Cancel one of the player's orders; any other id does nothing.
void tf_cancel(double id) {
  const OrderId o = static_cast<OrderId>(id);
  if (Market::owner(o) == 0) m->cancel(o);
}

/// Fill `player` and `orders`; returns the number of open orders.
int tf_player_state() {
  agents::Account& a = m->accounts[0];
  std::erase_if(a.open, [](OrderId id) { return !m->book().find(id); });
  player[0] = static_cast<double>(a.position);
  player[1] = a.cash;
  player[2] = a.pnl(m->mid());
  player[3] = static_cast<double>(a.volume);
  int n = 0;
  for (OrderId id : a.open) {
    const Order* o = m->book().find(id);
    if (!o || n >= 64) continue;
    double* out = orders + 5 * n;
    out[0] = o->side == Side::Buy ? 0 : 1;
    out[1] = dollars(o->price);
    out[2] = o->qty;
    out[3] = static_cast<double>(id);
    out[4] = static_cast<double>(m->book().ahead_of(id));
    ++n;
  }
  player[4] = n;
  return n;
}

/// P&L by kind of trader, marked at the fair value: what everyone's position was really worth.
void tf_scoreboard() {
  for (double& x : board) x = 0;
  for (const auto& a : m->accounts) {
    double* o = board + 3 * static_cast<int>(a.kind);
    o[0] += a.pnl(m->fair());
    o[1] += static_cast<double>(a.volume);
    o[2] += 1;
  }
}

}  // extern "C"
