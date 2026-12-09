// Replication over the network, and what each mode costs.
//
// A primary takes orders, journals and matches them, and ships every journal record over
// TCP to a backup process. The backup keeps its own journal in its own directory (its own
// disk, in a real deployment), applies each record to its own engine, and tells the
// primary how far its journal is safely on disk. Two ways to acknowledge an order:
//
//   async  once it is on the primary's disk. Fast, but an order acknowledged just before
//          a crash may not have reached the backup yet.
//   sync   once it is on both disks. Nothing acknowledged can be lost, and every batch
//          waits a network round trip and the backup's disk sync.
//
// The drill SIGKILLs the primary mid-session. Nobody tells the backup: it notices because
// the connection drops, takes over from its own journal and finishes the session. Then:
// how many orders had the primary acknowledged that the backup never got, did the two
// agree at every checkpoint, and does an auditor replaying the backup's journal from
// scratch end in the backup's exact state?
//
// Localhost is faster than any disk, which flatters async replication. --link-us adds a
// one-way delay to everything sent either way, to stand in for a link to another building
// or another city.
//
// The kill comes when the primary has accepted a given share of the session's orders
// (--kill-at, default 0.4), not after a fixed time, so it lands at the same point on a
// fast disk and a slow one.
//
//   replicate [--orders 1000000] [--kill-at 0.4] [--batch 256] [--link-us 0] [--dir /tmp/tickforge_repl]
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "cli.hpp"
#include "order_flow.hpp"
#include "tickforge/replica.hpp"

using namespace tickforge;
using journal::Reader;
using journal::Record;
using journal::Writer;

namespace {

std::int64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
}

struct Options {
  std::uint64_t orders = 1'000'000, seed = 7;
  double kill_at = 0.4;  // share of the session's orders accepted before the kill
  int trials = 1;  // with more than one, kills are spread from 20% to 80% of the session
  std::size_t batch = 256;
  int link_us = 0;  // simulated one-way network delay
  std::string dir = "/tmp/tickforge_repl";
};

enum class Mode { Async, Sync };
const char* name(Mode m) { return m == Mode::Async ? "async" : "sync"; }

// ---- sockets ----
int listen_local(std::uint16_t& port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = 0;  // any free port
  if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(fd, 1) != 0) return -1;
  socklen_t len = sizeof a;
  getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
  port = ntohs(a.sin_port);
  return fd;
}

int connect_local(std::uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(port);
  for (int tries = 0; tries < 200; ++tries) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) return fd;
    close(fd);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return -1;
}

void no_delay(int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);  // records go out as written
}

bool write_all(int fd, const void* p, std::size_t n) {
  const char* c = static_cast<const char*>(p);
  while (n) {
    const ssize_t k = send(fd, c, n, MSG_NOSIGNAL);
    if (k <= 0) return false;
    c += k;
    n -= static_cast<std::size_t>(k);
  }
  return true;
}

// A sending queue that holds each message for the link delay before writing it out, like
// a long cable: everything arrives late, nothing arrives slower.
class DelayedLink {
 public:
  DelayedLink(int fd, int delay_us) : fd_(fd), delay_ns_(static_cast<std::int64_t>(delay_us) * 1000) {
    thread_ = std::thread([this] { run(); });
  }
  ~DelayedLink() { close_and_join(); }
  void send(const void* p, std::size_t n) {
    std::lock_guard<std::mutex> lock(m_);
    const char* c = static_cast<const char*>(p);
    q_.push_back({now_ns() + delay_ns_, std::string(c, n)});
    cv_.notify_one();
  }
  void close_and_join() {
    {
      std::lock_guard<std::mutex> lock(m_);
      closing_ = true;
      cv_.notify_one();
    }
    if (thread_.joinable()) thread_.join();
  }
  bool broken() const { return broken_.load(); }

