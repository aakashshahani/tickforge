// Nasdaq TotalView-ITCH 5.0 parser.
//
// The feed is a stream of messages, each preceded by a 2-byte big-endian length. Every
// message starts with the same 11-byte header (type, stock locate, tracking number,
// 6-byte nanosecond timestamp), and all integers are big-endian. Prices are 4-byte
// integers with four implied decimals, which is exactly tickforge's Price unit.
//
// Field offsets below follow the ITCH 5.0 specification. Only the messages that move
// the order book (plus the stock directory and system events) are decoded; anything
// else is skipped using its length prefix, so new message types can't derail parsing.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "types.hpp"

namespace tickforge::itch {

inline std::uint16_t be16(const std::uint8_t* p) { return std::uint16_t(p[0] << 8 | p[1]); }
inline std::uint32_t be32(const std::uint8_t* p) {
  return std::uint32_t(p[0]) << 24 | std::uint32_t(p[1]) << 16 | std::uint32_t(p[2]) << 8 | p[3];
}
inline std::uint64_t be48(const std::uint8_t* p) {
  return std::uint64_t(be16(p)) << 32 | be32(p + 2);
}
inline std::uint64_t be64(const std::uint8_t* p) {
  return std::uint64_t(be32(p)) << 32 | be32(p + 4);
}

// 8-character, space-padded stock symbol -> trimmed string
inline std::string symbol(const std::uint8_t* p) {
  std::size_t n = 8;
  while (n > 0 && p[n - 1] == ' ') --n;
  return std::string(reinterpret_cast<const char*>(p), n);
}

struct Header {
  char type;
  std::uint16_t locate;  // per-day index of the stock, set by the stock directory
  std::uint64_t ts;      // nanoseconds since midnight
};

// Handlers inherit from this and override what they care about.
struct NullHandler {
  void on_system(const Header&, char /*event*/) {}
  void on_stock(const Header&, const std::string& /*symbol*/, std::uint32_t /*round_lot*/) {}
  // 'H' halted, 'P' paused, 'Q' quotation only, 'T' trading
  void on_trading_state(const Header&, char /*state*/) {}
  void on_add(const Header&, OrderId, Side, Qty, Price) {}
  void on_executed(const Header&, OrderId, Qty, std::uint64_t /*match*/) {}
  void on_executed_at(const Header&, OrderId, Qty, std::uint64_t /*match*/, Price) {}
  void on_cancel(const Header&, OrderId, Qty) {}
  void on_delete(const Header&, OrderId) {}
  void on_replace(const Header&, OrderId /*old*/, OrderId /*new*/, Qty, Price) {}
  void on_hidden_trade(const Header&, Side, Qty, Price, std::uint64_t /*match*/) {}
  void on_cross(const Header&, std::uint64_t /*shares*/, Price, char /*cross_type*/) {}
  void on_other(const Header&) {}
};

struct Stats {
  std::uint64_t messages = 0;
  std::uint64_t by_type[256] = {};
  std::uint64_t size_mismatches = 0;  // a decoded type whose length didn't match the spec
};

// Expected lengths for the message types we decode (ITCH 5.0, section 1).
constexpr std::uint16_t expected_length(char type) {
  switch (type) {
    case 'S': return 12;
    case 'R': return 39;
    case 'H': return 25;
    case 'A': return 36;
    case 'F': return 40;
    case 'E': return 31;
    case 'C': return 36;
    case 'X': return 23;
    case 'D': return 19;
    case 'U': return 35;
    case 'P': return 44;
    case 'Q': return 40;
    default: return 0;
  }
}

// Parse as many complete messages as `buf` holds. Returns the number of bytes consumed;
// a trailing partial message is left for the caller to carry over.
template <class Handler>
std::size_t parse(const std::uint8_t* buf, std::size_t len, Handler& h, Stats& stats) {
  std::size_t pos = 0;
  while (pos + 2 <= len) {
    const std::uint16_t n = be16(buf + pos);
    if (pos + 2 + n > len) break;
    const std::uint8_t* m = buf + pos + 2;
    pos += 2 + n;
    if (n < 11) continue;

    const Header hd{static_cast<char>(m[0]), be16(m + 1), be48(m + 5)};
    ++stats.messages;
    ++stats.by_type[static_cast<std::uint8_t>(hd.type)];
    const std::uint16_t want = expected_length(hd.type);
    if (want && n != want) {
      ++stats.size_mismatches;
      continue;
    }

    switch (hd.type) {
      case 'S':
        h.on_system(hd, static_cast<char>(m[11]));
        break;
      case 'R':
        h.on_stock(hd, symbol(m + 11), be32(m + 21));
        break;
      case 'H':
        h.on_trading_state(hd, static_cast<char>(m[19]));
        break;
      case 'A':
      case 'F':  // F is A plus a market participant id, which we don't need
        h.on_add(hd, be64(m + 11), m[19] == 'B' ? Side::Buy : Side::Sell, be32(m + 20),
                 be32(m + 32));
        break;
      case 'E':
        h.on_executed(hd, be64(m + 11), be32(m + 19), be64(m + 23));
        break;
      case 'C':
        h.on_executed_at(hd, be64(m + 11), be32(m + 19), be64(m + 23), be32(m + 32));
        break;
      case 'X':
        h.on_cancel(hd, be64(m + 11), be32(m + 19));
        break;
      case 'D':
        h.on_delete(hd, be64(m + 11));
        break;
      case 'U':
        h.on_replace(hd, be64(m + 11), be64(m + 19), be32(m + 27), be32(m + 31));
        break;
      case 'P':
        h.on_hidden_trade(hd, m[19] == 'B' ? Side::Buy : Side::Sell, be32(m + 20), be32(m + 32),
                          be64(m + 36));
        break;
      case 'Q':
        h.on_cross(hd, be64(m + 11), be32(m + 27), static_cast<char>(m[39]));
        break;
      default:
        h.on_other(hd);
    }
  }
  return pos;
}

}  // namespace tickforge::itch
