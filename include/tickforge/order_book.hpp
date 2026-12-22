// A limit order book for one instrument: price levels, each a FIFO queue of orders.
//
// Layout choices, all aimed at the common case where nearly every add, cancel and
// trade happens within a few ticks of the best price:
//   * orders live in one preallocated array and link to each other by index, so the
//     hot path never calls the allocator and a cancel is O(1) once the order is found;
//   * each side's levels sit in a sorted vector with the best price at the back, so
//     touching the top of the book is cheap and walking it is cache friendly;
//   * an open-addressing map finds an order by id.
//
// The book itself never matches anything. MatchingEngine does that on top of it, and
// the ITCH replay uses the book directly, since an exchange's own feed only ever adds
// orders that didn't cross.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "id_map.hpp"
#include "types.hpp"

namespace tickforge {

constexpr std::uint32_t kNil = 0xffffffffu;

struct Order {
  OrderId id;
  Price price;
  Qty qty;
  Side side;
  SelfTrade self_trade;  // both only matter to the matching engine; they fit in what was padding
  OwnerId owner;
  std::uint32_t prev;  // neighbours in the level's queue, as pool indices
  std::uint32_t next;
};
static_assert(sizeof(Order) == 32);  // two to a cache line

struct Level {
  Price price;
  std::uint64_t total;  // sum of resting quantity
  std::uint32_t count;  // number of orders
  std::uint32_t head;   // oldest order (first to fill)
  std::uint32_t tail;
};

class OrderBook {
 public:
  // `max_orders` is the initial capacity; the pool doubles if it ever runs out.
  //
  // The id map is sized for the orders resting at once, not for the pool. Sizing it for
  // the pool looked harmless and cost about 50 ns on every lookup: with room for 4 million
  // orders the table was 128 MB, so ids that were alive at the same time sat far apart
  // and nearly every lookup missed the cache. The pool doesn't have that problem (freed
  // slots are reused newest-first, so the busy part stays small and hot), and the map
  // still grows if more orders rest than this.
  explicit OrderBook(std::size_t max_orders = 1 << 20, std::size_t resting = 1 << 18)
      : ids_(max_orders < resting ? max_orders : resting) {
    pool_.resize(max_orders);
    // thread every slot onto the free list up front
    for (std::size_t i = 0; i < max_orders; ++i) {
      pool_[i].next = i + 1 < max_orders ? static_cast<std::uint32_t>(i + 1) : kNil;
    }
    free_ = max_orders ? 0 : kNil;
  }

  // ---- queries --------------------------------------------------------------------

  bool has_bid() const { return !bids_.empty(); }
  bool has_ask() const { return !asks_.empty(); }
  Price best_bid() const { return bids_.back().price; }
  Price best_ask() const { return asks_.back().price; }
  std::size_t order_count() const { return ids_.size(); }

  // levels of one side, best first: [0] is the top of book
  std::size_t depth(Side s) const { return levels(s).size(); }
  const Level& level(Side s, std::size_t i) const {
    const auto& v = levels(s);
    return v[v.size() - 1 - i];
  }

  const Order* find(OrderId id) const {
    std::uint32_t i = ids_.find(id);
    return i == IdMap::kMissing ? nullptr : &pool_[i];
  }

  const Order& order_at(std::uint32_t index) const { return pool_[index]; }

  // Shares that must trade or cancel at this order's price before it fills: its place in
  // the queue. Walks the orders in front of it. 0 for an unknown order.
  std::uint64_t ahead_of(OrderId id) const {
    const Order* o = find(id);
    std::uint64_t sum = 0;
    for (std::uint32_t i = o ? o->prev : kNil; i != kNil; i = pool_[i].prev) sum += pool_[i].qty;
    return sum;
  }

  // ---- mutations --------------------------------------------------------------------

  // Rest an order at the back of its price level. Does not check for crossing.
  Reason add(OrderId id, Side side, Price price, Qty qty, OwnerId owner = 0,
             SelfTrade self_trade = SelfTrade::CancelIncoming) {
    if (qty == 0) return Reason::BadQuantity;
    if (price <= 0 || price >= kMaxPrice) return Reason::BadPrice;
    if (free_ == kNil) grow();
    std::uint32_t idx = free_;
    if (!ids_.insert(id, idx)) return Reason::DuplicateId;
    free_ = pool_[idx].next;

    Order& o = pool_[idx];
    o = Order{id, price, qty, side, self_trade, owner, kNil, kNil};
    Level& lv = level_for(side, price);
    if (lv.tail == kNil) {
      lv.head = lv.tail = idx;
    } else {
      pool_[lv.tail].next = idx;
      o.prev = lv.tail;
      lv.tail = idx;
    }
    lv.total += qty;
    lv.count += 1;
    return Reason::None;
  }

  // Take `qty` off an order (a partial cancel or an execution). Removes it at zero.
  Reason reduce(OrderId id, Qty qty) {
    std::uint32_t idx = ids_.find(id);
    if (idx == IdMap::kMissing) return Reason::UnknownOrder;
    Order& o = pool_[idx];
    if (qty >= o.qty) return remove_index(idx);
    o.qty -= qty;
    find_level(o.side, o.price)->total -= qty;
    return Reason::None;
  }

