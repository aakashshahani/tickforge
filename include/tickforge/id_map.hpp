// Open-addressing hash map from order id to a pool slot.
//
// std::unordered_map allocates a node per insert and chases pointers on every lookup,
// which shows up immediately in the matching benchmarks. This one is a flat array with
// linear probing: one allocation up front (it only grows when it gets 70% full), and a
// lookup is usually a single cache line.
#pragma once

#include <cstdint>
#include <vector>

#include "types.hpp"

namespace tickforge {

class IdMap {
 public:
  static constexpr std::uint32_t kMissing = 0xffffffffu;

  explicit IdMap(std::size_t expected = 1 << 16) { rehash(capacity_for(expected)); }

  std::size_t size() const { return size_; }

  std::uint32_t find(OrderId id) const {
    for (std::size_t i = slot(id);; i = (i + 1) & mask_) {
      const Entry& e = entries_[i];
      if (e.state == kEmpty) return kMissing;
      if (e.state == kFull && e.id == id) return e.value;
    }
  }

  // Returns false if the id is already present.
  bool insert(OrderId id, std::uint32_t value) {
    if ((size_ + tombstones_ + 1) * 10 > entries_.size() * 7) rehash(capacity_for(size_ * 2 + 16));
    std::size_t first_free = SIZE_MAX;
    for (std::size_t i = slot(id);; i = (i + 1) & mask_) {
      Entry& e = entries_[i];
      if (e.state == kFull) {
        if (e.id == id) return false;
      } else if (e.state == kTomb) {
        if (first_free == SIZE_MAX) first_free = i;
      } else {  // empty: the id isn't in the table
        Entry& dst = entries_[first_free == SIZE_MAX ? i : first_free];
        if (dst.state == kTomb) --tombstones_;
        dst = {id, value, kFull};
        ++size_;
        return true;
      }
    }
  }

  bool erase(OrderId id) {
    for (std::size_t i = slot(id);; i = (i + 1) & mask_) {
      Entry& e = entries_[i];
      if (e.state == kEmpty) return false;
      if (e.state == kFull && e.id == id) {
        e.state = kTomb;
        --size_;
        ++tombstones_;
        return true;
      }
    }
  }

 private:
  enum : std::uint8_t { kEmpty = 0, kFull = 1, kTomb = 2 };
  struct Entry {
    OrderId id;
    std::uint32_t value;
    std::uint8_t state;
  };

  static std::size_t capacity_for(std::size_t n) {
    std::size_t c = 16;
    while (c * 7 < n * 10) c <<= 1;
    return c;
  }

  // splitmix64 finalizer: order ids are often sequential, so they need real mixing
  std::size_t slot(OrderId id) const {
    std::uint64_t z = id + 0x9e3779b97f4a7c15ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return static_cast<std::size_t>(z ^ (z >> 31)) & mask_;
  }

  void rehash(std::size_t capacity) {
    std::vector<Entry> old;
    old.swap(entries_);
    entries_.assign(capacity, Entry{0, 0, kEmpty});
    mask_ = capacity - 1;
    size_ = 0;
    tombstones_ = 0;
    for (const Entry& e : old) {
      if (e.state == kFull) insert(e.id, e.value);
    }
  }

  std::vector<Entry> entries_;
  std::size_t mask_ = 0;
  std::size_t size_ = 0;
  std::size_t tombstones_ = 0;
};

}  // namespace tickforge
