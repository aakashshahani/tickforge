// Replay a full Nasdaq ITCH 5.0 day and rebuild every stock's order book.
//
//   ./itch_replay ~/data/itch/01302019.NASDAQ_ITCH50.gz [--book AAPL] [--until 10:00:00]
//
// The rebuilt books check themselves as they go. Every execute, cancel, delete and
// replace has to refer to an order we already know about, and a stock's book must never
// end up crossed (best bid at or above best ask). Either failing would mean our book had
// drifted from Nasdaq's, so both counters should read zero at the end of the day.
#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "tickforge/itch.hpp"
#include "tickforge/order_book.hpp"

using namespace tickforge;

namespace {

std::string clock_time(std::uint64_t ns) {
  std::uint64_t s = ns / 1'000'000'000ull;
  char buf[32];
  std::snprintf(buf, sizeof buf, "%02llu:%02llu:%02llu.%03llu", (unsigned long long)(s / 3600),
                (unsigned long long)(s / 60 % 60), (unsigned long long)(s % 60),
                (unsigned long long)(ns / 1'000'000 % 1000));
  return buf;
}

std::uint64_t parse_clock(const char* s) {
  unsigned h = 0, m = 0, sec = 0;
  std::sscanf(s, "%u:%u:%u", &h, &m, &sec);
  return (std::uint64_t(h) * 3600 + m * 60 + sec) * 1'000'000'000ull;
}

struct Rebuild : itch::NullHandler {
  std::vector<std::unique_ptr<OrderBook>> books = std::vector<std::unique_ptr<OrderBook>>(65536);
  std::vector<std::string> symbols = std::vector<std::string>(65536);
  std::vector<std::uint64_t> volume = std::vector<std::uint64_t>(65536);
  std::uint64_t unknown_refs = 0, crossed = 0, resting = 0, peak_resting = 0, last_ts = 0;
  std::uint64_t stop_at = UINT64_MAX;
  bool done = false;

  OrderBook& book(std::uint16_t locate) {
    auto& b = books[locate];
    if (!b) b = std::make_unique<OrderBook>(256);
    return *b;
  }

  // ---- optional export of a few stocks for the web replay ----
  struct Print { std::uint32_t t_ms, price, qty; std::uint8_t side; };  // 0 buy 1 sell 2 cross
  struct Export {
    std::string symbol;
    std::uint16_t locate = 0;
    std::vector<std::uint8_t> frames;
    std::uint32_t n_frames = 0;
    std::vector<Print> prints;
  };
  std::vector<Export> exports;
  std::vector<std::int16_t> export_of = std::vector<std::int16_t>(65536, -1);  // locate -> index
  std::uint64_t from = 0, to = 0, step = 0, next_frame = 0;
  int window = 200;  // price bins (cents) per frame, centred on the mid
  static constexpr std::size_t kLadder = 10;  // exact levels per side in each frame

  void tick(const itch::Header& h) {
    last_ts = h.ts;
    if (h.ts >= stop_at) done = true;
    // every exported stock is sampled at the same instants, whichever stock this message is for
    while (step && next_frame < to && h.ts >= next_frame) {
      for (Export& e : exports) if (e.locate) emit_frame(e, next_frame);
      next_frame += step;
    }
  }

  template <class T> static void put(std::vector<std::uint8_t>& out, T v) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
    out.insert(out.end(), p, p + sizeof v);
  }

