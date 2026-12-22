#pragma once
// A market full of bots, trading through the real matching engine.
//
// Under the market sits a "fair value" that moves like a stock's should: small random
// steps, plus the occasional jump when news lands. Only one bot can see it. Everyone else
// has to infer it from the order book and the trades, which is the whole game:
//
//   market makers   quote both sides around their estimate, lean against inventory, and
//                   widen out after getting run over
//   noise traders   buy and sell for reasons unrelated to price (think index rebalancing,
//                   someone paying tuition), with limit and market orders
//   momentum        buy after the price rose, sell after it fell
//   informed        knows the fair value and trades whenever the price is far enough off
//   player          you
//
// Prices are in kPriceScale units with a one-cent tick, quantities in shares.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <random>
#include <vector>

#include "matching_engine.hpp"

namespace tickforge::agents {

enum class Kind : std::uint8_t { Player, MarketMaker, Noise, Momentum, Informed };

inline const char* kind_name(Kind k) {
  switch (k) {
    case Kind::Player: return "you";
    case Kind::MarketMaker: return "market maker";
    case Kind::Noise: return "noise trader";
    case Kind::Momentum: return "momentum";
    case Kind::Informed: return "informed";
  }
  return "?";
}

inline constexpr Price kTick = kPriceScale / 100;

struct Config {
  std::uint64_t seed = 1;
  // Not 0: the fair value gets random numbers of its own from this seed. It then follows the
  // same path whatever the traders do, so two bots can be compared on the same market.
  std::uint64_t value_seed = 0;
  double start = 100.0;  // $
  double vol = 0.00025;  // fair value volatility per sqrt(second), as a fraction (2.5 bp)
  double jumps_per_minute = 0.5;
  double jump = 0.003;  // a news jump moves fair value by this fraction
  double public_share = 0.8;  // how much of a jump everyone sees at once (the headline)
  // volatility itself wanders between calm and busy spells (a log-normal process that
  // reverts to normal with this half-life); the bots trade more when it's busy
  double vol_halflife_s = 300;
  double vol_of_vol = 0.6;
  int makers = 3, noise = 8, momentum = 2, informed = 1;
  int maker_half = 1;  // the tightest maker's half spread in ticks; each further one adds 2
};

struct Print {
  std::int64_t t;  // ms
  Price price;
  Qty qty;
  Side aggressor;
  std::uint16_t maker, taker;  // account indexes
};

struct Account {
  Kind kind;
  std::int64_t position = 0;
  double cash = 0;
  std::uint64_t volume = 0;
  std::vector<OrderId> open;  // may include orders that have since filled; pruned lazily
  // behaviour
  std::int64_t next_act = 0;
  int param = 0;  // market makers: half spread in ticks
  std::int64_t wide_until = 0;  // market makers: widened out after adverse fills

  double pnl(double mark) const { return cash + static_cast<double>(position) * mark; }
};

class Market;

struct Events {
  Market* m;
  void on_accept(OrderId, Side, Price, Qty) {}
  void on_trade(OrderId maker, OrderId taker, Side taker_side, Price px, Qty q);
  void on_cancel(OrderId, Qty, Reason) {}
  void on_reject(OrderId, Reason) {}
};

class Market {
 public:
  explicit Market(const Config& c = {})
      : cfg_(c), rng_(c.seed), value_rng_(c.value_seed), ev_{this}, engine_(ev_, 1 << 14) {
    fair_ = c.start;
    est_ = c.start;
    last_px_ = to_price(c.start);
    add(Kind::Player);
    for (int i = 0; i < c.makers; ++i) accounts[add(Kind::MarketMaker)].param = c.maker_half + 2 * i;
    for (int i = 0; i < c.noise; ++i) add(Kind::Noise);
    for (int i = 0; i < c.momentum; ++i) add(Kind::Momentum);
    for (int i = 0; i < c.informed; ++i) add(Kind::Informed);
    for (auto& a : accounts) a.next_act = static_cast<std::int64_t>(uniform() * 500);
  }

