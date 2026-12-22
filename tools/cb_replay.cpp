// Replays Coinbase recordings (scripts/record_coinbase.mjs) through LevelBook and checks
// them: sequence gaps, missed trade ids, and whether any book ever crosses.
//
//   cb_replay data/coinbase/2026-12-04T09.jsonl.gz [more files, in time order]
#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <string>

#include "tickforge/coinbase.hpp"

using namespace tickforge;

namespace {

struct Product {
  LevelBook book;
  bool ready = false;  // seen a snapshot since the last (re)connect
  std::uint64_t updates = 0, trades = 0, crossed = 0, trade_id_gaps = 0, last_trade_id = 0;
  Size volume = 0;
};

struct Check : coinbase::NullHandler {
  std::map<std::string, Product, std::less<>> products;

  Product& product(std::string_view id) {
    auto it = products.find(id);
    if (it == products.end()) it = products.emplace(std::string(id), Product{}).first;
    return it->second;
  }

  void on_snapshot(std::string_view id) {
    Product& p = product(id);
    p.book.clear();
    p.ready = true;
  }
  void on_level(std::string_view id, Side s, Price px, Size sz) {
    Product& p = product(id);
    p.book.set(s, px, sz);
    ++p.updates;
  }
  // Coinbase applies a message's updates together, so only check once they are all in
  void on_level_batch_done(std::string_view id) {
    Product& p = product(id);
    if (p.ready && p.book.crossed()) ++p.crossed;
  }
  void on_trade(std::string_view id, Price, Size sz, Side, std::uint64_t tid) {
    Product& p = product(id);
    ++p.trades;
    p.volume += sz;
    if (p.last_trade_id && tid > p.last_trade_id + 1) p.trade_id_gaps += tid - p.last_trade_id - 1;
    // a late trade fills one of the ids counted as missing
    if (tid < p.last_trade_id && p.trade_id_gaps) --p.trade_id_gaps;
    if (tid > p.last_trade_id) p.last_trade_id = tid;
  }
  void on_reconnect() {
    for (auto& [_, p] : products) p.ready = false;
  }
};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: cb_replay FILE.jsonl.gz [FILE...]\n"
                         "exit status 1 if they hold no book updates, 3 if any file ended early (a truncated or damaged gzip)\n");
    return 2;
  }
  auto check = std::make_unique<Check>();
  coinbase::Reader<Check> reader(*check);
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 1; i < argc; ++i) reader.read_file(argv[i]);
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  const auto& c = reader.counters;

  std::uint64_t updates = 0;
  for (auto& [_, p] : check->products) updates += p.updates;
  std::printf("%llu messages (%.1f MB of JSON), %.1f minutes of market time\n",
              (unsigned long long)c.lines, c.bytes / 1e6, (c.last_t - c.first_t) / 60000.0);
  std::printf("replayed in %.2f s: %.1f M book updates/s, %.0f MB/s of JSON\n", secs,
              updates / secs / 1e6, c.bytes / secs / 1e6);
  std::printf("unparsed lines %llu, sequence gaps %llu, reconnects %llu\n", (unsigned long long)c.bad_lines,
              (unsigned long long)c.seq_gaps, (unsigned long long)c.reconnects);
  std::printf("A/B lines: %llu failovers, %llu trades delivered twice and kept once, %llu late\n",
              (unsigned long long)c.failovers, (unsigned long long)c.duplicate_trades,
              (unsigned long long)c.late_trades);
  std::printf("files that ended early: %llu\n\n", (unsigned long long)c.truncated_files);
  std::printf("%-9s %11s %9s %14s %8s %10s %13s %13s\n", "product", "updates", "trades", "volume",
              "crossed", "id gaps", "best bid", "best ask");
  for (auto& [id, p] : check->products) {
    const LevelBook& b = p.book;
    std::printf("%-9s %11llu %9llu %14.4f %8llu %10llu %13.2f %13.2f\n", id.c_str(),
                (unsigned long long)p.updates, (unsigned long long)p.trades,
                static_cast<double>(p.volume) / kSizeScale, (unsigned long long)p.crossed,
                (unsigned long long)p.trade_id_gaps,
                b.has_bid() ? static_cast<double>(b.best_bid()) / kPriceScale : 0.0,
                b.has_ask() ? static_cast<double>(b.best_ask()) / kPriceScale : 0.0);
  }
  if (!updates) {
    std::fprintf(stderr, "no book updates in these files\n");
    return 1;
  }
  // 3, distinct from bad usage: everything above is still printed, but some file was not
  // whole (expected only for the hour the recorder is still writing)
  return c.truncated_files ? 3 : 0;
}
