#include <doctest/doctest.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <random>
#include <string>

#include "tickforge/replica.hpp"

using namespace tickforge;
using journal::Reader;
using journal::Record;
using journal::Type;
using journal::Writer;

namespace {

std::string temp_path(const char* name) {
  std::string p = "/tmp/tickforge_test_" + std::to_string(::getpid()) + "_" + name;
  std::remove(p.c_str());
  return p;
}

Record order(std::uint64_t id, Side s, Price px, Qty q) {
  Record r{};
  r.type = Type::New;
  r.order_id = id;
  r.side = s;
  r.price = px;
  r.qty = q;
  r.tif = TimeInForce::Day;
  return r;
}

// a stream of random orders, cancels and modifies around a moving price
std::vector<Record> random_flow(std::size_t n, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::vector<Record> out;
  Price mid = 100 * kPriceScale;
  std::uint64_t next_id = 1;
  for (std::size_t i = 0; i < n; ++i) {
    const unsigned k = rng() % 100;
    mid += (static_cast<Price>(rng() % 3) - 1) * 100;
    if (k < 70 || next_id < 10) {
      const Side s = rng() & 1 ? Side::Buy : Side::Sell;
      const Price px = mid + (s == Side::Buy ? -1 : 1) * static_cast<Price>(rng() % 8) * 100 -
                       (s == Side::Buy ? -1 : 1) * 200;
      Record r = order(next_id++, s, px, static_cast<Qty>(100 * (1 + rng() % 5)));
      r.market = k < 8;
      r.owner = static_cast<OwnerId>(rng() % 6);
      r.self_trade = rng() & 1 ? SelfTrade::CancelResting : SelfTrade::CancelIncoming;
      out.push_back(r);
    } else if (k < 90) {
      Record r{};
      r.type = Type::Cancel;
      r.order_id = 1 + rng() % (next_id - 1);
      out.push_back(r);
    } else {
      Record r{};
      r.type = Type::Modify;
      r.order_id = 1 + rng() % (next_id - 1);
      r.price = mid;
      r.qty = static_cast<Qty>(100 * (1 + rng() % 3));
      out.push_back(r);
    }
  }
  return out;
}

}  // namespace

TEST_CASE("journal round trip keeps order, sequence and contents") {
  const std::string path = temp_path("roundtrip");
  const auto flow = random_flow(10'000, 3);
  {
    Writer w(path.c_str(), Writer::Sync::None, 64);
    REQUIRE(w.ok());
    for (const Record& r : flow) w.append(r);
  }
  Reader rd(path.c_str());
  Record got;
  std::size_t n = 0;
  while (rd.next(got) == Reader::Status::Ok) {
    REQUIRE(got.seq == n + 1);
    REQUIRE(got.order_id == flow[n].order_id);
    REQUIRE(got.type == flow[n].type);
    ++n;
  }
  CHECK(n == flow.size());
  std::remove(path.c_str());
}

TEST_CASE("a flipped bit is caught by the CRC") {
  const std::string path = temp_path("corrupt");
  {
    Writer w(path.c_str(), Writer::Sync::None);
    for (int i = 0; i < 3; ++i) w.append(order(i + 1, Side::Buy, 100, 100));
  }
  {
    // flip one bit in the second record's price
    const int fd = ::open(path.c_str(), O_RDWR);
    std::uint8_t b;
    REQUIRE(::pread(fd, &b, 1, 48 + 8) == 1);
    b ^= 0x10;
    REQUIRE(::pwrite(fd, &b, 1, 48 + 8) == 1);
    ::close(fd);
  }
  Reader rd(path.c_str());
  Record r;
  CHECK(rd.next(r) == Reader::Status::Ok);
  CHECK(rd.next(r) == Reader::Status::Corrupt);
  std::remove(path.c_str());
}

TEST_CASE("the CRC covers every bit of every field") {
  Record r = order(42, Side::Sell, 12345, 77);
  r.seq = 9;
  r.ts_ns = 1'700'000'000'000'000'000ull;
  r.tif = TimeInForce::IOC;
  r.market = 1;
  for (const OwnerId owner : {0, 7}) {
    r.owner = owner;
    r.self_trade = owner ? SelfTrade::CancelResting : SelfTrade::CancelIncoming;
    journal::seal(r);
    REQUIRE(journal::intact(r));
    for (std::size_t byte = 0; byte < sizeof r; ++byte) {
      for (int bit = 0; bit < 8; ++bit) {
        Record bad = r;
        reinterpret_cast<std::uint8_t*>(&bad)[byte] ^= static_cast<std::uint8_t>(1u << bit);
        CHECK_MESSAGE(!journal::intact(bad), "owner " << owner << " byte " << byte << " bit " << bit);
      }
    }
  }
}

TEST_CASE("a journal written before orders had owners still reads") {
  Record r = order(42, Side::Sell, 12345, 77);
  r.seq = 1;
  r.crc = journal::crc32(&r, journal::kCrcBytes);  // all the old checksum covered
  CHECK(journal::intact(r));
}

TEST_CASE("a torn last record is cut off and sequencing carries on") {
  const std::string path = temp_path("torn");
  {
    Writer w(path.c_str(), Writer::Sync::None);
    for (int i = 0; i < 5; ++i) w.append(order(i + 1, Side::Sell, 200, 100));
  }
  {
    // the writer died 20 bytes into a sixth record
    const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND);
    const char junk[20] = {1, 2, 3};
    REQUIRE(::write(fd, junk, sizeof junk) == 20);
    ::close(fd);
  }
  {
    Reader rd(path.c_str());
    Record r;
    for (int i = 0; i < 5; ++i) REQUIRE(rd.next(r) == Reader::Status::Ok);
    CHECK(rd.next(r) == Reader::Status::Torn);
  }
  {
    Writer w(path.c_str(), Writer::Sync::None);
    CHECK(w.truncated == 20);
    CHECK(w.append(order(6, Side::Sell, 200, 100)) == 6);
  }
  Reader rd(path.c_str());
  Record r;
  int n = 0;
  while (rd.next(r) == Reader::Status::Ok) ++n;
  CHECK(n == 6);
  std::remove(path.c_str());
}