 private:
  struct Item {
    std::int64_t due;
    std::string bytes;
  };
  void run() {
    std::unique_lock<std::mutex> lock(m_);
    for (;;) {
      cv_.wait(lock, [this] { return closing_ || !q_.empty(); });
      if (q_.empty()) return;  // closing, and everything sent
      Item it = std::move(q_.front());
      q_.pop_front();
      lock.unlock();
      // sleep through most of the wait and spin only the last stretch, so a long delay
      // doesn't eat a core the sender needs
      for (std::int64_t left; (left = it.due - now_ns()) > 0;) {
        if (left > 300'000) std::this_thread::sleep_for(std::chrono::nanoseconds(left - 200'000));
        else std::this_thread::yield();
      }
      if (!write_all(fd_, it.bytes.data(), it.bytes.size())) broken_.store(true);
      lock.lock();
    }
  }
  int fd_;
  std::int64_t delay_ns_;
  std::mutex m_;
  std::condition_variable cv_;
  std::deque<Item> q_;
  bool closing_ = false;
  std::atomic<bool> broken_{false};
  std::thread thread_;
};

void checkpoint(FILE* f, std::uint64_t seq, std::uint64_t hash) {
  std::fprintf(f, "%llu %016llx\n", (unsigned long long)seq, (unsigned long long)hash);
  std::fflush(f);
}

