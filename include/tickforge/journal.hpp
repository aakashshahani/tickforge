#pragma once
// Write-ahead journal of the commands an exchange receives.
//
// Every command gets a sequence number and goes into this file before the matching engine
// sees it. Matching is deterministic, so any engine that applies the same commands in the
// same order ends in the same state: a backup that follows the file is a copy of the
// primary, and after a crash the file *is* the exchange. This is how the big venues do
// it (a sequencer plus replicated deterministic engines), rather than replicating state.
//
// Records are fixed-size (48 bytes) and carry a CRC, so a reader can tell a complete
// record from one the writer was killed in the middle of. Writes are batched and synced
// together ("group commit"): one fdatasync per batch instead of one per order.
//
// Linux/POSIX only; records are in the machine's byte order.
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

#include "types.hpp"

namespace tickforge::journal {

enum class Type : std::uint8_t { New = 1, Cancel = 2, Modify = 3 };

struct Record {
  std::uint64_t seq;
  std::int64_t price;
  std::uint64_t order_id;
  std::uint64_t ts_ns;
  std::uint32_t qty;
  Type type;
  Side side;
  TimeInForce tif;
  std::uint8_t market;
  std::uint32_t crc;  // over everything above, and the owner if there is one
  OwnerId owner = 0;
  SelfTrade self_trade = SelfTrade::CancelIncoming;
  std::uint8_t pad = 0;
};
static_assert(sizeof(Record) == 48);
static_assert(std::is_trivially_copyable_v<Record>);
inline constexpr std::size_t kCrcBytes = offsetof(Record, crc);

/// CRC-32 (the zlib/Ethernet polynomial), table-driven.
inline std::uint32_t crc32(const void* data, std::size_t n) {
  static const auto table = [] {
    std::array<std::uint32_t, 256> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
      std::uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  std::uint32_t c = 0xFFFFFFFFu;
  const auto* p = static_cast<const std::uint8_t*>(data);
  for (std::size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}

// The owner took over bytes that used to be zero padding outside the checksum. Mixing it in
// only when it isn't zero protects it and keeps older journals valid.
inline std::uint32_t checksum(const Record& r) {
  const std::uint32_t tag = r.owner | std::uint32_t{static_cast<std::uint8_t>(r.self_trade)} << 16 |
                            std::uint32_t{r.pad} << 24;
  return crc32(&r, kCrcBytes) ^ (tag ? crc32(&tag, sizeof tag) : 0);
}
inline void seal(Record& r) { r.crc = checksum(r); }
inline bool intact(const Record& r) { return r.crc == checksum(r); }

class Reader {
 public:
  enum class Status { Ok, End, Torn, Corrupt, Gap };

  explicit Reader(const char* path) : fd_(::open(path, O_RDONLY)), buf_(4096 * sizeof(Record)) {}
  ~Reader() {
    if (fd_ >= 0) ::close(fd_);
  }
  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;

  bool ok() const { return fd_ >= 0; }

  /// The next record, if a complete and valid one is there. End and Torn don't move the
  /// read position, so a follower can call again once more has been written.
  Status next(Record& out) {
    // reads come from a buffer refilled in large chunks: one system call per record
    // would cap replay at a fraction of what the engine can do
    if (len_ - pos_ < sizeof(Record)) {
      const ssize_t got = ::pread(fd_, buf_.data(), buf_.size(), static_cast<off_t>(offset_));
      pos_ = 0;
      len_ = got > 0 ? static_cast<std::size_t>(got) : 0;
      if (len_ == 0) return Status::End;
      if (len_ < sizeof(Record)) return Status::Torn;
    }
    Record r;
    std::memcpy(&r, buf_.data() + pos_, sizeof r);
    // a bad record may be one the writer hasn't finished yet: drop the buffer so the next
    // call reads it again from the file
    if (!intact(r)) return len_ = pos_ = 0, Status::Corrupt;
    if (r.seq != next_seq_) return len_ = pos_ = 0, Status::Gap;
    out = r;
    pos_ += sizeof r;
    offset_ += sizeof r;
    ++next_seq_;
    return Status::Ok;
  }

  std::uint64_t next_seq() const { return next_seq_; }
  std::uint64_t valid_bytes() const { return offset_; }

 private:
  int fd_;
  std::vector<char> buf_;
  std::size_t pos_ = 0, len_ = 0;  // unread part of buf_, which starts at offset_
  std::uint64_t offset_ = 0;
  std::uint64_t next_seq_ = 1;
};

class Writer {
 public:
  enum class Sync { None, Batch };  // Batch: fdatasync once per flushed batch

  /// Opens (or creates) a journal for appending. Anything after the last valid record (a
  /// torn tail from a writer that died mid-write) is cut off first, so sequencing carries
  /// on cleanly from there. A damaged record with intact records after it is not a torn
  /// tail: cutting there would throw away real history, so the file is left untouched,
  /// ok() is false and corrupt_at says where the damage starts.
  ///
  /// One writer at a time: two of them would interleave records under the same sequence
  /// numbers. The file is locked before it is read, so nothing can be appended in between;
  /// if another writer has it, ok() is false and locked_out is true. The kernel drops the
  /// lock when the writer's process ends, however it ends, so a crash never leaves it held.
  Writer(const char* path, Sync sync, std::size_t batch = 256) : sync_(sync), batch_(batch) {
    if (!open_locked(path)) return;
    Reader r(path);
    if (r.ok()) {
      Record rec;
      while (r.next(rec) == Reader::Status::Ok) {
      }
      valid_ = r.valid_bytes();
      next_seq_ = r.next_seq();
    }
    continue_from_valid();
  }

  /// For a reader that has just followed the journal to its end and knows where the valid
  /// part stops: take over writing without scanning the file again.
  Writer(const char* path, Sync sync, std::size_t batch, const Reader& followed)
      : sync_(sync), batch_(batch), valid_(followed.valid_bytes()), next_seq_(followed.next_seq()) {
    if (open_locked(path)) continue_from_valid();
  }

  ~Writer() {
    flush();
    if (fd_ >= 0) ::close(fd_);
  }
  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;

 private:
  bool open_locked(const char* path) {
    buf_.reserve(batch_);
    fd_ = ::open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) return false;
    int r;
    while ((r = ::flock(fd_, LOCK_EX | LOCK_NB)) != 0 && errno == EINTR) {
    }
    if (r == 0) return true;
    locked_out = errno == EWOULDBLOCK;
    close_fd();
    return false;
  }

  void continue_from_valid() {
    const off_t end = ::lseek(fd_, 0, SEEK_END);
    if (end < 0) return close_fd();
    const std::uint64_t tail = static_cast<std::uint64_t>(end) - valid_;
    if (tail && intact_record_after(valid_, static_cast<std::uint64_t>(end))) {
      corrupt_at = valid_;
      return close_fd();
    }
    truncated = tail;
    if (truncated && ::ftruncate(fd_, static_cast<off_t>(valid_)) != 0) return close_fd();
    ::lseek(fd_, static_cast<off_t>(valid_), SEEK_SET);
  }

  // Is there a complete record with a good CRC anywhere in [from, end)? Records are always
  // written whole and back to back, so they sit at multiples of 48 from the start.
  bool intact_record_after(std::uint64_t from, std::uint64_t end) const {
    for (std::uint64_t at = from; at + sizeof(Record) <= end; at += sizeof(Record)) {
      Record r;
      if (::pread(fd_, &r, sizeof r, static_cast<off_t>(at)) != static_cast<ssize_t>(sizeof r)) return false;
      if (intact(r)) return true;
    }
    return false;
  }

  void close_fd() {
    ::close(fd_);
    fd_ = -1;
  }

 public:
  /// False if the file could not be opened, was refused (see corrupt_at and locked_out), or a write or
  /// sync failed in a way that cannot be retried. durable() stops advancing once false.
  bool ok() const { return fd_ >= 0 && !failed_; }

  /// Stamps the next sequence number on `r` and queues it; returns the number.
  std::uint64_t append(Record r) {
    r.seq = next_seq_++;
    seal(r);
    buf_.push_back(r);
    if (buf_.size() >= batch_) flush();
    return r.seq;
  }

  /// Writes what's queued and, with Sync::Batch, waits until it is on disk. Everything up
  /// to durable() can be acknowledged to clients.
  ///
  /// A short write (disk full, file size limit) leaves the rest queued and the next flush
  /// carries on from the first byte not yet written, so no record is written twice. A
  /// failed fdatasync is final: after one, the kernel may already have dropped the pages it
  /// could not write, so a later sync that succeeds proves nothing.
  void flush() {
    if (buf_.empty() || fd_ < 0 || failed_) return;
    const char* base = reinterpret_cast<const char*>(buf_.data());
    const std::size_t total = buf_.size() * sizeof(Record);
    while (written_ < total) {
      const ssize_t n = ::write(fd_, base + written_, total - written_);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return;  // leave the rest queued; the caller sees durable() not advancing
      written_ += static_cast<std::size_t>(n);
    }
    if (sync_ == Sync::Batch) {
      if (::fdatasync(fd_) != 0) {
        failed_ = true;
        return;
      }
      ++syncs;
    }
    durable_ = buf_.back().seq;
    buf_.clear();
    written_ = 0;
  }

  std::uint64_t durable() const { return durable_; }
  std::uint64_t next_seq() const { return next_seq_; }

  std::uint64_t syncs = 0;
  std::uint64_t truncated = 0;  // bytes of torn tail removed on open
  std::uint64_t corrupt_at = 0;  // if refused on open: offset of the damaged record
  bool locked_out = false;       // refused on open: another writer has the journal

 private:
  int fd_ = -1;
  Sync sync_;
  std::size_t batch_;
  std::vector<Record> buf_;
  std::size_t written_ = 0;  // bytes at the front of buf_ already in the file
  bool failed_ = false;
  std::uint64_t valid_ = 0, next_seq_ = 1, durable_ = 0;
};

}  // namespace tickforge::journal
