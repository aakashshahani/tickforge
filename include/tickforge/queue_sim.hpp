#pragma once
// Simulated resting orders on top of a replayed price-level book.
//
// The hard part of backtesting a passive strategy is knowing when you would have been
// filled. A public level2 feed shows the total size at each price, not the orders in it,
// so when we "join" a level we can't see our place in line; we only know how much was
// there before us. This tracks that amount ("ahead") per order and shrinks it as the
// feed shows trades and cancels at our price. Three ways of doing that:
//
//   Naive       any trade at our price fills us completely. This is what you get from a
//               backtest that only looks at prices, and it is far too optimistic.
//   RiskAverse  trades eat the queue ahead of us; cancels are assumed to come from behind
//               us, so ahead only drops when the level shrinks below it.
//   ProRata     cancels are spread evenly through the queue, so a level that loses 10% of
//               its size to cancels also loses 10% of the size ahead of us.
//
// Orders and cancels take effect after a fixed latency, orders are post-only (rejected if
// they would cross when they arrive), and our own size never changes the replayed market.
#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

#include "level_book.hpp"

namespace tickforge::sim {

enum class QueueModel { Naive, RiskAverse, ProRata };

struct Fill {
  std::uint64_t order;
  Side side;
  Price price;
  Size size;
  std::int64_t t;
  bool swept;  // the market traded through our price, rather than reaching us in the queue
};

struct SimOrder {
  std::uint64_t id;
  Side side;
  Price price;
  Size qty;  // still open
  Size ahead = 0;  // public size in front of us
  Size drain = 0;  // traded size at our level the book hasn't removed yet (ProRata)
  std::int64_t active_at;  // when it reaches the exchange
  std::int64_t cancel_at = std::numeric_limits<std::int64_t>::max();
  bool active = false;
};

class Exchange {
 public:
  Exchange(const LevelBook& book, QueueModel model, std::int64_t latency_ms)
      : book_(book), model_(model), latency_(latency_ms) {}

  std::uint64_t submit(Side side, Price price, Size qty, std::int64_t now) {
    orders_.push_back(SimOrder{next_id_, side, price, qty, 0, 0, now + latency_});
    return next_id_++;
  }

  void cancel(std::uint64_t id, std::int64_t now) {
    for (auto& o : orders_) {
      if (o.id == id) o.cancel_at = std::min(o.cancel_at, now + latency_);
    }
  }

  /// Advance the clock: orders and cancels whose latency has passed take effect.
  void on_time(std::int64_t now) {
    for (auto& o : orders_) {
      if (o.active || now < o.active_at) continue;
      const bool crosses = o.side == Side::Buy ? book_.has_ask() && o.price >= book_.best_ask()
                                               : book_.has_bid() && o.price <= book_.best_bid();
      if (crosses) {
        ++rejected;
        o.qty = 0;  // post-only: would have taken liquidity
        continue;
      }
      o.active = true;
      o.ahead = book_.size_at(o.side, o.price);  // we join the back of the line
    }
    std::erase_if(orders_, [now](const SimOrder& o) { return o.qty == 0 || now >= o.cancel_at; });
  }

  /// Call before the book applies `new_size` at (side, price).
  void before_level(Side side, Price price, Size new_size) {
    if (model_ == QueueModel::Naive) return;
    for (auto& o : orders_) {
      if (!o.active || o.side != side || o.price != price) continue;
      if (model_ == QueueModel::ProRata) {
        const Size old = book_.size_at(side, price);
        Size dec = old - new_size;
        if (dec > 0) {
          const Size traded = std::min(dec, o.drain);  // this part already counted as trades
          o.drain -= traded;
          dec -= traded;
          if (dec > 0 && old > 0) {
            o.ahead -= static_cast<Size>(static_cast<double>(dec) / static_cast<double>(old) *
                                         static_cast<double>(o.ahead));
          }
        }
      }
      o.ahead = std::clamp<Size>(o.ahead, 0, new_size);
    }
  }

  /// A trade printed against a resting public order on side `maker`.
  void on_trade(Price price, Size size, Side maker, std::int64_t now) {
    for (auto& o : orders_) {
      if (!o.active || o.qty == 0 || o.side != maker) continue;
      // a trade beyond our price means the aggressor swept through our level
      const bool through = maker == Side::Buy ? price < o.price : price > o.price;
      if (through) {
        fill(o, o.qty, now, true);
        continue;
      }
      if (price != o.price) continue;
      if (model_ == QueueModel::Naive) {
        fill(o, o.qty, now, false);
        continue;
      }
      o.drain += size;
      if (o.ahead >= size) {
        o.ahead -= size;
      } else {
        const Size reach = size - o.ahead;
        o.ahead = 0;
        fill(o, std::min(o.qty, reach), now, false);
      }
    }
  }

  const std::vector<SimOrder>& orders() const { return orders_; }
  std::vector<Fill> fills;  // appended as they happen; the caller drains it
  std::uint64_t rejected = 0;

 private:
  const LevelBook& book_;
  QueueModel model_;
  std::int64_t latency_;
  std::uint64_t next_id_ = 1;
  std::vector<SimOrder> orders_;

  void fill(SimOrder& o, Size qty, std::int64_t now, bool swept) {
    if (qty <= 0) return;
    o.qty -= qty;
    fills.push_back(Fill{o.id, o.side, o.price, qty, now, swept});
  }
};

}  // namespace tickforge::sim
