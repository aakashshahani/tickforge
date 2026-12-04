// Basic types shared by the order book, the matching engine and the feed parsers.
#pragma once

#include <cstdint>
#include <limits>

namespace tickforge {

// Prices are integers in 1/10,000 of a dollar, the same unit Nasdaq ITCH uses, so a
// replayed message never goes through floating point.
using Price = std::int64_t;
using Qty = std::uint32_t;
using OrderId = std::uint64_t;

constexpr Price kPriceScale = 10'000;
constexpr Price kMaxPrice = std::numeric_limits<Price>::max() / 4;

enum class Side : std::uint8_t { Buy, Sell };

constexpr Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

enum class TimeInForce : std::uint8_t {
  Day,  // rest whatever doesn't fill
  IOC,  // immediate or cancel: fill what you can now, cancel the rest
  FOK,  // fill or kill: fill all of it now or do nothing
};

// Why an order was rejected or removed.
enum class Reason : std::uint8_t {
  None,
  DuplicateId,
  UnknownOrder,
  BadQuantity,
  BadPrice,
  CannotFillInFull,  // FOK that couldn't complete
  Unfilled,          // IOC remainder, or a market order with nothing to hit
  Cancelled,
  PoolExhausted,
};

}  // namespace tickforge