namespace {

void flip_bit(const std::string& path, off_t at) {
  const int fd = ::open(path.c_str(), O_RDWR);
  std::uint8_t b;
  REQUIRE(::pread(fd, &b, 1, at) == 1);
  b ^= 0x04;
  REQUIRE(::pwrite(fd, &b, 1, at) == 1);
  ::close(fd);
}

off_t file_size(const std::string& path) {
  struct stat st {};
  REQUIRE(::stat(path.c_str(), &st) == 0);
  return st.st_size;
}

}  // namespace

TEST_CASE("a damaged record in the middle is not cut off as if it were a torn tail") {
  const std::string path = temp_path("middle");
  {
    Writer w(path.c_str(), Writer::Sync::None);
    for (int i = 0; i < 10; ++i) w.append(order(i + 1, Side::Buy, 100, 100));
  }
  flip_bit(path, 3 * 48 + 8);  // the fourth record's price
  const off_t before = file_size(path);
  {
    Writer w(path.c_str(), Writer::Sync::None);
    CHECK_FALSE(w.ok());
    CHECK(w.corrupt_at == 3 * 48);
    CHECK(w.truncated == 0);
  }
  // nothing was thrown away: the six records after the damage are still there
  CHECK(file_size(path) == before);
  CHECK(before == 10 * 48);
  std::remove(path.c_str());
}

TEST_CASE("a damaged last record is a torn tail and is cut off") {
  const std::string path = temp_path("lastbad");
  {
    Writer w(path.c_str(), Writer::Sync::None);
    for (int i = 0; i < 10; ++i) w.append(order(i + 1, Side::Buy, 100, 100));
  }
  flip_bit(path, 9 * 48 + 8);
  {
    Writer w(path.c_str(), Writer::Sync::None);
    CHECK(w.ok());
    CHECK(w.truncated == 48);
    CHECK(w.append(order(10, Side::Buy, 100, 100)) == 10);
  }
  Reader rd(path.c_str());
  Record r;
  int n = 0;
  while (rd.next(r) == Reader::Status::Ok) ++n;
  CHECK(n == 10);
  std::remove(path.c_str());
}

TEST_CASE("a short write is resumed, not written again from the start") {
  const std::string path = temp_path("short");
  // a file size limit makes write() stop part way through the batch (then fail with EFBIG)
  rlimit old{};
  REQUIRE(::getrlimit(RLIMIT_FSIZE, &old) == 0);
  auto old_handler = std::signal(SIGXFSZ, SIG_IGN);
  {
    Writer w(path.c_str(), Writer::Sync::None, 256);
    for (int i = 0; i < 20; ++i) w.append(order(i + 1, Side::Sell, 300, 10));
    rlimit lim = old;
    lim.rlim_cur = 48 * 5 + 10;
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &lim) == 0);
    w.flush();
    CHECK(w.durable() == 0);
    CHECK(file_size(path) == 48 * 5 + 10);
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &old) == 0);
    w.flush();
    CHECK(w.durable() == 20);
    CHECK(w.ok());
  }
  std::signal(SIGXFSZ, old_handler);
  CHECK(file_size(path) == 20 * 48);
  Reader rd(path.c_str());
  Record r;
  for (std::uint64_t seq = 1; seq <= 20; ++seq) {
    REQUIRE(rd.next(r) == Reader::Status::Ok);
    CHECK(r.seq == seq);
  }
  CHECK(rd.next(r) == Reader::Status::End);
  std::remove(path.c_str());
}

