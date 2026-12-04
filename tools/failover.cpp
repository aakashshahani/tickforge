// Kills the exchange halfway through a busy session and checks that nothing was lost.
//
// Three processes:
//   primary   takes orders, writes each to the journal (group commit), then matches it
//   backup    tails the journal and applies every record to its own engine
//   parent    SIGKILLs the primary mid-stream and tells the backup to take over
//
// The backup reads whatever the primary got onto the log, cuts off a torn last record if
// there is one, and carries on as the primary until the session's orders are done. Then
// an auditor replays the final journal from scratch with a fresh engine. Its state hash
// has to equal the backup's, and the primary's checkpoint hashes (written every 10,000
// commands until it died) have to equal the backup's at the same points.
//
// It also measures what the journal costs: throughput with and without syncing to disk.
//
//   failover [--orders 2000000] [--kill-ms 1500] [--batch 256] [--dir /tmp/tickforge_failover]
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>

#include "tickforge/replica.hpp"

using namespace tickforge;
using journal::Reader;
using journal::Record;
using journal::Type;
using journal::Writer;

namespace {

std::int64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);  // async-signal-safe, and shared by all processes
  return ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
}

// The order flow clients send: deterministic for a seed, so the backup can tell which
// orders came after the last one that reached the journal. In a real exchange those are
// the orders that were never acknowledged, and clients resend them.
class Flow {
 public:
  explicit Flow(std::uint64_t seed) : rng_(seed) {}
  Record next() {
    Record r{};
    const unsigned k = rng_() % 100;
    mid_ += (static_cast<Price>(rng_() % 3) - 1) * 100;
    if (k < 70 || next_id_ < 50) {
      r.type = Type::New;
      r.order_id = next_id_++;
      r.side = rng_() & 1 ? Side::Buy : Side::Sell;
      const Price off = static_cast<Price>(rng_() % 10) * 100 - 200;  // some cross, most rest
      r.price = r.side == Side::Buy ? mid_ - off : mid_ + off;
      r.qty = static_cast<Qty>(100 * (1 + rng_() % 5));
      r.tif = TimeInForce::Day;
      r.market = k < 6;
    } else if (k < 92) {
      r.type = Type::Cancel;
      r.order_id = next_id_ - 1 - rng_() % std::min<std::uint64_t>(next_id_ - 1, 2000);
    } else {
      r.type = Type::Modify;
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

struct Options {
  std::uint64_t orders = 2'000'000, seed = 7;
  int kill_ms = 1500;
  std::size_t batch = 256;
  std::string dir = "/tmp/tickforge_failover";
};

void checkpoint(FILE* f, std::uint64_t seq, std::uint64_t hash) {
  std::fprintf(f, "%llu %016llx\n", (unsigned long long)seq, (unsigned long long)hash);
  std::fflush(f);  // to the kernel: it survives the process being killed
}

// ---- primary ----
[[noreturn]] void primary(const Options& o, const std::string& log) {
  Writer w(log.c_str(), Writer::Sync::Batch, o.batch);
  FILE* ck = std::fopen((o.dir + "/primary.ckpt").c_str(), "w");
  auto rep = std::make_unique<Replica>();
  Flow flow(o.seed);
  for (std::uint64_t i = 0; i < o.orders; ++i) {
    Record r = flow.next();
    r.ts_ns = static_cast<std::uint64_t>(now_ns());
    r.seq = w.append(r);  // journaled first ...
    rep->apply(r);        // ... then matched
    if (r.seq % 10'000 == 0) checkpoint(ck, r.seq, rep->hash());
  }
  w.flush();
  std::_Exit(0);  // only reached if the kill came too late
}

// ---- backup ----
volatile sig_atomic_t takeover = 0;
volatile std::int64_t takeover_at = 0;
void on_takeover(int) {
  takeover_at = now_ns();
  takeover = 1;
}

[[noreturn]] void backup(const Options& o, const std::string& log) {
  signal(SIGUSR1, on_takeover);
  FILE* ck = std::fopen((o.dir + "/backup.ckpt").c_str(), "w");
  auto rep = std::make_unique<Replica>();
  std::uint64_t lag_samples = 0, lag_sum = 0;

  // follow the primary's journal
  std::unique_ptr<Reader> rd;
  while (!rd || !rd->ok()) {
    rd = std::make_unique<Reader>(log.c_str());
    if (!rd->ok()) std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  std::uint64_t caught_up_after_signal = 0;
  // keep pace with the clients' stream as well, so taking over needs no catching up
  Flow flow(o.seed);
  for (;;) {
    Record r;
    const auto st = rd->next(r);
    if (st == Reader::Status::Ok) {
      // how far behind the newest record it is: its age when we apply it
      lag_sum += static_cast<std::uint64_t>(now_ns() - static_cast<std::int64_t>(r.ts_ns));
      ++lag_samples;
      rep->apply(r);
      flow.next();
      if (takeover) ++caught_up_after_signal;
      if (r.seq % 10'000 == 0) checkpoint(ck, r.seq, rep->hash());
      continue;
    }
    // End, a half-written record, or one still being written: the primary may just not
    // have finished it. Once we've been told it's dead, the file is final.
    if (takeover) break;
    std::this_thread::yield();
  }
  const std::uint64_t last_from_primary = rep->applied();

  // take over: open the journal for writing where the reader stopped (cutting a torn
  // tail if there is one) and carry on
  Writer w(log.c_str(), Writer::Sync::Batch, o.batch, *rd);
  if (w.next_seq() != last_from_primary + 1) {
    std::fprintf(stderr, "backup: journal says next is %llu, applied %llu\n",
                 (unsigned long long)w.next_seq(), (unsigned long long)last_from_primary);
    std::_Exit(3);
  }
  const std::int64_t ready = now_ns();
  std::int64_t first_durable = 0;
  for (std::uint64_t i = last_from_primary; i < o.orders; ++i) {
    Record r = flow.next();
    r.ts_ns = static_cast<std::uint64_t>(now_ns());
    r.seq = w.append(r);
    rep->apply(r);
    if (!first_durable && w.durable() > last_from_primary) first_durable = now_ns();
    if (r.seq % 10'000 == 0) checkpoint(ck, r.seq, rep->hash());
  }
  w.flush();
  if (!first_durable) first_durable = now_ns();

  FILE* res = std::fopen((o.dir + "/backup.result").c_str(), "w");
  std::fprintf(res, "%llu %016llx %llu %llu %lld %lld %lld %llu %llu\n", (unsigned long long)rep->applied(),
               (unsigned long long)rep->hash(), (unsigned long long)last_from_primary,
               (unsigned long long)w.truncated, (long long)takeover_at, (long long)ready,
               (long long)first_durable, (unsigned long long)caught_up_after_signal,
               (unsigned long long)(lag_samples ? lag_sum / lag_samples : 0));
  std::fclose(res);
  std::_Exit(0);
}

std::map<std::uint64_t, std::string> read_ckpts(const std::string& path) {
  std::map<std::uint64_t, std::string> m;
  FILE* f = std::fopen(path.c_str(), "r");
  if (!f) return m;
  unsigned long long seq;
  char hash[32];
  while (std::fscanf(f, "%llu %31s", &seq, hash) == 2) m[seq] = hash;
  std::fclose(f);
  return m;
}

// ---- what the journal costs ----
void throughput(const Options& o) {
  const std::string path = o.dir + "/bench.log";
  const std::uint64_t n = 1'000'000;
  std::printf("journal throughput, %llu orders (write + match):\n", (unsigned long long)n);
  auto run = [&](const char* name, Writer::Sync sync, std::size_t batch) {
    std::remove(path.c_str());
    Writer w(path.c_str(), sync, batch);
    auto rep = std::make_unique<Replica>();
    Flow flow(o.seed);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint64_t i = 0; i < n; ++i) {
      Record r = flow.next();
      r.seq = w.append(r);
      rep->apply(r);
    }
    w.flush();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  %-34s %6.2f M orders/s  (%llu syncs, %.1f us per sync incl. its batch)\n", name, n / s / 1e6,
                (unsigned long long)w.syncs, w.syncs ? s * 1e6 / static_cast<double>(w.syncs) : 0.0);
  };
  {
    auto rep = std::make_unique<Replica>();
    Flow flow(o.seed);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint64_t i = 0; i < n; ++i) {
      Record r = flow.next();
      r.seq = i + 1;
      rep->apply(r);
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  %-34s %6.2f M orders/s\n", "no journal (matching only)", n / s / 1e6);
  }
  run("journal, not synced", Writer::Sync::None, 256);
  run("journal, fdatasync every 64", Writer::Sync::Batch, 64);
  run("journal, fdatasync every 256", Writer::Sync::Batch, 256);
  run("journal, fdatasync every 1024", Writer::Sync::Batch, 1024);

  // and reading it back: how fast a replica (or a recovery) can replay
  auto rep = std::make_unique<Replica>();
  Reader rd(path.c_str());
  Record r;
  const auto t0 = std::chrono::steady_clock::now();
  std::uint64_t k = 0;
  while (rd.next(r) == Reader::Status::Ok) rep->apply(r), ++k;
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("  %-34s %6.2f M orders/s\n\n", "replay from the journal", k / s / 1e6);
  std::remove(path.c_str());
}

}  // namespace

int main(int argc, char** argv) {
  Options o;
  bool bench = true;
  for (int i = 1; i < argc; ++i) {
    const char* k = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : "";
    if (!std::strcmp(k, "--orders")) o.orders = std::strtoull(v, nullptr, 10), ++i;
    else if (!std::strcmp(k, "--kill-ms")) o.kill_ms = std::atoi(v), ++i;
    else if (!std::strcmp(k, "--batch")) o.batch = std::strtoull(v, nullptr, 10), ++i;
    else if (!std::strcmp(k, "--seed")) o.seed = std::strtoull(v, nullptr, 10), ++i;
    else if (!std::strcmp(k, "--dir")) o.dir = v, ++i;
    else if (!std::strcmp(k, "--no-bench")) bench = false;
  }
  if (std::system(("mkdir -p " + o.dir).c_str()) != 0) return 1;
  const std::string log = o.dir + "/journal.log";
  for (const char* f : {"/journal.log", "/primary.ckpt", "/backup.ckpt", "/backup.result"}) {
    std::remove((o.dir + f).c_str());
  }
  if (bench) throughput(o);

  std::printf("failover drill: %llu orders, primary killed after %d ms\n", (unsigned long long)o.orders, o.kill_ms);
  const pid_t b = fork();
  if (b == 0) backup(o, log);
  const pid_t p = fork();
  if (p == 0) primary(o, log);

  std::this_thread::sleep_for(std::chrono::milliseconds(o.kill_ms));
  kill(p, SIGKILL);
  const std::int64_t killed_at = now_ns();
  int status = 0;
  waitpid(p, &status, 0);
  const bool died = WIFSIGNALED(status);
  kill(b, SIGUSR1);
  waitpid(b, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    std::printf("backup failed\n");
    return 1;
  }

  unsigned long long final_seq, from_primary, truncated, caught_up, lag;
  long long sig_at, ready, first_durable;
  char bhash[32];
  FILE* res = std::fopen((o.dir + "/backup.result").c_str(), "r");
  if (!res || std::fscanf(res, "%llu %31s %llu %llu %lld %lld %lld %llu %llu", &final_seq, bhash, &from_primary,
                          &truncated, &sig_at, &ready, &first_durable, &caught_up, &lag) != 9) {
    std::printf("no result from the backup\n");
    return 1;
  }
  std::fclose(res);

  // the auditor: a fresh engine replays the whole final journal
  auto audit = std::make_unique<Replica>();
  Reader rd(log.c_str());
  Record r;
  std::uint64_t n = 0;
  while (rd.next(r) == Reader::Status::Ok) audit->apply(r), ++n;
  char ahash[32];
  std::snprintf(ahash, sizeof ahash, "%016llx", (unsigned long long)audit->hash());

  const auto pc = read_ckpts(o.dir + "/primary.ckpt");
  const auto bc = read_ckpts(o.dir + "/backup.ckpt");
  int common = 0, agree = 0;
  for (const auto& [seq, h] : pc) {
    auto it = bc.find(seq);
    if (it == bc.end()) continue;
    ++common;
    agree += it->second == h;
  }

  std::printf("  primary %s with %llu orders on the journal\n", died ? "killed (SIGKILL)" : "finished before the kill",
              from_primary);
  std::printf("  backup was on average %.1f us behind the primary while following\n", lag / 1e3);
  std::printf("  after the kill it applied %llu more records already on the journal, cut %llu torn bytes\n",
              caught_up, truncated);
  std::printf("  takeover: %.2f ms from the kill to accepting orders, %.2f ms to the first durable one\n",
              (ready - killed_at) / 1e6, (first_durable - killed_at) / 1e6);
  std::printf("  journal now holds %llu orders (expected %llu), sequence unbroken\n", (unsigned long long)n,
              (unsigned long long)o.orders);
  std::printf("  checkpoints: primary and backup agree at %d of %d shared points\n", agree, common);
  std::printf("  state hash: backup %s, auditor replay %s -> %s\n", bhash, ahash,
              std::strcmp(bhash, ahash) == 0 && n == o.orders && agree == common ? "IDENTICAL" : "MISMATCH");
  return std::strcmp(bhash, ahash) == 0 && n == o.orders && agree == common ? 0 : 1;
}