  Reason remove(OrderId id) {
    std::uint32_t idx = ids_.find(id);
    if (idx == IdMap::kMissing) return Reason::UnknownOrder;
    return remove_index(idx);
  }

  // ---- for the matching engine ------------------------------------------------------

  // Oldest order at the best price on `s`; kNil if that side is empty.
  std::uint32_t front(Side s) const {
    const auto& v = levels(s);
    return v.empty() ? kNil : v.back().head;
  }

  // Fill `qty` of a resting order (must be <= its quantity), removing it if emptied.
  void fill(std::uint32_t idx, Qty qty) {
    Order& o = pool_[idx];
    if (qty >= o.qty) {
      remove_index(idx);
    } else {
      o.qty -= qty;
      Level& top = levels(o.side).back();  // fills only ever happen at the top
      top.total -= qty;
    }
  }

  // Quantity available on `s` at prices at least as good as `limit` for a taker.
  std::uint64_t available(Side s, Price limit, std::uint64_t stop_at) const {
    std::uint64_t sum = 0;
    const auto& v = levels(s);
    for (auto it = v.rbegin(); it != v.rend() && sum < stop_at; ++it) {
      bool ok = s == Side::Sell ? it->price <= limit : it->price >= limit;
      if (!ok) break;
      sum += it->total;
    }
    return sum;
  }

  // The same for a taker that may not trade with its own orders: they are skipped
  // (CancelResting) or end the walk (CancelIncoming), so this looks at every order.
  std::uint64_t available_to(OwnerId owner, SelfTrade policy, Side s, Price limit, std::uint64_t stop_at) const {
    std::uint64_t sum = 0;
    const auto& v = levels(s);
    for (auto it = v.rbegin(); it != v.rend() && sum < stop_at; ++it) {
      bool ok = s == Side::Sell ? it->price <= limit : it->price >= limit;
      if (!ok) break;
      for (std::uint32_t i = it->head; i != kNil && sum < stop_at; i = pool_[i].next) {
        if (pool_[i].owner != owner) {
          sum += pool_[i].qty;
        } else if (policy == SelfTrade::CancelIncoming) {
          return sum;
        }
      }
    }
    return sum;
  }

 private:
  std::vector<Level>& levels(Side s) { return s == Side::Buy ? bids_ : asks_; }
  const std::vector<Level>& levels(Side s) const { return s == Side::Buy ? bids_ : asks_; }

  // Bids are sorted ascending and asks descending, so the best price is always at the
  // back. `worse(a, b)`: a sits deeper in the book than b.
  static bool worse(Side s, Price a, Price b) { return s == Side::Buy ? a < b : a > b; }

  Level* find_level(Side side, Price price) {
    auto& v = levels(side);
    // most traffic is at or near the top, so look there first
    if (!v.empty() && v.back().price == price) return &v.back();
    auto it = std::lower_bound(v.begin(), v.end(), price,
                               [side](const Level& l, Price p) { return worse(side, l.price, p); });
    return it != v.end() && it->price == price ? &*it : nullptr;
  }

  Level& level_for(Side side, Price price) {
    auto& v = levels(side);
    if (!v.empty() && v.back().price == price) return v.back();
    auto it = std::lower_bound(v.begin(), v.end(), price,
                               [side](const Level& l, Price p) { return worse(side, l.price, p); });
    if (it != v.end() && it->price == price) return *it;
    return *v.insert(it, Level{price, 0, 0, kNil, kNil});
  }

  Reason remove_index(std::uint32_t idx) {
    Order& o = pool_[idx];
    auto& v = levels(o.side);
    Level* lv = find_level(o.side, o.price);
    if (o.prev != kNil) pool_[o.prev].next = o.next; else lv->head = o.next;
    if (o.next != kNil) pool_[o.next].prev = o.prev; else lv->tail = o.prev;
    lv->total -= o.qty;
    lv->count -= 1;
    if (lv->count == 0) v.erase(v.begin() + (lv - v.data()));
    ids_.erase(o.id);
    o.next = free_;
    free_ = idx;
    return Reason::None;
  }

  // Double the pool. Orders refer to each other by index, so nothing is invalidated;
  // size the book up front if this must never happen on a hot path.
  void grow() {
    std::size_t old = pool_.size();
    std::size_t cap = old ? old * 2 : 64;
    pool_.resize(cap);
    for (std::size_t i = old; i < cap; ++i) {
      pool_[i].next = i + 1 < cap ? static_cast<std::uint32_t>(i + 1) : kNil;
    }
    free_ = static_cast<std::uint32_t>(old);
  }

  std::vector<Order> pool_;
  std::uint32_t free_ = kNil;
  IdMap ids_;
  std::vector<Level> bids_;
  std::vector<Level> asks_;
};

}  // namespace tickforge
