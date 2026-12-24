// One instrument's resting orders: price levels in a flat array, a FIFO queue in each.
//
// The book only stores and links orders. Deciding who trades is the engine's job.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "cx/order_pool.hpp"
#include "cx/price_bitmap.hpp"
#include "cx/types.hpp"

namespace cx {

struct Level {
  Slot head = kNil;  // oldest order, first to trade
  Slot tail = kNil;
  std::uint64_t visible = 0;
  std::uint64_t hidden = 0;
  std::uint32_t count = 0;

  std::uint64_t total() const { return visible + hidden; }
};

class OrderBook {
 public:
  OrderBook() : bids_(kNumTicks), asks_(kNumTicks) {}

  const Level& level(Side side, Price p) const { return levels(side)[static_cast<std::size_t>(p)]; }
  const PriceBitmap& prices(Side side) const { return side == Side::Buy ? bid_map_ : ask_map_; }

  // Highest bid or lowest ask, or kNoPrice.
  Price best(Side side) const { return side == Side::Buy ? bid_map_.highest() : ask_map_.lowest(); }

  // The next price a taker would reach after p, moving away from the best.
  Price next_worse(Side side, Price p) const {
    return side == Side::Buy ? bid_map_.next_below(p) : ask_map_.next_above(p);
  }

  // Would an order on `side` at `limit` trade against a resting price p?
  static bool crosses(Side side, Price limit, Price p) {
    return side == Side::Buy ? limit >= p : limit <= p;
  }

  void push_back(OrderPool& pool, Slot s) {
    Order& o = pool[s];
    Level& lvl = level(o);
    o.prev = lvl.tail;
    o.next = kNil;
    if (lvl.tail == kNil) {
      lvl.head = s;
      prices(o.side).set(o.price);
    } else {
      pool[lvl.tail].next = s;
    }
    lvl.tail = s;
    lvl.visible += o.visible;
    lvl.hidden += o.hidden;
    ++lvl.count;
  }

  void unlink(OrderPool& pool, Slot s) {
    Order& o = pool[s];
    Level& lvl = level(o);
    (o.prev == kNil ? lvl.head : pool[o.prev].next) = o.next;
    (o.next == kNil ? lvl.tail : pool[o.next].prev) = o.prev;
    lvl.visible -= o.visible;
    lvl.hidden -= o.hidden;
    if (--lvl.count == 0) prices(o.side).clear(o.price);
  }

  // Shrink an order without moving it in the queue.
  void reduce(Order& o, Qty visible, Qty hidden) {
    Level& lvl = level(o);
    o.visible -= visible;
    o.hidden -= hidden;
    lvl.visible -= visible;
    lvl.hidden -= hidden;
  }

  Phase phase = Phase::Auction;
  Price last_trade = kNoPrice;

 private:
  std::vector<Level>& levels(Side side) { return side == Side::Buy ? bids_ : asks_; }
  const std::vector<Level>& levels(Side side) const { return side == Side::Buy ? bids_ : asks_; }
  Level& level(const Order& o) { return levels(o.side)[static_cast<std::size_t>(o.price)]; }
  PriceBitmap& prices(Side side) { return side == Side::Buy ? bid_map_ : ask_map_; }

  std::vector<Level> bids_, asks_;
  PriceBitmap bid_map_, ask_map_;
};

}  // namespace cx