  std::vector<Account> accounts;  // [0] is the player
  std::vector<Print> prints;

  std::int64_t now() const { return now_; }
  double fair() const { return fair_; }
  double vol_regime() const { return std::exp(log_vol_); }
  const OrderBook& book() const { return engine_.book(); }
  Price last_price() const { return last_px_; }

  /// Mid if both sides are there, else the last trade.
  double mid() const {
    const OrderBook& b = book();
    if (b.has_bid() && b.has_ask()) return (dollars(b.best_bid()) + dollars(b.best_ask())) / 2;
    return dollars(last_px_);
  }

  /// Run the market forward by `ms` milliseconds.
  void advance(std::int64_t ms) {
    const std::int64_t end = now_ + ms;
    while (now_ < end) {
      ++now_;
      if (now_ % 10 == 0) move_fair(0.01);
      if (now_ % 100 == 0) {
        mids_.push_back(mid());
        if (mids_.size() > 600) mids_.pop_front();
      }
      for (std::size_t i = 1; i < accounts.size(); ++i) {
        if (now_ >= accounts[i].next_act) act(static_cast<std::uint16_t>(i));
      }
    }
  }

  // ---- the player's (or any account's) order entry ----
  OrderId limit(std::uint16_t who, Side side, Price px, Qty qty, TimeInForce tif = TimeInForce::Day) {
    const OrderId id = next_id(who);
    if (tif == TimeInForce::Day) accounts[who].open.push_back(id);
    engine_.submit(NewOrder{id, side, px, qty, tif, false, stp_owner(who), SelfTrade::CancelResting});
    return id;
  }
  OrderId market(std::uint16_t who, Side side, Qty qty) {
    const OrderId id = next_id(who);
    engine_.submit(NewOrder{id, side, 0, qty, TimeInForce::IOC, true, stp_owner(who), SelfTrade::CancelResting});
    return id;
  }
  void cancel(OrderId id) {
    if (book().find(id)) engine_.cancel(id);
  }
  void cancel_all(std::uint16_t who) {
    for (OrderId id : accounts[who].open) cancel(id);
    accounts[who].open.clear();
  }

  static std::uint16_t owner(OrderId id) { return static_cast<std::uint16_t>((id >> 40) - 1); }
  static double dollars(Price p) { return static_cast<double>(p) / kPriceScale; }
  static Price to_price(double d) { return static_cast<Price>(std::llround(d * 100)) * kTick; }

 private:
  friend struct Events;
  Config cfg_;
  std::mt19937_64 rng_, value_rng_;
  Events ev_;
  MatchingEngine<Events> engine_;
  std::int64_t now_ = 0;
  double fair_;
  Price last_px_;
  std::uint64_t seq_ = 0;
  std::deque<double> mids_;  // every 100 ms, last minute
  double log_vol_ = 0;
  // The makers' shared view of value. Every aggressive trade moves it once, in the
  // direction of the aggressor (Kyle's lambda: order flow carries information), and it is
  // pulled a little toward where trades actually print so it can't drift off on its own.
  double est_ = 0;
  static constexpr double kImpact = 0.01 / 300;  // $ per share of net aggressive flow

  std::uint16_t add(Kind k) {
    Account a;
    a.kind = k;
    accounts.push_back(a);
    return static_cast<std::uint16_t>(accounts.size() - 1);
  }
  OrderId next_id(std::uint16_t who) { return (static_cast<OrderId>(who) + 1) << 40 | ++seq_; }
  // The player never trades with itself: an order that would is matched past its own resting
  // orders, which are cancelled. The bots are left as they were (owner 0: no prevention).
  static OwnerId stp_owner(std::uint16_t who) { return who == 0 ? 1 : 0; }
  double uniform() { return std::uniform_real_distribution<double>(0, 1)(rng_); }
  std::int64_t wait(double mean_ms) {  // exponential: actions arrive as a Poisson process
    return 1 + static_cast<std::int64_t>(-std::log(1 - uniform()) * mean_ms);
  }
  Qty lots(double mean) {  // round lots, geometric-ish
    return static_cast<Qty>(100 * (1 + static_cast<int>(-std::log(1 - uniform()) * mean / 100)));
  }

