// Replays Coinbase recordings (scripts/record_coinbase.mjs) through LevelBook and checks
// them: sequence gaps, missed trade ids, and whether any book ever crosses.
//
//   cb_replay data/coinbase/2026-12-04T09.jsonl.gz [more files, in time order]
#include <simdjson.h>
#include <zlib.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "tickforge/level_book.hpp"

using namespace tickforge;
namespace od = simdjson::ondemand;

namespace {

struct Product {
  LevelBook book;
  bool ready = false;  // seen a snapshot since the last (re)connect
  std::uint64_t updates = 0, trades = 0, crossed = 0, trade_id_gaps = 0, last_trade_id = 0;
  Size volume = 0;
  Price last_price = 0;
};

struct Replay {
  std::map<std::string, Product, std::less<>> products;
  std::uint64_t lines = 0, bad_lines = 0, seq_gaps = 0, reconnects = 0, bytes = 0;
  std::int64_t last_seq = -1, first_t = 0, last_t = 0;
  od::parser parser;
  std::vector<char> pad;

  Product& product(std::string_view id) {
    auto it = products.find(id);
    if (it == products.end()) it = products.emplace(std::string(id), Product{}).first;
    return it->second;
  }

  void line(const char* p, std::size_t n) {
    ++lines;
    bytes += n;
    // simdjson reads a little past the end of its input, so give it padded room
    if (pad.size() < n + simdjson::SIMDJSON_PADDING) pad.resize(2 * n + simdjson::SIMDJSON_PADDING);
    std::memcpy(pad.data(), p, n);
    if (handle(n) != simdjson::SUCCESS) ++bad_lines;
  }

  simdjson::error_code handle(std::size_t n) {
    od::document doc;
    if (auto e = parser.iterate(pad.data(), n, pad.size()).get(doc)) return e;
    std::int64_t t;
    if (auto e = doc["t"].get(t)) return e;
    if (!first_t) first_t = t;
    last_t = t;
    od::object m;
    if (auto e = doc["m"].get(m)) return e;
    std::string_view channel;
    if (m["channel"].get(channel)) return simdjson::SUCCESS;  // subscription acks and the like

    std::int64_t seq;
    if (!m["sequence_num"].get(seq)) {
      if (seq == 0 && last_seq >= 0) {
        // a new connection numbers from zero again; its snapshot will rebuild the books
        ++reconnects;
        for (auto& [_, pr] : products) pr.ready = false;
      } else if (last_seq >= 0 && seq != last_seq + 1) {
        ++seq_gaps;
      }
      last_seq = seq;
    }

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
      Product& pr = product(id);
      if (type == "snapshot") {
        pr.book.clear();
        pr.ready = true;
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
        pr.book.set(side == "bid" ? Side::Buy : Side::Sell, price, size);
        ++pr.updates;
      }
      // Coinbase applies a message's updates together, so only check once it is done
      if (pr.ready && pr.book.crossed()) ++pr.crossed;
    }
    return simdjson::SUCCESS;
  }

  simdjson::error_code trades(od::array events) {
    for (auto ev : events) {
      std::string_view type;
      if (auto e = ev["type"].get(type)) return e;
      if (type != "update") continue;  // the snapshot repeats trades from before we joined
      od::array list;
      if (auto e = ev["trades"].get(list)) return e;
      // newest first within a message, so walk the ids from the back
      std::vector<std::pair<std::string, std::uint64_t>> ids;
      for (auto tr : list) {
        std::string_view id, tid, px, qty;
        if (tr["product_id"].get(id) || tr["trade_id"].get(tid) || tr["price"].get(px) ||
            tr["size"].get(qty)) {
          return simdjson::INCORRECT_TYPE;
        }
        Product& pr = product(id);
        Price price;
        Size size;
        std::int64_t trade_id;
        if (!parse_fixed(px, 4, price) || !parse_fixed(qty, 8, size) || !parse_fixed(tid, 0, trade_id)) {
          return simdjson::NUMBER_ERROR;
        }
        ++pr.trades;
        pr.volume += size;
        pr.last_price = price;
        ids.emplace_back(std::string(id), static_cast<std::uint64_t>(trade_id));
      }
      for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
        Product& pr = product(it->first);
        if (pr.last_trade_id && it->second > pr.last_trade_id + 1) pr.trade_id_gaps += it->second - pr.last_trade_id - 1;
        if (it->second > pr.last_trade_id) pr.last_trade_id = it->second;
      }
    }
    return simdjson::SUCCESS;
  }
};

bool read_file(const char* path, Replay& r) {
  gzFile f = gzopen(path, "rb");
  if (!f) {
    std::fprintf(stderr, "cannot open %s\n", path);
    return false;
  }
  gzbuffer(f, 1 << 20);
  std::vector<char> buf(16 << 20);
  std::size_t have = 0;
  for (;;) {
    if (have == buf.size()) buf.resize(buf.size() * 2);  // one line bigger than the buffer
    int got = gzread(f, buf.data() + have, static_cast<unsigned>(buf.size() - have));
    if (got <= 0) break;
    have += static_cast<std::size_t>(got);
    std::size_t start = 0;
    for (;;) {
      const void* nl = std::memchr(buf.data() + start, '\n', have - start);
      if (!nl) break;
      std::size_t end = static_cast<const char*>(nl) - buf.data();
      r.line(buf.data() + start, end - start);
      start = end + 1;
    }
    std::memmove(buf.data(), buf.data() + start, have - start);
    have -= start;
  }
  // a recording that is still being written can end mid-line; that line is dropped
  int err;
  gzerror(f, &err);
  gzclose(f);
  return err == Z_OK || err == Z_BUF_ERROR;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: cb_replay FILE.jsonl.gz [FILE...]\n");
    return 2;
  }
  auto r = std::make_unique<Replay>();
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 1; i < argc; ++i) read_file(argv[i], *r);
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  std::uint64_t updates = 0;
  for (auto& [_, pr] : r->products) updates += pr.updates;
  std::printf("%llu messages (%.1f MB of JSON), %.1f minutes of market time\n",
              (unsigned long long)r->lines, r->bytes / 1e6, (r->last_t - r->first_t) / 60000.0);
  std::printf("replayed in %.2f s: %.2f M messages/s, %.1f M book updates/s, %.0f MB/s of JSON\n", secs,
              r->lines / secs / 1e6, updates / secs / 1e6, r->bytes / secs / 1e6);
  std::printf("unparsed lines %llu, sequence gaps %llu, reconnects %llu\n\n",
              (unsigned long long)r->bad_lines, (unsigned long long)r->seq_gaps,
              (unsigned long long)r->reconnects);
  std::printf("%-9s %11s %9s %14s %8s %10s %13s %13s\n", "product", "updates", "trades", "volume", "crossed",
              "id gaps", "best bid", "best ask");
  for (auto& [id, pr] : r->products) {
    const LevelBook& b = pr.book;
    std::printf("%-9s %11llu %9llu %14.4f %8llu %10llu %13.2f %13.2f\n", id.c_str(),
                (unsigned long long)pr.updates, (unsigned long long)pr.trades,
                static_cast<double>(pr.volume) / kSizeScale, (unsigned long long)pr.crossed,
                (unsigned long long)pr.trade_id_gaps,
                b.has_bid() ? static_cast<double>(b.best_bid()) / kPriceScale : 0.0,
                b.has_ask() ? static_cast<double>(b.best_ask()) / kPriceScale : 0.0);
  }
  return 0;
}
