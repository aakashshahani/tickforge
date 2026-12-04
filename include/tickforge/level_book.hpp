#pragma once
// A price-level book: one aggregate size per price, no individual orders. This is what
// public crypto feeds publish (Coinbase level2 says "the size at 50,123.45 is now 0.37"),
// as opposed to ITCH, which names every order.
//
// Same layout trick as OrderBook: each side is a sorted vector with the best price at the
// back, so the updates that matter (near the touch) touch the end of the vector.
#include <algorithm>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

#include "types.hpp"

namespace tickforge {

/// Fixed-point size, 1e-8 of a unit (a satoshi for bitcoin).
using Size = std::int64_t;
inline constexpr Size kSizeScale = 100'000'000;

/// "50123.45" -> 501234500 with 4 decimals. Exact: no floating point anywhere.
/// Digits past `decimals` are truncated; returns false on anything that isn't a number,
/// and on numbers too big to hold once scaled (the fuzzer found that one: a long enough
/// digit string used to overflow, which in C++ is undefined behaviour, not just a wrong
/// answer).
inline bool parse_fixed(std::string_view s, int decimals, std::int64_t& out) {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  if (decimals < 0 || decimals > 18) return false;
  std::int64_t whole = 0, frac = 0;
  int frac_digits = 0;
  bool dot = false, any = false;
  for (char c : s) {
    if (c == '.') {
      if (dot) return false;
      dot = true;
    } else if (c >= '0' && c <= '9') {
      any = true;
      const int d = c - '0';
      if (!dot) {
        if (whole > (kMax - d) / 10) return false;
        whole = whole * 10 + d;
      } else if (frac_digits < decimals) {
        frac = frac * 10 + d;  // at most 18 digits: always fits
        ++frac_digits;
      }
    } else {
      return false;
    }
  }
  for (; frac_digits < decimals; ++frac_digits) frac *= 10;
  std::int64_t scale = 1;
  for (int i = 0; i < decimals; ++i) scale *= 10;
  if (whole > (kMax - frac) / scale) return false;
  out = whole * scale + frac;
  return any;
}

class LevelBook {
 public:
  struct Level {
    Price price;
    Size size;
  };

  /// Set the size at a price; zero removes the level.
  void set(Side side, Price price, Size size) {
    auto& v = side == Side::Buy ? bids_ : asks_;
    // bids ascend and asks descend, so "better" is "later" on both sides
    auto it = side == Side::Buy
                  ? std::lower_bound(v.begin(), v.end(), price,
                                     [](const Level& l, Price p) { return l.price < p; })
                  : std::lower_bound(v.begin(), v.end(), price,
                                     [](const Level& l, Price p) { return l.price > p; });
    const bool found = it != v.end() && it->price == price;
    if (size <= 0) {
      if (found) v.erase(it);
    } else if (found) {
      it->size = size;
    } else {
      v.insert(it, Level{price, size});
    }
  }

  void clear() {
    bids_.clear();
    asks_.clear();
  }

  bool has_bid() const { return !bids_.empty(); }
  bool has_ask() const { return !asks_.empty(); }
  Price best_bid() const { return bids_.back().price; }
  Price best_ask() const { return asks_.back().price; }
  bool crossed() const { return has_bid() && has_ask() && best_bid() >= best_ask(); }

  std::size_t depth(Side side) const { return (side == Side::Buy ? bids_ : asks_).size(); }
  /// i-th level from the touch
  const Level& level(Side side, std::size_t i) const {
    const auto& v = side == Side::Buy ? bids_ : asks_;
    return v[v.size() - 1 - i];
  }
  /// size resting at exactly this price (0 if none)
  Size size_at(Side side, Price price) const {
    const auto& v = side == Side::Buy ? bids_ : asks_;
    for (std::size_t i = v.size(); i-- > 0;) {
      if (v[i].price == price) return v[i].size;
      if (side == Side::Buy ? v[i].price < price : v[i].price > price) break;
    }
    return 0;
  }

 private:
  std::vector<Level> bids_;
  std::vector<Level> asks_;
};

}  // namespace tickforge
