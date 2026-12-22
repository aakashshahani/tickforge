#pragma once
// Reader for Coinbase recordings (scripts/record_coinbase.mjs): gzipped JSON lines of
// {"t": receive ms, "c": connection, "m": message}. It parses level2 and market_trades
// messages with simdjson and calls a handler, the same way itch.hpp drives an ITCH handler:
//
//   on_message(t_ms)                         before each message's events
//   on_snapshot(product)                     a full book follows: clear yours
//   on_level(product, side, price, size)     the size at a price is now `size` (0 = gone)
//   on_level_batch_done(product)             a message's updates for this product are applied
//   on_trade(product, price, size, maker_side, trade_id)
//   on_reconnect()                           the feed restarted; books are stale until a snapshot
//   on_sequence_gap()                        a message went missing
//
// Prices are fixed point in kPriceScale units, sizes in kSizeScale units (level_book.hpp).
//
// A/B recordings. The recorder can hold two connections to the same feed (lines tagged
// "c": 0 or 1), the way exchange feed handlers subscribe to both an A and a B line. The
// reader then keeps a book per connection and passes one connection's book updates on.
// If that connection drops or skips a message, it switches to the other one at once,
// handing the handler the other connection's current book as a snapshot. Trades from both
// are merged and de-duplicated by trade id, so a trade only goes missing if both
// connections missed it. One that only the slower connection has arrives late, after
// newer trades: on_trade ids are unique but not always rising. Recordings without "c" are read exactly as before.
#include <simdjson.h>
#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "level_book.hpp"

namespace tickforge::coinbase {

namespace od = simdjson::ondemand;

struct Counters {
  std::uint64_t lines = 0, bad_lines = 0, bytes = 0, seq_gaps = 0, reconnects = 0;
  std::uint64_t failovers = 0;  // A/B recordings: switches to the other connection
  std::uint64_t duplicate_trades = 0;  // trades both connections delivered (dropped once)
  std::uint64_t late_trades = 0;       // trades delivered after a newer one
  std::uint64_t truncated_files = 0;   // files whose gzip stream ended early or was damaged
  std::int64_t first_t = 0, last_t = 0;
};

/// Which of the most recent kWindow ids have been seen: one bit each, indexed by id modulo
/// the window, which slides up with the newest id (the scheme IPsec uses against replayed
/// packets). Keeping only the newest id is not enough with two connections: a trade the
/// faster one missed is below it when the slower one delivers it, and would be dropped.
class RecentIds {
 public:
  static constexpr std::uint64_t kWindow = 1 << 16;  // 8 KB a product

  /// True the first time an id is given. An id older than the window can't be checked,
  /// so it counts as seen.
  bool insert(std::uint64_t id) {
    if (bits_.empty()) {
      bits_.assign(kWindow / 64, 0);
      newest_ = id;
    } else if (id > newest_) {
      if (id - newest_ >= kWindow) {
        std::fill(bits_.begin(), bits_.end(), 0);
      } else {
        for (std::uint64_t i = newest_ + 1; i <= id; ++i) word(i) &= ~mask(i);
      }
      newest_ = id;
    } else if (newest_ - id >= kWindow) {
      return false;
    }
    if (word(id) & mask(id)) return false;
    word(id) |= mask(id);
    return true;
  }

  std::uint64_t newest() const { return newest_; }

 private:
  std::uint64_t& word(std::uint64_t id) { return bits_[id % kWindow / 64]; }
  static std::uint64_t mask(std::uint64_t id) { return std::uint64_t{1} << (id % 64); }
  std::vector<std::uint64_t> bits_;
  std::uint64_t newest_ = 0;
};

template <class Handler>
class Reader {
 public:
  explicit Reader(Handler& h) : h_(h) {}

  Counters counters;

  /// Feed one line (without the newline).
  void line(const char* p, std::size_t n) {
    ++counters.lines;
    counters.bytes += n;
    // simdjson reads a little past the end of its input, so give it padded room
    if (pad_.size() < n + simdjson::SIMDJSON_PADDING) pad_.resize(2 * n + simdjson::SIMDJSON_PADDING);
    std::memcpy(pad_.data(), p, n);
    if (handle(n) != simdjson::SUCCESS) ++counters.bad_lines;
  }