  // One frame: time, best bid/ask, the lowest price bin, then a byte per cent of resting
  // size on a log scale (both sides in one row; the renderer splits them at the touch),
  // then the exact top levels for the ladder.
  void emit_frame(Export& e, std::uint64_t ts) {
    OrderBook& b = book(e.locate);
    auto& out = e.frames;
    std::uint32_t bb = b.has_bid() ? static_cast<std::uint32_t>(b.best_bid()) : 0;
    std::uint32_t ba = b.has_ask() ? static_cast<std::uint32_t>(b.best_ask()) : 0;
    std::int64_t mid = bb && ba ? (std::int64_t(bb) + ba) / 2 : (bb ? bb : ba);
    std::int32_t lo = static_cast<std::int32_t>(mid / 100) - window / 2;
    put<std::uint32_t>(out, static_cast<std::uint32_t>((ts - from) / 1'000'000));
    put<std::uint32_t>(out, bb);
    put<std::uint32_t>(out, ba);
    put<std::int32_t>(out, lo);
    std::vector<double> lots(window, 0.0);
    for (Side s : {Side::Buy, Side::Sell}) {
      for (std::size_t i = 0; i < b.depth(s); ++i) {
        const Level& l = b.level(s, i);
        std::int64_t bin = l.price / 100 - lo;
        if (bin < 0 || bin >= window) break;  // levels come best-first, the rest are further out
        lots[bin] += l.total / 100.0;
      }
    }
    for (double v : lots) {
      double q = std::log2(1.0 + v) * 24.0;
      out.push_back(static_cast<std::uint8_t>(q > 255 ? 255 : q));
    }
    for (Side s : {Side::Buy, Side::Sell}) {
      for (std::size_t i = 0; i < kLadder; ++i) {
        bool have = i < b.depth(s);
        put<std::uint32_t>(out, have ? static_cast<std::uint32_t>(b.level(s, i).price) : 0);
        put<std::uint32_t>(out, have ? static_cast<std::uint32_t>(b.level(s, i).total) : 0);
      }
    }
    ++e.n_frames;
  }

  void record_print(const itch::Header& h, Price px, Qty q, std::uint8_t side) {
    int k = export_of[h.locate];
    if (k < 0 || h.ts < from || h.ts >= to) return;
    exports[k].prints.push_back({static_cast<std::uint32_t>((h.ts - from) / 1'000'000),
                                 static_cast<std::uint32_t>(px), q, side});
  }

  std::vector<std::string> cross_log;
  std::vector<char> state = std::vector<char>(65536, 'T');
  std::uint64_t crossed_while_halted = 0;

  // An exchange keeps accepting orders during a halt without matching them, so a book
  // can legitimately cross until the reopening auction. Only a cross while the stock
  // is actually trading would mean our book is wrong.
  void on_trading_state(const itch::Header& h, char s) { state[h.locate] = s; }

  void check_cross(OrderBook& b, std::uint16_t locate) {
    if (b.has_bid() && b.has_ask() && b.best_bid() >= b.best_ask()) {
      if (state[locate] != 'T') return void(++crossed_while_halted);
      ++crossed;
      if (cross_log.size() < 12) {
        char line[160];
        std::snprintf(line, sizeof line, "  %s %s bid %.4f ask %.4f", clock_time(last_ts).c_str(),
                      symbols[locate].c_str(), b.best_bid() / double(kPriceScale),
                      b.best_ask() / double(kPriceScale));
        cross_log.push_back(line);
      }
    }
  }

  void on_stock(const itch::Header& h, const std::string& sym, std::uint32_t) {
    symbols[h.locate] = sym;
    for (std::size_t k = 0; k < exports.size(); ++k) {
      if (exports[k].symbol == sym) {
        exports[k].locate = h.locate;
        export_of[h.locate] = static_cast<std::int16_t>(k);
      }
    }
  }

  void on_add(const itch::Header& h, OrderId ref, Side side, Qty qty, Price px) {
    tick(h);
    OrderBook& b = book(h.locate);
    if (b.add(ref, side, px, qty) == Reason::None) {
      peak_resting = std::max(peak_resting, ++resting);
    }
    check_cross(b, h.locate);
  }

  void take(const itch::Header& h, OrderId ref, Qty qty, bool traded, Price px = 0) {
    tick(h);
    OrderBook& b = book(h.locate);
    const Order* o = b.find(ref);
    if (!o) return void(++unknown_refs);
    if (traded) {
      volume[h.locate] += qty;
      // ITCH names the resting order that was hit; the aggressor was the other side
      record_print(h, px ? px : o->price, qty, o->side == Side::Buy ? 1 : 0);
    }
    if (qty >= o->qty) --resting;
    b.reduce(ref, qty);
  }

  void on_executed(const itch::Header& h, OrderId ref, Qty q, std::uint64_t) { take(h, ref, q, true); }
  void on_executed_at(const itch::Header& h, OrderId ref, Qty q, std::uint64_t, Price px) {
    take(h, ref, q, true, px);
  }
  void on_cancel(const itch::Header& h, OrderId ref, Qty q) { take(h, ref, q, false); }

  void on_delete(const itch::Header& h, OrderId ref) {
    tick(h);
    if (book(h.locate).remove(ref) != Reason::None) ++unknown_refs; else --resting;
  }

