#pragma once
// The order flow the crash drills send to the exchange (tools/failover.cpp,
// tools/replicate.cpp): deterministic for a seed, so a backup taking over can tell which
// orders came after the last one it has. In a real exchange those are the orders that
// were never acknowledged, and clients resend them.
#include <algorithm>
#include <cstdint>
#include <random>

#include "tickforge/journal.hpp"

namespace tickforge {

class OrderFlow {
 public:
  explicit OrderFlow(std::uint64_t seed) : rng_(seed) {}

  journal::Record next() {
    journal::Record r{};
    const unsigned k = rng_() % 100;
    mid_ += (static_cast<Price>(rng_() % 3) - 1) * 100;
    if (k < 70 || next_id_ < 50) {
      r.type = journal::Type::New;
      r.order_id = next_id_++;
      r.side = rng_() & 1 ? Side::Buy : Side::Sell;
      const Price off = static_cast<Price>(rng_() % 10) * 100 - 200;  // some cross, most rest
      r.price = r.side == Side::Buy ? mid_ - off : mid_ + off;
      r.qty = static_cast<Qty>(100 * (1 + rng_() % 5));
      r.tif = TimeInForce::Day;
      r.market = k < 6;
    } else if (k < 92) {
      r.type = journal::Type::Cancel;
      r.order_id = next_id_ - 1 - rng_() % std::min<std::uint64_t>(next_id_ - 1, 2000);
    } else {
      r.type = journal::Type::Modify;
      r.order_id = next_id_ - 1 - rng_() % std::min<std::uint64_t>(next_id_ - 1, 2000);
      r.price = mid_;
      r.qty = static_cast<Qty>(100 * (1 + rng_() % 3));
    }
    return r;
  }

 private:
  std::mt19937_64 rng_;
  Price mid_ = 100 * kPriceScale;
  std::uint64_t next_id_ = 1;
};

}  // namespace tickforge