  /// Read a whole .jsonl.gz file. A file still being recorded can end mid-line; that
  /// last line is dropped. Returns false (with a warning, and counters.truncated_files
  /// counted) if the gzip stream ends early or is damaged: everything up to that point has
  /// been read, but the file is not complete. The hour the recorder is still writing always
  /// looks like this; any other file that does is a problem.
  bool read_file(const char* path) {
    gzFile f = gzopen(path, "rb");
    if (!f) {
      std::fprintf(stderr, "cannot open %s\n", path);
      return false;
    }
    gzbuffer(f, 1 << 20);
    std::vector<char> buf(16 << 20);
    std::size_t have = 0;
    std::uint64_t read_bytes = 0;
    int got = 0;
    for (;;) {
      if (have == buf.size()) buf.resize(buf.size() * 2);  // a line longer than the buffer
      got = gzread(f, buf.data() + have, static_cast<unsigned>(buf.size() - have));
      if (got <= 0) break;
      read_bytes += static_cast<std::uint64_t>(got);
      have += static_cast<std::size_t>(got);
      std::size_t start = 0;
      for (;;) {
        const void* nl = std::memchr(buf.data() + start, '\n', have - start);
        if (!nl) break;
        const std::size_t end = static_cast<std::size_t>(static_cast<const char*>(nl) - buf.data());
        line(buf.data() + start, end - start);
        start = end + 1;
      }
      std::memmove(buf.data(), buf.data() + start, have - start);
      have -= start;
    }
    // zlib reports a stream cut short (Z_BUF_ERROR) through gzerror, not through gzread's
    // return value, so a truncated file otherwise looks like a clean end
    int err = Z_OK;
    const char* msg = gzerror(f, &err);
    const std::string why = msg && *msg ? msg : "read error";  // msg dies with gzclose
    gzclose(f);
    if (got < 0 || (err != Z_OK && err != Z_STREAM_END)) {
      ++counters.truncated_files;
      std::fprintf(stderr, "warning: %s ended early after %llu bytes of JSON (%s)\n", path,
                   static_cast<unsigned long long>(read_bytes), why.c_str());
      return false;
    }
    return true;
  }

 private:
  // one feed connection (an A or B line)
  struct Line {
    std::int64_t last_seq = -1;
    bool ready = false;  // has a snapshot it can be trusted from
    std::map<std::string, LevelBook, std::less<>> books;  // only kept for A/B recordings
  };

  Handler& h_;
  od::parser parser_;
  std::vector<char> pad_;
  Line lines_[2];
  int active_ = 0;
  bool dual_ = false;
  std::vector<std::pair<std::string, RecentIds>> seen_trades_;  // per product

  /// The connection being followed can't be trusted any more: switch to the other one if
  /// it can, otherwise tell the handler its books are stale until the next snapshot.
  void lost_active() {
    const int other = 1 - active_;
    if (dual_ && lines_[other].ready) {
      active_ = other;
      ++counters.failovers;
      for (auto& [id, book] : lines_[other].books) {
        h_.on_snapshot(id);
        // worst prices first: books keep the best at the back of a vector, so this way
        // every level is an append instead of an insert at the front
        for (Side s : {Side::Buy, Side::Sell}) {
          for (std::size_t i = book.depth(s); i-- > 0;) h_.on_level(id, s, book.level(s, i).price, book.level(s, i).size);
        }
        h_.on_level_batch_done(id);
      }
      return;
    }
    h_.on_reconnect();
  }

  simdjson::error_code handle(std::size_t n) {
    od::document doc;
    if (auto e = parser_.iterate(pad_.data(), n, pad_.size()).get(doc)) return e;
    std::int64_t t;
    if (auto e = doc["t"].get(t)) return e;
    if (!counters.first_t) counters.first_t = t;
    counters.last_t = t;
    std::int64_t c = 0;
    if (doc["c"].get(c) == simdjson::SUCCESS) dual_ = true;
    const int conn = c == 1 ? 1 : 0;
    Line& line = lines_[conn];
    od::object m;
    if (auto e = doc["m"].get(m)) return e;
    std::string_view channel;
    if (m["channel"].get(channel)) return simdjson::SUCCESS;  // subscription acks and the like

    std::int64_t seq;
    if (!m["sequence_num"].get(seq)) {
      if (seq == 0 && line.last_seq >= 0) {
        // a new connection numbers from zero again; its snapshot rebuilds its books
        ++counters.reconnects;
        line.ready = false;
        if (conn == active_) lost_active();
      } else if (line.last_seq >= 0 && seq != line.last_seq + 1) {
        ++counters.seq_gaps;
        if (dual_) {
          line.ready = false;  // its books may be missing an update until it reconnects
          if (conn == active_) lost_active();
        } else {
          h_.on_sequence_gap();
        }
      }
      line.last_seq = seq;
    }
    // at the start, follow whichever connection has a book first
    if (dual_ && !lines_[active_].ready && lines_[1 - active_].ready) lost_active();

    od::array events;
    if (auto e = m["events"].get(events)) return e;
    if (channel == "l2_data") {
      if (conn == active_) h_.on_message(t);
      return l2(events, conn);
    }
    if (channel == "market_trades") return trades(events, conn, t);
    if (conn == active_) h_.on_message(t);
    return simdjson::SUCCESS;
  }