// ---- primary ----
[[noreturn]] void primary(const Options& o, Mode mode, std::uint16_t port) {
  const std::string log = o.dir + "/primary/journal.log";
  Writer w(log.c_str(), Writer::Sync::Batch, o.batch);
  if (!w.ok()) {
    std::fprintf(stderr, "cannot open the journal for writing (damaged record at byte %llu)\n",
                 (unsigned long long)w.corrupt_at);
    std::_Exit(3);
  }
  FILE* ck = std::fopen((o.dir + "/primary.ckpt").c_str(), "w");
  // the highest sequence acknowledged to clients, where the parent can read it after the kill
  FILE* acked_file = std::fopen((o.dir + "/primary.acked").c_str(), "w");
  const int sock = connect_local(port);
  if (sock < 0) std::_Exit(4);
  no_delay(sock);

  std::atomic<std::uint64_t> backup_durable{0};
  std::atomic<bool> done{false}, backup_gone{false};

  // the backup's acknowledgements: how far its journal is on its disk
  std::thread acks([&] {
    std::uint64_t v;
    while (recv(sock, &v, sizeof v, MSG_WAITALL) == static_cast<ssize_t>(sizeof v)) backup_durable.store(v);
    backup_gone.store(true);
  });
  DelayedLink link(sock, o.link_us);
  // ship the journal as it's written: follow the file, send records in batches
  std::thread ship([&] {
    Reader rd(log.c_str());
    std::vector<Record> out;
    out.reserve(512);
    for (;;) {
      Record r;
      const auto st = rd.next(r);
      if (st == Reader::Status::Ok) out.push_back(r);
      if (!out.empty() && (out.size() >= 512 || st != Reader::Status::Ok)) {
        if (link.broken()) return;
        link.send(out.data(), out.size() * sizeof(Record));
        out.clear();
      }
      if (st != Reader::Status::Ok) {
        if (done.load() && rd.next_seq() > w.durable()) break;
        std::this_thread::yield();
      }
    }
    link.close_and_join();
    shutdown(sock, SHUT_WR);
  });

  auto rep = std::make_unique<Replica>();
  OrderFlow flow(o.seed);
  std::uint64_t acked = 0, unprotected = 0;
  auto acknowledge = [&] {
    if (w.durable() == acked) return;
    if (mode == Mode::Sync) {
      // Without a backup there is nothing to wait for. Carrying on unprotected is a choice
      // (the other is to stop trading); here it's made explicit and counted.
      while (backup_durable.load() < w.durable() && !backup_gone.load()) std::this_thread::yield();
      if (backup_gone.load()) ++unprotected;
    }
    acked = w.durable();
    std::fseek(acked_file, 0, SEEK_SET);
    std::fprintf(acked_file, "%llu\n", (unsigned long long)acked);
    std::fflush(acked_file);  // into the kernel: survives the process being killed
  };
  const std::int64_t t0 = now_ns();
  for (std::uint64_t i = 0; i < o.orders; ++i) {
    Record r = flow.next();
    r.ts_ns = static_cast<std::uint64_t>(now_ns());
    r.seq = w.append(r);  // journaled, and with a full batch, synced
    rep->apply(r);
    acknowledge();
    if (r.seq % 10'000 == 0) checkpoint(ck, r.seq, rep->hash());
  }
  w.flush();
  acknowledge();
  const double secs = static_cast<double>(now_ns() - t0) / 1e9;
  done.store(true);
  ship.join();
  FILE* res = std::fopen((o.dir + "/primary.result").c_str(), "w");
  std::fprintf(res, "%.6f\n", secs);
  std::fclose(res);
  acks.join();
  std::_Exit(0);
}

// ---- backup ----
[[noreturn]] void backup(const Options& o, int listener) {
  const int sock = accept(listener, nullptr, nullptr);
  close(listener);
  no_delay(sock);
  // its own journal, flushed after each chunk that arrives (a natural group commit); the
  // batch size is only a ceiling, larger than any one chunk
  Writer w((o.dir + "/backup/journal.log").c_str(), Writer::Sync::Batch, std::size_t(1) << 16);
  if (!w.ok()) {
    std::fprintf(stderr, "cannot open the journal for writing (damaged record at byte %llu)\n",
                 (unsigned long long)w.corrupt_at);
    std::_Exit(3);
  }
  FILE* ck = std::fopen((o.dir + "/backup.ckpt").c_str(), "w");
  auto rep = std::make_unique<Replica>();
  OrderFlow flow(o.seed);  // kept in step, so taking over needs no catching up
  DelayedLink acks(sock, o.link_us);
  std::vector<char> buf(1 << 20);
  std::size_t have = 0;
  std::uint64_t lag_sum = 0, lag_n = 0, bad = 0;
  for (;;) {
    const ssize_t n = recv(sock, buf.data() + have, buf.size() - have, 0);
    if (n <= 0) break;  // the primary is gone
    have += static_cast<std::size_t>(n);
    std::size_t at = 0;
    for (; at + sizeof(Record) <= have; at += sizeof(Record)) {
      Record r;
      std::memcpy(&r, buf.data() + at, sizeof r);
      if (!journal::intact(r) || r.seq != w.next_seq()) {
        ++bad;
        continue;
      }
      w.append(r);
      rep->apply(r);
      flow.next();
      lag_sum += static_cast<std::uint64_t>(now_ns() - static_cast<std::int64_t>(r.ts_ns));
      ++lag_n;
      if (r.seq % 10'000 == 0) checkpoint(ck, r.seq, rep->hash());
    }
    std::memmove(buf.data(), buf.data() + at, have - at);
    have -= at;
    w.flush();
    const std::uint64_t d = w.durable();
    acks.send(&d, sizeof d);  // may fail once the primary is gone: that's fine
  }
  const std::int64_t detected = now_ns();
  const std::uint64_t from_primary = rep->applied();
  const std::size_t partial = have;  // a record cut off mid-stream: never acknowledged

  // take over: finish the session on our own journal
  const std::int64_t ready = now_ns();
  std::int64_t first_durable = 0;
  std::uint64_t k = 0;
  for (std::uint64_t i = from_primary; i < o.orders; ++i, ++k) {
    Record r = flow.next();
    r.ts_ns = static_cast<std::uint64_t>(now_ns());
    r.seq = w.append(r);
    rep->apply(r);
    if (k % o.batch == o.batch - 1) w.flush();
    if (!first_durable && w.durable() > from_primary) first_durable = now_ns();
    if (r.seq % 10'000 == 0) checkpoint(ck, r.seq, rep->hash());
  }
  w.flush();
  if (!first_durable) first_durable = now_ns();
  FILE* res = std::fopen((o.dir + "/backup.result").c_str(), "w");
  std::fprintf(res, "%llu %016llx %llu %zu %lld %lld %lld %llu %llu\n", (unsigned long long)rep->applied(),
               (unsigned long long)rep->hash(), (unsigned long long)from_primary, partial, (long long)detected,
               (long long)ready, (long long)first_durable, (unsigned long long)(lag_n ? lag_sum / lag_n : 0),
               (unsigned long long)bad);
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

struct Run {
  bool ok = false;
  bool killed = false;
  double primary_secs = 0;
  unsigned long long acked = 0, final_seq = 0, from_primary = 0, lag_ns = 0, bad = 0;
  std::size_t partial = 0;
  long long detected = 0, ready = 0, first_durable = 0, killed_at = 0;
  std::string backup_hash, audit_hash;
  std::uint64_t audited = 0;
  int ck_common = 0, ck_agree = 0;
};

Run run(const Options& o, Mode mode, bool kill_it) {
  // start clean, touching only what the drill itself writes (no shell, so any --dir is safe)
  namespace fs = std::filesystem;
  std::error_code ec;
  for (const char* sub : {"primary", "backup"}) fs::remove_all(fs::path(o.dir) / sub, ec);
  for (const char* f : {"primary.ckpt", "primary.acked", "primary.result", "backup.ckpt", "backup.result"}) {
    fs::remove(fs::path(o.dir) / f, ec);
  }
  fs::create_directories(fs::path(o.dir) / "primary", ec);
  if (!ec) fs::create_directories(fs::path(o.dir) / "backup", ec);
  if (ec) {
    std::fprintf(stderr, "cannot set up %s: %s\n", o.dir.c_str(), ec.message().c_str());
    return {};
  }
  std::uint16_t port = 0;
  const int listener = listen_local(port);
  const pid_t b = fork();
  if (b == 0) backup(o, listener);
  close(listener);
  const pid_t p = fork();
  if (p == 0) primary(o, mode, port);

  Run out;
  int status = 0;
  bool reaped = false;  // the primary already exited (and its pid may be reused): don't signal it
  if (kill_it) {
    // watch the primary's accepted count and kill it once it passes the mark
    const auto target = static_cast<unsigned long long>(o.kill_at * static_cast<double>(o.orders));
    for (;;) {
      unsigned long long acked = 0;
      if (FILE* f = std::fopen((o.dir + "/primary.acked").c_str(), "r")) {
        if (std::fscanf(f, "%llu", &acked) != 1) acked = 0;
        std::fclose(f);
      }
      if (acked >= target) break;
      if (waitpid(p, &status, WNOHANG) == p) {
        reaped = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    if (!reaped) {
      kill(p, SIGKILL);
      out.killed_at = now_ns();
    }
  }
  if (!reaped) waitpid(p, &status, 0);
  out.killed = WIFSIGNALED(status);
  waitpid(b, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return out;

  if (FILE* f = std::fopen((o.dir + "/primary.acked").c_str(), "r")) {
    if (std::fscanf(f, "%llu", &out.acked) != 1) out.acked = 0;
    std::fclose(f);
  }
  if (FILE* f = std::fopen((o.dir + "/primary.result").c_str(), "r")) {
    if (std::fscanf(f, "%lf", &out.primary_secs) != 1) out.primary_secs = 0;
    std::fclose(f);
  }
  char bh[32] = {};
  FILE* f = std::fopen((o.dir + "/backup.result").c_str(), "r");
  if (!f || std::fscanf(f, "%llu %31s %llu %zu %lld %lld %lld %llu %llu", &out.final_seq, bh, &out.from_primary,
                        &out.partial, &out.detected, &out.ready, &out.first_durable, &out.lag_ns, &out.bad) != 9) {
    return out;
  }
  std::fclose(f);
  out.backup_hash = bh;

  // the auditor replays the backup's journal from scratch
  auto audit = std::make_unique<Replica>();
  Reader rd((o.dir + "/backup/journal.log").c_str());
  Record r;
  while (rd.next(r) == Reader::Status::Ok) audit->apply(r), ++out.audited;
  char ah[32];
  std::snprintf(ah, sizeof ah, "%016llx", (unsigned long long)audit->hash());
  out.audit_hash = ah;

  const auto pc = read_ckpts(o.dir + "/primary.ckpt");
  const auto bc = read_ckpts(o.dir + "/backup.ckpt");
  for (const auto& [seq, h] : pc) {
    auto it = bc.find(seq);
    if (it == bc.end()) continue;
    ++out.ck_common;
    out.ck_agree += it->second == h;
  }
  out.ok = true;
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const char* k = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : "";
    if (!std::strcmp(k, "--orders")) o.orders = cli::whole(k, v, 1, 1'000'000'000), ++i;
    else if (!std::strcmp(k, "--kill-at")) o.kill_at = cli::real(k, v, 0.01, 0.99), ++i;
    else if (!std::strcmp(k, "--trials")) o.trials = static_cast<int>(cli::whole(k, v, 1, 1000)), ++i;
    else if (!std::strcmp(k, "--batch")) o.batch = cli::whole(k, v, 1, 1 << 16), ++i;
    else if (!std::strcmp(k, "--link-us")) o.link_us = static_cast<int>(cli::whole(k, v, 0, 1'000'000)), ++i;
    else if (!std::strcmp(k, "--seed")) o.seed = cli::whole(k, v, 0, UINT64_MAX), ++i;
    else if (!std::strcmp(k, "--dir") && *v) o.dir = v, ++i;
    else {
      std::fprintf(stderr, "usage: replicate [--orders N] [--kill-at 0.01..0.99] [--trials N] [--batch 1..65536]\n"
                           "                 [--link-us US] [--seed N] [--dir DIR]\n");
      return 2;
    }
  }
  signal(SIGPIPE, SIG_IGN);
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  std::printf("replication over TCP (localhost) with %d us added each way, %llu orders, fdatasync every %zu on each side\n\n",
              o.link_us, (unsigned long long)o.orders, o.batch);
  std::printf("throughput, no crash:\n");
  for (Mode m : {Mode::Async, Mode::Sync}) {
    const Run r = run(o, m, false);
    std::printf("  %-5s  %6.3f M orders/s  (backup on average %.0f us behind)  final state %s\n", name(m),
                r.primary_secs > 0 ? static_cast<double>(o.orders) / r.primary_secs / 1e6 : 0.0, r.lag_ns / 1e3,
                r.ok && r.backup_hash == r.audit_hash && r.audited == o.orders ? "identical" : "MISMATCH");
  }

  bool all_ok = true;
  for (Mode m : {Mode::Async, Mode::Sync}) {
    std::printf("\n%s, primary SIGKILLed %d time%s:\n", name(m), o.trials, o.trials > 1 ? "s, from 20% to 80% of the way through" : "");
    int runs = 0, with_loss = 0, identical = 0;
    long long max_lost = 0, sum_lost = 0;
    std::vector<double> takeover;
    for (int t = 0; t < o.trials; ++t) {
      Options ot = o;
      if (o.trials > 1) ot.kill_at = 0.2 + 0.6 * (t + 0.5) / o.trials;
      const Run r = run(ot, m, true);
      if (!r.ok || !r.killed) {
        std::printf("  trial %d: %s\n", t, r.killed ? "backup failed" : "primary finished before the kill");
        all_ok = false;
        continue;
      }
      ++runs;
      const long long lost = std::max(0LL, static_cast<long long>(r.acked) - static_cast<long long>(r.from_primary));
      with_loss += lost > 0;
      max_lost = std::max(max_lost, lost);
      sum_lost += lost;
      takeover.push_back((r.ready - r.killed_at) / 1e6);
      const bool same = r.backup_hash == r.audit_hash && r.audited == o.orders && r.ck_agree == r.ck_common;
      identical += same;
      if (o.trials == 1) {
        std::printf("  primary had accepted %llu orders; the backup had %llu of them on its disk\n", r.acked, r.from_primary);
        std::printf("  backup noticed the dropped connection %.2f ms after the kill and was taking orders %.2f ms after it\n",
                    (r.detected - r.killed_at) / 1e6, (r.ready - r.killed_at) / 1e6);
        std::printf("  checkpoints: primary and backup agree at %d of %d shared points\n", r.ck_agree, r.ck_common);
        std::printf("  state hash: backup %s, auditor replay of its journal %s -> %s\n", r.backup_hash.c_str(),
                    r.audit_hash.c_str(), same ? "IDENTICAL" : "MISMATCH");
      }
      all_ok = all_ok && same && (m == Mode::Async || lost == 0);
    }
    if (!runs) continue;
    std::sort(takeover.begin(), takeover.end());
    std::printf("  accepted orders lost: in %d of %d crashes (most %lld, average %.0f)\n", with_loss, runs, max_lost,
                static_cast<double>(sum_lost) / runs);
    std::printf("  takeover: median %.2f ms, slowest %.2f ms; final state identical to the auditor's replay in %d of %d\n",
                takeover[takeover.size() / 2], takeover.back(), identical, runs);
  }
  return all_ok ? 0 : 1;
}