  // a replace is a delete plus a new order on the same side; it loses queue priority
  void on_replace(const itch::Header& h, OrderId old_ref, OrderId new_ref, Qty q, Price px) {
    tick(h);
    OrderBook& b = book(h.locate);
    const Order* o = b.find(old_ref);
    if (!o) return void(++unknown_refs);
    Side side = o->side;
    b.remove(old_ref);
    b.add(new_ref, side, px, q);
    check_cross(b, h.locate);
  }

  void on_hidden_trade(const itch::Header& h, Side resting, Qty q, Price px, std::uint64_t) {
    tick(h);
    volume[h.locate] += q;  // executions against non-displayed orders
    record_print(h, px, q, resting == Side::Buy ? 1 : 0);
  }

  // the opening and closing auctions each print as one big cross
  void on_cross(const itch::Header& h, std::uint64_t shares, Price px, char) {
    tick(h);
    if (shares) record_print(h, px, static_cast<Qty>(shares), 2);
  }
};

struct Rebuild;
bool write_export(const Rebuild& r, const Rebuild::Export& e, const std::string& path);

void print_book(const OrderBook& b, const std::string& sym, int levels) {
  std::printf("\n%s book, top %d levels\n", sym.c_str(), levels);
  std::printf("%12s %10s | %-10s %-12s\n", "bid size", "bid", "ask", "ask size");
  for (int i = 0; i < levels; ++i) {
    bool hb = i < static_cast<int>(b.depth(Side::Buy));
    bool ha = i < static_cast<int>(b.depth(Side::Sell));
    if (!hb && !ha) break;
    char bid[32] = "", bsz[32] = "", ask[32] = "", asz[32] = "";
    if (hb) {
      const Level& l = b.level(Side::Buy, i);
      std::snprintf(bid, sizeof bid, "%.4f", l.price / double(kPriceScale));
      std::snprintf(bsz, sizeof bsz, "%llu", (unsigned long long)l.total);
    }
    if (ha) {
      const Level& l = b.level(Side::Sell, i);
      std::snprintf(ask, sizeof ask, "%.4f", l.price / double(kPriceScale));
      std::snprintf(asz, sizeof asz, "%llu", (unsigned long long)l.total);
    }
    std::printf("%12s %10s | %-10s %-12s\n", bsz, bid, ask, asz);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s FILE.gz [--book SYMBOL] [--until HH:MM:SS]\n", argv[0]);
    return 1;
  }
  std::string show = "AAPL", out_path;
  auto rebuild = std::make_unique<Rebuild>();
  Rebuild& rb = *rebuild;
  rb.from = parse_clock("09:30:00");
  rb.to = parse_clock("16:00:00");
  for (int i = 2; i + 1 < argc; i += 2) {
    const char* k = argv[i];
    const char* v = argv[i + 1];
    if (!std::strcmp(k, "--book")) show = v;
    if (!std::strcmp(k, "--until")) rb.stop_at = parse_clock(v);
    if (!std::strcmp(k, "--export")) {
      // comma separated: --export AAPL,AMD,TSLA
      std::string list = v;
      for (std::size_t a = 0; a <= list.size();) {
        std::size_t b = list.find(',', a);
        if (b == std::string::npos) b = list.size();
        if (b > a) rb.exports.emplace_back().symbol = list.substr(a, b - a);
        a = b + 1;
      }
    }
    if (!std::strcmp(k, "--out")) out_path = v;
    if (!std::strcmp(k, "--from")) rb.from = parse_clock(v);
    if (!std::strcmp(k, "--to")) rb.to = parse_clock(v);
    if (!std::strcmp(k, "--step-ms")) rb.step = std::strtoull(v, nullptr, 10) * 1'000'000ull;
    if (!std::strcmp(k, "--window")) rb.window = std::atoi(v);
  }
  if (!rb.exports.empty()) {
    if (!rb.step) rb.step = 500'000'000ull;
    rb.next_frame = rb.from;
    if (out_path.empty()) out_path = ".";  // a directory: one SYMBOL.tfr per stock
  }

  gzFile f = gzopen(argv[1], "rb");
  if (!f) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  gzbuffer(f, 1 << 20);
  std::vector<std::uint8_t> buf(1 << 24);
  std::size_t have = 0;
  itch::Stats stats;
  auto t0 = std::chrono::steady_clock::now();
  std::uint64_t bytes = 0;
  bool truncated = false;

  while (!rebuild->done) {
    int got = gzread(f, buf.data() + have, static_cast<unsigned>(buf.size() - have));
    if (got <= 0) {
      int err;
      gzerror(f, &err);
      truncated = got < 0 || err != Z_OK;  // e.g. a file that is still downloading
      break;
    }
    bytes += got;
    have += got;
    std::size_t used = itch::parse(buf.data(), have, *rebuild, stats);
    std::memmove(buf.data(), buf.data() + used, have - used);
    have -= used;
  }
  gzclose(f);
  double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  const auto& r = *rebuild;
  if (!stats.messages) {
    std::fprintf(stderr, "no ITCH messages in %s\n", argv[1]);
    return 1;
  }
  std::printf("replayed %llu messages (%.2f GB) up to %s in %.1f s: %.1f million msg/s%s\n",
              (unsigned long long)stats.messages, bytes / 1e9, clock_time(r.last_ts).c_str(), secs,
              stats.messages / secs / 1e6, truncated ? "  [file ended early]" : "");
  const char* types = "AFEXDUCPQRS";
  std::printf("by type:");
  for (const char* t = types; *t; ++t) {
    std::printf(" %c=%llu", *t, (unsigned long long)stats.by_type[static_cast<std::uint8_t>(*t)]);
  }
  std::printf("\nchecks:  unknown order refs %llu, crossed books while trading %llu, "
              "bad lengths %llu (crossed during halts, which is allowed: %llu)\n",
              (unsigned long long)r.unknown_refs, (unsigned long long)r.crossed,
              (unsigned long long)stats.size_mismatches,
              (unsigned long long)r.crossed_while_halted);
  for (const auto& line : r.cross_log) std::printf("%s\n", line.c_str());
  std::printf("resting orders: %llu now, %llu at peak\n", (unsigned long long)r.resting,
              (unsigned long long)r.peak_resting);

  // busiest stocks by executed volume
  std::vector<int> idx;
  for (int i = 0; i < 65536; ++i) if (r.volume[i]) idx.push_back(i);
  std::sort(idx.begin(), idx.end(), [&](int a, int b) { return r.volume[a] > r.volume[b]; });
  std::printf("most traded on Nasdaq:");
  for (std::size_t i = 0; i < std::min<std::size_t>(8, idx.size()); ++i) {
    std::printf(" %s %.1fM", r.symbols[idx[i]].c_str(), r.volume[idx[i]] / 1e6);
  }
  std::printf("\n");

  for (int i = 0; i < 65536; ++i) {
    if (r.symbols[i] == show && r.books[i]) print_book(*r.books[i], show, 8);
  }
  for (const auto& e : r.exports) {
    if (!e.locate) {
      std::fprintf(stderr, "no stock called %s in this file\n", e.symbol.c_str());
      continue;
    }
    if (!write_export(r, e, out_path + "/" + e.symbol + ".tfr")) return 1;
  }
  return 0;
}