  simdjson::error_code l2(od::array events, int conn) {
    Line& line = lines_[conn];
    const bool pass = conn == active_;
    for (auto ev : events) {
      std::string_view type, id;
      if (auto e = ev["type"].get(type)) return e;
      if (auto e = ev["product_id"].get(id)) return e;
      LevelBook* shadow = nullptr;
      if (dual_) {
        auto it = line.books.find(id);
        if (it == line.books.end()) it = line.books.emplace(std::string(id), LevelBook{}).first;
        shadow = &it->second;
      }
      if (type == "snapshot") {
        if (shadow) shadow->clear();
        line.ready = true;
        if (pass) h_.on_snapshot(id);
      }
      od::array ups;
      if (auto e = ev["updates"].get(ups)) return e;
      for (auto u : ups) {
        std::string_view side, px, qty;
        if (u["side"].get(side) || u["price_level"].get(px) || u["new_quantity"].get(qty)) {
          return simdjson::INCORRECT_TYPE;
        }
        Price price;
        Size size;
        if (!parse_fixed(px, 4, price) || !parse_fixed(qty, 8, size)) return simdjson::NUMBER_ERROR;
        const Side s = side == "bid" ? Side::Buy : Side::Sell;
        if (shadow) shadow->set(s, price, size);
        if (pass) h_.on_level(id, s, price, size);
      }
      if (pass) h_.on_level_batch_done(id);
    }
    return simdjson::SUCCESS;
  }

  struct Trade {
    std::string_view id;
    Price price;
    Size size;
    Side maker;
    std::uint64_t trade_id;
  };

  RecentIds& seen_trades(std::string_view id) {
    for (auto& [p, v] : seen_trades_) {
      if (p == id) return v;
    }
    return seen_trades_.emplace_back(std::string(id), RecentIds{}).second;
  }

  simdjson::error_code trades(od::array events, int conn, std::int64_t t) {
    std::vector<Trade> batch;
    for (auto ev : events) {
      std::string_view type;
      if (auto e = ev["type"].get(type)) return e;
      if (type != "update") continue;  // the snapshot repeats trades from before we joined
      od::array list;
      if (auto e = ev["trades"].get(list)) return e;
      for (auto tr : list) {
        std::string_view id, tid, px, qty, side;
        if (tr["product_id"].get(id) || tr["trade_id"].get(tid) || tr["price"].get(px) ||
            tr["size"].get(qty) || tr["side"].get(side)) {
          return simdjson::INCORRECT_TYPE;
        }
        Trade t{id, 0, 0, side == "BUY" ? Side::Buy : Side::Sell, 0};
        std::int64_t trade_id;
        if (!parse_fixed(px, 4, t.price) || !parse_fixed(qty, 8, t.size) || !parse_fixed(tid, 0, trade_id)) {
          return simdjson::NUMBER_ERROR;
        }
        t.trade_id = static_cast<std::uint64_t>(trade_id);
        batch.push_back(t);
      }
    }
    // Coinbase lists a batch newest first; hand them over in the order they happened.
    // The side field names the resting (maker) order: checked against the book, SELL
    // trades print at the ask.
    // With two connections the first to deliver a trade wins and the other's copy is dropped.
    bool told = false;
    for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
      RecentIds& seen = seen_trades(it->id);
      if (!seen.insert(it->trade_id)) {
        ++counters.duplicate_trades;
        continue;
      }
      if (it->trade_id < seen.newest()) ++counters.late_trades;
      if (!told) h_.on_message(t), told = true;
      h_.on_trade(it->id, it->price, it->size, it->maker, it->trade_id);
    }
    if (!told && conn == active_) h_.on_message(t);
    return simdjson::SUCCESS;
  }
};

/// A handler with every callback empty, to inherit from and override what you need.
struct NullHandler {
  void on_message(std::int64_t) {}
  void on_snapshot(std::string_view) {}
  void on_level(std::string_view, Side, Price, Size) {}
  void on_level_batch_done(std::string_view) {}
  void on_trade(std::string_view, Price, Size, Side, std::uint64_t) {}
  void on_reconnect() {}
  void on_sequence_gap() {}
};

}  // namespace tickforge::coinbase