TEST_CASE("replicas fed the same journal end in the same state") {
  const auto flow = random_flow(200'000, 11);
  Replica a, b;
  std::uint64_t seq = 0;
  for (Record r : flow) {
    r.seq = ++seq;
    a.apply(r);
  }
  seq = 0;
  for (Record r : flow) {
    r.seq = ++seq;
    b.apply(r);
  }
  CHECK(a.hash() == b.hash());
  CHECK(a.trades() > 1000);

  // and a single different command anywhere changes the hash
  Replica c;
  seq = 0;
  for (std::size_t i = 0; i < flow.size(); ++i) {
    Record r = flow[i];
    r.seq = ++seq;
    if (i == flow.size() / 2 && r.type == Type::New) r.qty += 100;
    if (i == flow.size() / 2 && r.type != Type::New) r.type = Type::Cancel, r.order_id = 1;
    c.apply(r);
  }
  CHECK(c.hash() != a.hash());
}

TEST_CASE("a follower can take over writing where it stopped reading") {
  const std::string path = temp_path("takeover");
  {
    Writer w(path.c_str(), Writer::Sync::None);
    for (int i = 0; i < 7; ++i) w.append(order(i + 1, Side::Buy, 100, 100));
  }
  {
    const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND);  // and a torn eighth
    const char junk[30] = {9};
    REQUIRE(::write(fd, junk, sizeof junk) == 30);
    ::close(fd);
  }
  Reader rd(path.c_str());
  Record r;
  while (rd.next(r) == Reader::Status::Ok) {
  }
  CHECK(rd.next_seq() == 8);
  {
    Writer w(path.c_str(), Writer::Sync::None, 16, rd);
    CHECK(w.truncated == 30);
    CHECK(w.append(order(8, Side::Buy, 100, 100)) == 8);
  }
  Reader again(path.c_str());
  int n = 0;
  while (again.next(r) == Reader::Status::Ok) ++n;
  CHECK(n == 8);
  std::remove(path.c_str());
}

TEST_CASE("a second writer is refused and leaves the journal alone") {
  const std::string path = temp_path("locked");
  Writer first(path.c_str(), Writer::Sync::None, 1);
  REQUIRE(first.ok());
  first.append(order(1, Side::Buy, 100, 100));

  Writer second(path.c_str(), Writer::Sync::None, 1);
  CHECK_FALSE(second.ok());
  CHECK(second.locked_out);
  second.append(order(2, Side::Sell, 100, 100));  // goes nowhere
  second.flush();
  CHECK(second.durable() == 0);

  Reader followed(path.c_str());
  Record r;
  while (followed.next(r) == Reader::Status::Ok) {
  }
  Writer takeover(path.c_str(), Writer::Sync::None, 1, followed);
  CHECK(takeover.locked_out);  // a backup can't take over from a primary that is still alive

  CHECK(first.append(order(2, Side::Buy, 100, 100)) == 2);
  Reader rd(path.c_str());
  int n = 0;
  while (rd.next(r) == Reader::Status::Ok) ++n;
  CHECK(n == 2);
  std::remove(path.c_str());
}

TEST_CASE("a killed writer leaves no lock behind") {
  const std::string path = temp_path("killed");
  int ready[2];
  REQUIRE(::pipe(ready) == 0);
  const pid_t child = ::fork();
  if (child == 0) {
    Writer w(path.c_str(), Writer::Sync::None, 1);
    w.append(order(1, Side::Buy, 100, 100));
    const char ok = w.ok();
    if (::write(ready[1], &ok, 1) != 1) std::_Exit(1);
    for (;;) ::pause();
  }
  REQUIRE(child > 0);
  char ok = 0;
  REQUIRE(::read(ready[0], &ok, 1) == 1);
  REQUIRE(ok);
  CHECK(Writer(path.c_str(), Writer::Sync::None).locked_out);

  ::kill(child, SIGKILL);
  int status = 0;
  ::waitpid(child, &status, 0);
  Writer w(path.c_str(), Writer::Sync::None, 1);
  CHECK(w.ok());
  CHECK(w.append(order(2, Side::Buy, 100, 100)) == 2);
  ::close(ready[0]);
  ::close(ready[1]);
  std::remove(path.c_str());
}

TEST_CASE("replicas that disagree only on a reduced order have different hashes") {
  auto run = [](Qty shrink_to) {
    Replica rep;
    journal::Record add{}, mod{};
    add.seq = 1, add.type = journal::Type::New, add.order_id = 7, add.side = Side::Buy, add.price = 100, add.qty = 50;
    mod.seq = 2, mod.type = journal::Type::Modify, mod.order_id = 7, mod.side = Side::Buy, mod.price = 100, mod.qty = shrink_to;
    rep.apply(add), rep.apply(mod);
    return rep.hash();
  };
  CHECK(run(30) == run(30));
  CHECK(run(30) != run(20));  // before any fill shows the difference
}
