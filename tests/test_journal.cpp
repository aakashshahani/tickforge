#include <doctest/doctest.h>
#include <fcntl.h>
#include <unistd.h>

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
  journal::seal(r);
  REQUIRE(journal::intact(r));
  // every byte up to and including the CRC itself; only the trailing pad is outside it
  for (std::size_t byte = 0; byte < journal::kCrcBytes + sizeof r.crc; ++byte) {
    for (int bit = 0; bit < 8; ++bit) {
      Record bad = r;
      reinterpret_cast<std::uint8_t*>(&bad)[byte] ^= static_cast<std::uint8_t>(1u << bit);
      CHECK_MESSAGE(!journal::intact(bad), "byte " << byte << " bit " << bit);
    }
  }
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
