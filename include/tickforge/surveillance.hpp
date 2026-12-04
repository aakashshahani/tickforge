#pragma once
// Flags "flash liquidity": a large amount of size that appears near the touch and is
// pulled again within moments, without trading. That is the footprint spoofing leaves in
// a price-level feed: post a wall to lean on the price, cancel it before anyone can hit it.
//
// A public feed doesn't say who placed what, so an alert means "this looked like a spoof",
// not "this was one". Proving intent needs the account behind the orders, which only the
// exchange has. That's why the detector is measured on planted episodes (tools/surveil.cpp)
// as well as on what it finds in real data.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "level_book.hpp"

namespace tickforge::surveil {

struct Params {
  double min_notional = 250'000;  // $ that has to appear in one go
  double max_distance_bps = 10;  // how close to the mid it has to be
  std::int64_t max_life_ms = 2000;  // pulled within this long
  double pulled_fraction = 0.8;  // this much of the added size has to go
};

struct Alert {
  std::int64_t t_add, t_pull;
  Side side;
  Price price;
  Size size;
  double notional;
  double distance_bps;
};

class FlashDetector {
 public:
  explicit FlashDetector(Params p = {}) : p_(p) {}

  /// A level changed from `old_size` to `new_size`; `mid` is the mid before the change.
  void on_level(Side side, Price price, Size old_size, Size new_size, std::int64_t t, double mid) {
    if (new_size > old_size) {
      const Size added = new_size - old_size;
      const double dollars = static_cast<double>(price) / kPriceScale;
      const double notional = dollars * static_cast<double>(added) / kSizeScale;
      const double dist = mid > 0 ? std::abs(dollars - mid) / mid * 1e4 : 1e9;
      if (notional >= p_.min_notional && dist <= p_.max_distance_bps) {
        watch_.push_back({side, price, old_size, added, t, notional, dist});
      }
      return;
    }
    for (auto it = watch_.begin(); it != watch_.end();) {
      if (it->side == side && it->price == price) {
        const Size left = std::max<Size>(0, new_size - it->base);
        if (left <= static_cast<Size>(static_cast<double>(it->added) * (1 - p_.pulled_fraction))) {
          if (t - it->t <= p_.max_life_ms) {
            alerts.push_back({it->t, t, side, price, it->added, it->notional, it->distance});
          }
          it = watch_.erase(it);
          continue;
        }
      }
      ++it;
    }
  }

  /// A trade at this price means the size was real enough to be hit: stop watching it.
  void on_trade(Price price, Side maker) {
    std::erase_if(watch_, [&](const Watch& w) { return w.side == maker && w.price == price; });
  }

  /// Forget walls that stayed longer than a spoof would.
  void expire(std::int64_t t) {
    std::erase_if(watch_, [&](const Watch& w) { return t - w.t > p_.max_life_ms; });
  }

  std::vector<Alert> alerts;

 private:
  struct Watch {
    Side side;
    Price price;
    Size base;  // size at the level before the jump
    Size added;
    std::int64_t t;
    double notional, distance;
  };
  Params p_;
  std::vector<Watch> watch_;
};

}  // namespace tickforge::surveil