  void move_fair(double dt) {
    // Ornstein-Uhlenbeck on log volatility, stationary standard deviation vol_of_vol
    const double tau = cfg_.vol_halflife_s / std::log(2.0);
    std::mt19937_64& rng = cfg_.value_seed ? value_rng_ : rng_;
    auto normal = [&rng] { return std::normal_distribution<double>(0, 1)(rng); };
    auto uniform = [&rng] { return std::uniform_real_distribution<double>(0, 1)(rng); };
    log_vol_ += -log_vol_ / tau * dt + cfg_.vol_of_vol * std::sqrt(2 * dt / tau) * normal();
    fair_ *= std::exp(cfg_.vol * vol_regime() * std::sqrt(dt) * normal());
    if (uniform() < cfg_.jumps_per_minute / 60 * dt) {
      const double j = (uniform() < 0.5 ? -1 : 1) * cfg_.jump;
      fair_ *= std::exp(j);
      // news is public: makers re-mark at once, and only the rest has to be traded out
      est_ *= std::exp(cfg_.public_share * j);
      for (Account& a : accounts) {
        if (a.kind == Kind::MarketMaker) a.next_act = std::min(a.next_act, now_ + 2 + wait(10));
      }
    }
  }

  void prune(Account& a) {
    std::erase_if(a.open, [&](OrderId id) { return !book().find(id); });
  }

  double mid_ago(std::int64_t ms) const {
    const std::size_t back = static_cast<std::size_t>(ms / 100);
    if (mids_.size() <= back) return mids_.empty() ? mid() : mids_.front();
    return mids_[mids_.size() - 1 - back];
  }

  void act(std::uint16_t i) {
    Account& a = accounts[i];
    switch (a.kind) {
      case Kind::MarketMaker: return make(i, a);
      case Kind::Noise: return noise(i, a);
      case Kind::Momentum: return momentum(i, a);
      case Kind::Informed: return informed(i, a);
      case Kind::Player: return;
    }
  }

  void make(std::uint16_t i, Account& a) {
    a.next_act = now_ + 150 + wait(150);
    cancel_all(i);
    const OrderBook& b = book();
    const double est = est_;
    int half = a.param + (now_ < a.wide_until ? 4 : 0);
    // lean against inventory: a tick per 1,000 shares
    const double lean = -static_cast<double>(a.position) / 1000.0 * 0.01;
    const std::int64_t cap = 6000;
    for (int k = 0; k < 3; ++k) {
      const Qty q = static_cast<Qty>(200 * (k + 1));
      Price bid = to_price(est + lean - (half + 2 * k) * 0.01);
      Price ask = to_price(est + lean + (half + 2 * k) * 0.01);
      if (b.has_ask()) bid = std::min(bid, b.best_ask() - kTick);  // don't take liquidity
      if (b.has_bid()) ask = std::max(ask, b.best_bid() + kTick);
      if (a.position < cap && bid > 0) limit(i, Side::Buy, bid, q);
      if (a.position > -cap) limit(i, Side::Sell, ask, q);
    }
  }

  void noise(std::uint16_t i, Account& a) {
    a.next_act = now_ + wait(600 / vol_regime());
    prune(a);
    // stale limit orders get pulled now and then
    if (a.open.size() > 3 || (!a.open.empty() && uniform() < 0.3)) {
      cancel(a.open.front());
      a.open.erase(a.open.begin());
    }
    const Side side = uniform() < 0.5 ? Side::Buy : Side::Sell;
    if (uniform() < 0.3) {
      market(i, side, lots(150));
      return;
    }
    // passive: somewhere on its own side of the book
    const int away = static_cast<int>(-std::log(1 - uniform()) * 4);
    const double m = mid();
    const Price p = to_price(side == Side::Buy ? m - 0.01 * (1 + away) : m + 0.01 * (1 + away));
    if (p > 0) limit(i, side, p, lots(250));
  }

