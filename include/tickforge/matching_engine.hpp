// Price-time priority matching for one instrument.
//
// Incoming orders trade against the opposite side best price first, oldest order first
// within a price, always at the resting order's price. Whatever is left rests (Day),
// or is cancelled (IOC and market orders). FOK orders check up front that they can fill
// completely and otherwise do nothing at all.
//
// An order with an owner never trades with another order of that owner: when it meets one,
// either what is left of it is cancelled or the resting order is, as it asks. The incoming
// order's choice counts, as on real venues.
//
// Events go to a Listener passed as a template parameter rather than through virtual
// calls; the engine is meant to sit on a hot path where those add up.
//
// A Listener provides:
//   void on_accept(OrderId, Side, Price, Qty)          order rests on the book
//   void on_trade(OrderId maker, OrderId taker, Side taker_side, Price, Qty)
//   void on_cancel(OrderId, Qty remaining, Reason)      removed without filling (fully)
//   void on_reject(OrderId, Reason)                     never entered the book
// and, if it wants to know about orders shrunk in place by modify():
//   void on_reduce(OrderId, Qty by, Qty left)           optional
#pragma once

#include "order_book.hpp"
#include "types.hpp"

namespace tickforge {

struct NewOrder {
  OrderId id;
  Side side;
  Price price;  // ignored for market orders
  Qty qty;
  TimeInForce tif = TimeInForce::Day;
  bool market = false;
  OwnerId owner = 0;  // 0: no self-trade prevention
  SelfTrade self_trade = SelfTrade::CancelIncoming;
};

template <class Listener>
class MatchingEngine {
 public:
  explicit MatchingEngine(Listener& listener, std::size_t max_orders = 1 << 20)
      : book_(max_orders), out_(listener) {}

  const OrderBook& book() const { return book_; }

  void submit(const NewOrder& in) {
    if (in.qty == 0) return out_.on_reject(in.id, Reason::BadQuantity);
    if (!in.market && (in.price <= 0 || in.price >= kMaxPrice)) {
      return out_.on_reject(in.id, Reason::BadPrice);
    }
    if (book_.find(in.id)) return out_.on_reject(in.id, Reason::DuplicateId);

    // a market order is a limit order that will take any price and never rests
    const Price limit = in.market ? (in.side == Side::Buy ? kMaxPrice - 1 : 1) : in.price;
    const TimeInForce tif = in.market ? TimeInForce::IOC : in.tif;
    const Side contra = opposite(in.side);

    if (tif == TimeInForce::FOK &&
        (in.owner ? book_.available_to(in.owner, in.self_trade, contra, limit, in.qty)
                  : book_.available(contra, limit, in.qty)) < in.qty) {
      return out_.on_cancel(in.id, in.qty, Reason::CannotFillInFull);
    }

    Qty left = in.qty;
    while (left > 0) {
      std::uint32_t idx = book_.front(contra);
      if (idx == kNil) break;
      const Order& maker = book_.order_at(idx);
      bool crosses = in.side == Side::Buy ? maker.price <= limit : maker.price >= limit;
      if (!crosses) break;
      if (in.owner && maker.owner == in.owner) {
        if (in.self_trade == SelfTrade::CancelIncoming) return out_.on_cancel(in.id, left, Reason::SelfTrade);
        const OrderId own = maker.id;
        const Qty own_qty = maker.qty;
        book_.remove(own);
        out_.on_cancel(own, own_qty, Reason::SelfTrade);
        continue;
      }
      Qty q = left < maker.qty ? left : maker.qty;
      // read what we need before fill() possibly recycles the slot
      const OrderId maker_id = maker.id;
      const Price px = maker.price;
      book_.fill(idx, q);
      left -= q;
      out_.on_trade(maker_id, in.id, in.side, px, q);
    }

    if (left == 0) return;
    if (tif != TimeInForce::Day) return out_.on_cancel(in.id, left, Reason::Unfilled);
    Reason r = book_.add(in.id, in.side, limit, left, in.owner, in.self_trade);
    if (r != Reason::None) return out_.on_reject(in.id, r);
    out_.on_accept(in.id, in.side, limit, left);
  }

  void cancel(OrderId id) {
    const Order* o = book_.find(id);
    if (!o) return out_.on_reject(id, Reason::UnknownOrder);
    Qty left = o->qty;
    book_.remove(id);
    out_.on_cancel(id, left, Reason::Cancelled);
  }

  // Shrinking an order in place keeps its place in the queue. Any other change (a new
  // price, or more quantity) is a cancel and a fresh order, which goes to the back and
  // may trade immediately.
  void modify(OrderId id, Price new_price, Qty new_qty) {
    const Order* o = book_.find(id);
    if (!o) return out_.on_reject(id, Reason::UnknownOrder);
    if (new_qty == 0) return cancel(id);
    // check the new price before touching the book: a rejected modify leaves the
    // original order resting where it was
    if (new_price <= 0 || new_price >= kMaxPrice) return out_.on_reject(id, Reason::BadPrice);
    if (new_price == o->price && new_qty <= o->qty) {
      const Qty by = o->qty - new_qty;
      if (by == 0) return;
      book_.reduce(id, by);
      if constexpr (requires { out_.on_reduce(id, by, new_qty); }) out_.on_reduce(id, by, new_qty);
      return;
    }
    const NewOrder fresh{id, o->side, new_price, new_qty, TimeInForce::Day, false, o->owner, o->self_trade};
    book_.remove(id);
    submit(fresh);
  }

 private:
  OrderBook book_;
  Listener& out_;
};

}  // namespace tickforge
