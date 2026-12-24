// Fixed-size storage for orders, allocated once at start-up.
//
// Orders refer to each other by 32-bit slot index instead of pointer. An OrderId is
// a "generational handle": the slot in the low half and a counter in the high half
// that goes up each time the slot is freed. Looking an order up is therefore an
// array access plus one comparison, with no hash map, and a stale id can never
// reach whichever order reused the slot.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "cx/types.hpp"

namespace cx {

using Slot = std::uint32_t;
inline constexpr Slot kNil = ~Slot{0};

struct alignas(64) Order {
  std::uint64_t token = 0;
  Slot prev = kNil;        // neighbours in the same price level, oldest first
  Slot next = kNil;        // also links the free list
  Slot owner_prev = kNil;  // neighbours among the same participant's open orders
  Slot owner_next = kNil;
  std::uint32_t generation = 1;
  Price price = 0;
  Qty visible = 0;
  Qty hidden = 0;
  Qty peak = 0;
  ParticipantId owner = 0;
  InstrumentId instrument = 0;
  Side side = Side::Buy;
  Stp stp = Stp::CancelResting;
  bool post_only = false;
  bool live = false;

  Qty open() const { return visible + hidden; }
};
static_assert(sizeof(Order) == 64);  // one cache line per order

class OrderPool {
 public:
  explicit OrderPool(std::uint32_t capacity) : orders_(capacity) {
    for (Slot s = 0; s < capacity; ++s) orders_[s].next = s + 1 < capacity ? s + 1 : kNil;
    free_ = capacity > 0 ? 0 : kNil;
  }

  Order& operator[](Slot s) { return orders_[s]; }
  const Order& operator[](Slot s) const { return orders_[s]; }

  bool full() const { return free_ == kNil; }
  std::uint32_t live_count() const { return live_; }
  std::size_t capacity() const { return orders_.size(); }

  // Precondition: !full(). The most recently freed slot is reused first, as it is
  // the one most likely to still be in cache.
  Slot allocate() {
    const Slot s = free_;
    free_ = orders_[s].next;
    orders_[s].live = true;
    ++live_;
    return s;
  }

  void release(Slot s) {
    Order& o = orders_[s];
    o.live = false;
    ++o.generation;
    o.next = free_;
    free_ = s;
    --live_;
  }

  OrderId id(Slot s) const { return OrderId{orders_[s].generation} << 32 | s; }

  // kNil if the id was never issued or its order has gone.
  Slot find(OrderId id) const {
    const auto s = static_cast<Slot>(id);
    if (s >= orders_.size()) return kNil;
    const Order& o = orders_[s];
    return o.live && o.generation == static_cast<std::uint32_t>(id >> 32) ? s : kNil;
  }

 private:
  std::vector<Order> orders_;
  Slot free_ = kNil;
  std::uint32_t live_ = 0;
};

}  // namespace cx