namespace {

// Header, frames, then prints, all little-endian (the browser reads it with a DataView).
bool write_export(const Rebuild& r, const Rebuild::Export& e, const std::string& path) {
  FILE* out = std::fopen(path.c_str(), "wb");
  if (!out) {
    std::fprintf(stderr, "cannot write %s\n", path.c_str());
    return false;
  }
  char sym[8] = {};
  std::memcpy(sym, e.symbol.data(), std::min<std::size_t>(8, e.symbol.size()));
  const std::uint32_t head[6] = {0x31524654u /* "TFR1" */, 2, static_cast<std::uint32_t>(r.window),
                                 static_cast<std::uint32_t>(r.step / 1'000'000), e.n_frames,
                                 static_cast<std::uint32_t>(e.prints.size())};
  const std::uint64_t from_ns = r.from;
  std::fwrite(head, sizeof head, 1, out);
  std::fwrite(sym, 8, 1, out);
  std::fwrite(&from_ns, 8, 1, out);
  std::fwrite(e.frames.data(), 1, e.frames.size(), out);
  for (const auto& p : e.prints) {
    std::fwrite(&p.t_ms, 4, 1, out);
    std::fwrite(&p.price, 4, 1, out);
    std::fwrite(&p.qty, 4, 1, out);
    std::fwrite(&p.side, 1, 1, out);
  }
  std::fclose(out);
  std::printf("exported %s: %u frames every %llu ms, %zu prints -> %s\n", e.symbol.c_str(),
              e.n_frames, (unsigned long long)(r.step / 1'000'000), e.prints.size(), path.c_str());
  return true;
}

}  // namespace
