// Open-addressing hash map from order id to a pool slot.
//
// std::unordered_map allocates a node per insert and chases pointers on every lookup,
// which shows up immediately in the matching benchmarks. This one is a flat array with
// linear probing: one allocation up front (it only grows when it gets 70% full), and a
// lookup is usually a single cache line.
//
// Deletes shift the rest of their probe run back instead of leaving tombstones. The first
// version used tombstones, and an exchange deletes constantly (every fill and every
// cancel), so they piled up and forced a full rehash every couple of hundred thousand
// deletes: a stall of milliseconds on whichever order happened to trigger it.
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
      if (!e.full) return kMissing;
      if (e.id == id) return e.value;
    }
  }

  // Returns false if the id is already present.
  bool insert(OrderId id, std::uint32_t value) {
    if ((size_ + 1) * 10 > entries_.size() * 7) rehash(entries_.size() * 2);
    for (std::size_t i = slot(id);; i = (i + 1) & mask_) {
      Entry& e = entries_[i];
      if (!e.full) {
        e = {id, value, true};
        ++size_;
        return true;
      }
      if (e.id == id) return false;
    }
  }

  bool erase(OrderId id) {
    std::size_t hole = slot(id);
    for (;; hole = (hole + 1) & mask_) {
      if (!entries_[hole].full) return false;
      if (entries_[hole].id == id) break;
    }
    // Backward shift: walk the rest of the run, and move back any entry whose home slot
    // lies at or before the hole (cyclically), so every lookup still finds it.
    for (std::size_t j = (hole + 1) & mask_; entries_[j].full; j = (j + 1) & mask_) {
      const std::size_t home = slot(entries_[j].id);
      // can entry j stay where it is? only if its home lies strictly after the hole, up to j
      const bool stays = hole <= j ? (hole < home && home <= j) : (hole < home || home <= j);
      if (stays) continue;
      entries_[hole] = entries_[j];
      hole = j;
    }
    entries_[hole].full = false;
    --size_;
    return true;
  }

 private:
  struct Entry {
    OrderId id;
    std::uint32_t value;
    bool full;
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
    entries_.assign(capacity, Entry{0, 0, false});
    mask_ = capacity - 1;
    size_ = 0;
    for (const Entry& e : old) {
      if (e.full) insert(e.id, e.value);
    }
  }

  std::vector<Entry> entries_;
  std::size_t mask_ = 0;
  std::size_t size_ = 0;
};

}  // namespace tickforge
