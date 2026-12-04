#pragma once
// Reader for Coinbase recordings (scripts/record_coinbase.mjs): gzipped JSON lines of
// {"t": receive ms, "m": message}. It parses level2 and market_trades messages with
// simdjson and calls a handler, the same way itch.hpp drives an ITCH handler:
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
#include <simdjson.h>
#include <zlib.h>

#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "level_book.hpp"

namespace tickforge::coinbase {

namespace od = simdjson::ondemand;

struct Counters {
  std::uint64_t lines = 0, bad_lines = 0, bytes = 0, seq_gaps = 0, reconnects = 0;
  std::int64_t first_t = 0, last_t = 0;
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
  /// last line is dropped.
  bool read_file(const char* path) {
    gzFile f = gzopen(path, "rb");
    if (!f) {
      std::fprintf(stderr, "cannot open %s\n", path);
      return false;
    }
    gzbuffer(f, 1 << 20);
    std::vector<char> buf(16 << 20);
    std::size_t have = 0;
    for (;;) {
      if (have == buf.size()) buf.resize(buf.size() * 2);  // a line longer than the buffer
      int got = gzread(f, buf.data() + have, static_cast<unsigned>(buf.size() - have));
      if (got <= 0) break;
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
    gzclose(f);
    return true;
  }

 private:
  Handler& h_;
  od::parser parser_;
  std::vector<char> pad_;
  std::int64_t last_seq_ = -1;

  simdjson::error_code handle(std::size_t n) {
    od::document doc;
    if (auto e = parser_.iterate(pad_.data(), n, pad_.size()).get(doc)) return e;
    std::int64_t t;
    if (auto e = doc["t"].get(t)) return e;
    if (!counters.first_t) counters.first_t = t;
    counters.last_t = t;
    od::object m;
    if (auto e = doc["m"].get(m)) return e;
    std::string_view channel;
    if (m["channel"].get(channel)) return simdjson::SUCCESS;  // subscription acks and the like

    std::int64_t seq;
    if (!m["sequence_num"].get(seq)) {
      if (seq == 0 && last_seq_ >= 0) {
        // a new connection numbers from zero again; its snapshot rebuilds the books
        ++counters.reconnects;
        h_.on_reconnect();
      } else if (last_seq_ >= 0 && seq != last_seq_ + 1) {
        ++counters.seq_gaps;
        h_.on_sequence_gap();
      }
      last_seq_ = seq;
    }

    h_.on_message(t);
    od::array events;
    if (auto e = m["events"].get(events)) return e;
    if (channel == "l2_data") return l2(events);
    if (channel == "market_trades") return trades(events);
    return simdjson::SUCCESS;
  }

  simdjson::error_code l2(od::array events) {
    for (auto ev : events) {
      std::string_view type, id;
      if (auto e = ev["type"].get(type)) return e;
      if (auto e = ev["product_id"].get(id)) return e;
      if (type == "snapshot") h_.on_snapshot(id);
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
        h_.on_level(id, side == "bid" ? Side::Buy : Side::Sell, price, size);
      }
      h_.on_level_batch_done(id);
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

  simdjson::error_code trades(od::array events) {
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
    for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
      h_.on_trade(it->id, it->price, it->size, it->maker, it->trade_id);
    }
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