  void momentum(std::uint16_t i, Account& a) {
    a.next_act = now_ + 400 + wait(400 / vol_regime());
    const double r = (mid() - mid_ago(5000)) / mid();
    const std::int64_t cap = 3000;
    if (r > 0.0004 && a.position < cap) market(i, Side::Buy, 300);
    else if (r < -0.0004 && a.position > -cap) market(i, Side::Sell, 300);
    else if (std::abs(r) < 0.0001 && a.position != 0) {  // trend gone: flatten
      market(i, a.position > 0 ? Side::Sell : Side::Buy, static_cast<Qty>(std::min<std::int64_t>(std::abs(a.position), 600)));
    }
  }

  void informed(std::uint16_t i, Account& a) {
    a.next_act = now_ + 30 + wait(60);
    const OrderBook& b = book();
    const std::int64_t cap = 100000;
    // the further the price is from what it knows, the harder it trades: 150 shares a cent
    auto size = [](double gap) {
      return static_cast<Qty>(std::clamp(static_cast<int>(gap * 100 * 1.5), 1, 30) * 100);
    };
    if (b.has_ask() && fair_ - dollars(b.best_ask()) > 0.02 && a.position < cap) {
      // buy, but never above what it knows the stock is worth
      limit(i, Side::Buy, std::min(to_price(fair_ - 0.01), b.best_ask() + 2 * kTick),
            size(fair_ - dollars(b.best_ask())), TimeInForce::IOC);
    } else if (b.has_bid() && dollars(b.best_bid()) - fair_ > 0.02 && a.position > -cap) {
      limit(i, Side::Sell, std::max(to_price(fair_ + 0.01), b.best_bid() - 2 * kTick),
            size(dollars(b.best_bid()) - fair_), TimeInForce::IOC);
    } else if (a.position > 0 && b.has_bid() && dollars(b.best_bid()) >= fair_) {
      // the price has caught up: take the profit, which frees room for the next trade
      limit(i, Side::Sell, b.best_bid(), static_cast<Qty>(std::min<std::int64_t>(a.position, 400)), TimeInForce::IOC);
    } else if (a.position < 0 && b.has_ask() && dollars(b.best_ask()) <= fair_) {
      limit(i, Side::Buy, b.best_ask(), static_cast<Qty>(std::min<std::int64_t>(-a.position, 400)), TimeInForce::IOC);
    }
  }

  void after_trade(std::uint16_t maker, std::uint16_t taker, Side taker_side, Price px, Qty q) {
    last_px_ = px;
    const double n = dollars(px) * q;
    Account& mk = accounts[maker];
    Account& tk = accounts[taker];
    const std::int64_t sq = static_cast<std::int64_t>(q);
    if (taker_side == Side::Buy) {
      tk.position += sq, tk.cash -= n, mk.position -= sq, mk.cash += n;
    } else {
      tk.position -= sq, tk.cash += n, mk.position += sq, mk.cash -= n;
    }
    mk.volume += q;
    tk.volume += q;
    // a market maker hit by a large order steps back for a couple of seconds
    if (mk.kind == Kind::MarketMaker && q >= 400) mk.wide_until = now_ + 2000;
    est_ += kImpact * static_cast<double>(taker_side == Side::Buy ? sq : -sq);
    est_ += 0.05 * (dollars(px) - est_);
    // makers react to a trade within a few milliseconds, not on their next timer tick
    for (Account& a : accounts) {
      if (a.kind == Kind::MarketMaker) a.next_act = std::min(a.next_act, now_ + 3 + wait(15));
    }
    prints.push_back(Print{now_, px, q, taker_side, maker, taker});
  }
};

inline void Events::on_trade(OrderId maker, OrderId taker, Side taker_side, Price px, Qty q) {
  m->after_trade(Market::owner(maker), Market::owner(taker), taker_side, px, q);
}

}  // namespace tickforge::agents
