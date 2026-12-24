// The matching engine: a deterministic state machine.
//
//     apply(Command) -> new state + a list of Events
//
// It is single-threaded, never reads a clock or a random number, and allocates no
// memory after construction. The same commands always give the same events, which is
// what makes crash recovery (replay the journal) and differential testing possible.
//
// Events go to a "sink", any callable taking `const Event&`. It is a template
// parameter so the compiler can inline it; a virtual call per event would not be.
#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

#include "cx/ledger.hpp"
#include "cx/order_book.hpp"
#include "cx/order_pool.hpp"
#include "cx/types.hpp"

namespace cx {

struct EngineConfig {
  std::uint32_t instruments = 1;
  std::uint32_t participants = 64;
  std::uint32_t max_open_orders = 1u << 16;
  Qty max_order_qty = 1'000'000;
  Price market_collar = 200;  // a market order trades at most £2 CPM past the best price

  bool operator==(const EngineConfig&) const = default;
};

template <class S>
concept EventSink = std::invocable<S&, const Event&>;

struct AuctionResult {
  Price price = kNoPrice;
  std::uint64_t volume = 0;
};

class Engine {
 public:
  explicit Engine(const EngineConfig& config)
      : config_(config),
        pool_(config.max_open_orders),
        books_(config.instruments),
        ledger_(config.participants, config.instruments),
        owner_head_(config.participants, kNil),
        cumulative_buys_(static_cast<std::size_t>(kNumTicks) + 1) {}

  template <EventSink Sink>
  void apply(const Command& c, Sink&& sink) {
    switch (c.type) {
      case CommandType::New: return submit(c, sink);
      case CommandType::Cancel: return cancel(c, sink);
      case CommandType::Replace: return replace(c, sink);
      case CommandType::CancelAll: return cancel_all(c, sink);
      case CommandType::SetPhase: return set_phase(c, sink);
      case CommandType::DepositCash:
      case CommandType::DepositLots: return deposit(c, sink);
    }
  }

  const EngineConfig& config() const { return config_; }
  const OrderBook& book(InstrumentId i) const { return books_[i]; }
  const OrderPool& orders() const { return pool_; }
  const Ledger& ledger() const { return ledger_; }

  // The price an auction would clear at if it ended now.
  AuctionResult indicative_auction(InstrumentId i) const;

  // Fingerprint of all orders and balances: equal states have equal hashes.
  std::uint64_t state_hash() const;

  // Recomputes every derived value the slow way. Describes the first mismatch found.
  std::optional<std::string> find_corruption() const;

 private:
  // --- Commands ---------------------------------------------------------------

  template <class Sink>
  void submit(const Command& c, Sink& sink) {
    if (c.instrument >= books_.size()) return reject(c, Reason::UnknownInstrument, sink);
    if (c.participant >= ledger_.participants()) return reject(c, Reason::UnknownParticipant, sink);
    OrderBook& book = books_[c.instrument];

    if (book.phase == Phase::Halted) return reject(c, Reason::BadPhase, sink);
    const bool may_rest = c.order_type == OrderType::Limit || c.order_type == OrderType::PostOnly;
    if (book.phase == Phase::Auction && c.order_type != OrderType::Limit) {
      return reject(c, Reason::BadPhase, sink);
    }
    if (c.qty == 0 || c.qty > config_.max_order_qty) return reject(c, Reason::BadQuantity, sink);
    if (c.peak > c.qty || (c.peak > 0 && !may_rest)) return reject(c, Reason::BadQuantity, sink);

    Price limit = c.price;
    if (c.order_type == OrderType::Market) {
      const Price touch = book.best(opposite(c.side));
      if (touch == kNoPrice) return reject(c, Reason::NoLiquidity, sink);
      const Price collar = c.side == Side::Buy ? config_.market_collar : -config_.market_collar;
      limit = std::clamp(touch + collar, 1, kNumTicks - 1);
    }
    if (!valid_price(limit)) return reject(c, Reason::BadPrice, sink);

    if (ledger_.backing(c.participant, c.instrument, c.side).available() <
        Ledger::requirement(c.side, limit, c.qty)) {
      return reject(c, short_of(c.side), sink);
    }
    if (c.order_type == OrderType::PostOnly && would_trade(book, c.side, limit)) {
      return reject(c, Reason::WouldCross, sink);
    }
    if (c.order_type == OrderType::Fok && !fillable(book, c, limit)) {
      return reject(c, Reason::NotFillable, sink);
    }
    if (pool_.full()) return reject(c, Reason::EngineFull, sink);

    const Slot s = pool_.allocate();
    Order& o = pool_[s];
    o.token = c.token;
    o.price = limit;
    o.visible = c.qty;
    o.hidden = 0;
    o.peak = c.peak;
    o.owner = c.participant;
    o.instrument = c.instrument;
    o.side = c.side;
    o.stp = c.stp;
    o.post_only = c.order_type == OrderType::PostOnly;
    enter(book, s, may_rest, /*replaces=*/0, sink);
  }

  template <class Sink>
  void cancel(const Command& c, Sink& sink) {
    const Slot s = find_owned(c);
    if (s == kNil) return reject(c, Reason::UnknownOrder, sink);
    remove(books_[pool_[s].instrument], s, Reason::Requested, sink);
  }

  // Change price and/or remaining quantity. Cutting size at the same price keeps the
  // order's place in the queue. Anything else would jump ahead of orders that were
  // there first, so it is treated as a new order at the back.
  template <class Sink>
  void replace(const Command& c, Sink& sink) {
    const Slot s = find_owned(c);
    if (s == kNil) return reject(c, Reason::UnknownOrder, sink);
    Order& o = pool_[s];
    OrderBook& book = books_[o.instrument];
    if (c.qty == 0 || c.qty > config_.max_order_qty) return reject(c, Reason::BadQuantity, sink);
    if (!valid_price(c.price)) return reject(c, Reason::BadPrice, sink);

    if (c.price == o.price && c.qty <= o.open()) {
      const Qty cut = o.open() - c.qty;
      const Qty from_hidden = std::min(cut, o.hidden);
      const Qty from_visible = cut - from_hidden;
      book.reduce(o, from_visible, from_hidden);
      ledger_.unreserve(o.owner, o.instrument, o.side, o.price, cut);
      Event e = describe(s, EventType::Reduced);
      e.qty = from_visible;
      sink(e);
      return;
    }

    // Every check happens before the old order is touched, so a rejected replace
    // leaves it exactly where it was.
    if (book.phase == Phase::Halted) return reject(c, Reason::BadPhase, sink);
    const std::int64_t available = ledger_.backing(o.owner, o.instrument, o.side).available() +
                                   Ledger::requirement(o.side, o.price, o.open());
    if (available < Ledger::requirement(o.side, c.price, c.qty)) {
      return reject(c, short_of(o.side), sink);
    }
    if (o.post_only && book.phase == Phase::Continuous && would_trade(book, o.side, c.price)) {
      return reject(c, Reason::WouldCross, sink);
    }

    const Order old = o;
    const OrderId old_id = pool_.id(s);
    remove(book, s, Reason::Replaced, sink);
    const Slot fresh = pool_.allocate();
    Order& n = pool_[fresh];
    n.token = c.token;
    n.price = c.price;
    n.visible = c.qty;
    n.hidden = 0;
    n.peak = std::min(old.peak, c.qty);
    n.owner = old.owner;
    n.instrument = old.instrument;
    n.side = old.side;
    n.stp = old.stp;
    n.post_only = old.post_only;
    enter(book, fresh, /*may_rest=*/true, old_id, sink);
  }

  template <class Sink>
  void cancel_all(const Command& c, Sink& sink) {
    if (c.participant >= ledger_.participants()) return reject(c, Reason::UnknownParticipant, sink);
    while (owner_head_[c.participant] != kNil) {
      const Slot s = owner_head_[c.participant];
      remove(books_[pool_[s].instrument], s, Reason::Requested, sink);
    }
  }

  template <class Sink>
  void set_phase(const Command& c, Sink& sink) {
    if (c.instrument >= books_.size()) return reject(c, Reason::UnknownInstrument, sink);
    OrderBook& book = books_[c.instrument];
    AuctionResult result;
    if (c.phase == Phase::Continuous) result = uncross(book, c.instrument, sink);
    book.phase = c.phase;
    Event e;
    e.type = EventType::PhaseChanged;
    e.instrument = c.instrument;
    e.phase = c.phase;
    e.price = result.price;
    e.qty = static_cast<Qty>(std::min<std::uint64_t>(result.volume, ~Qty{0}));
    sink(e);
  }

  template <class Sink>
  void deposit(const Command& c, Sink& sink) {
    if (c.participant >= ledger_.participants()) return reject(c, Reason::UnknownParticipant, sink);
    const bool is_cash = c.type == CommandType::DepositCash;
    if (!is_cash && c.instrument >= books_.size()) {
      return reject(c, Reason::UnknownInstrument, sink);
    }
    Balance& b = is_cash ? ledger_.cash(c.participant) : ledger_.lots(c.participant, c.instrument);
    constexpr std::int64_t kMaxBalance = 1'000'000'000'000'000;
    if (c.amount <= 0 || c.amount > kMaxBalance - b.total) {
      return reject(c, Reason::BadQuantity, sink);
    }
    b.total += c.amount;
    Event e;
    e.type = EventType::Deposited;
    e.owner = c.participant;
    e.token = c.token;
    e.instrument = c.instrument;
    sink(e);
  }

  // --- Matching ---------------------------------------------------------------

  // A new order has passed every check and sits in the pool: match it, then rest or
  // cancel what is left.
  template <class Sink>
  void enter(OrderBook& book, Slot s, bool may_rest, OrderId replaces, Sink& sink) {
    Order& o = pool_[s];
    ledger_.reserve(o.owner, o.instrument, o.side, o.price, o.visible);
    Event accepted = describe(s, EventType::Accepted);
    accepted.contra = replaces;
    sink(accepted);

    Reason leftover = may_rest ? Reason::None : Reason::Unfilled;
    if (book.phase == Phase::Continuous && match(book, s, sink)) leftover = Reason::SelfTrade;

    if (o.open() == 0) {
      pool_.release(s);
    } else if (leftover != Reason::None) {
      retire(s, leftover, /*was_resting=*/false, sink);
    } else {
      if (o.peak > 0 && o.peak < o.visible) {
        o.hidden = o.visible - o.peak;
        o.visible = o.peak;
      }
      link_owner(s);
      book.push_back(pool_, s);
      sink(describe(s, EventType::Rested));
    }
  }

  // Price-time priority: best price first, oldest order first within a price, and the
  // trade happens at the resting order's price. Returns true if self-trade prevention
  // says the rest of the incoming order must be cancelled.
  template <class Sink>
  bool match(OrderBook& book, Slot taker_slot, Sink& sink) {
    Order& taker = pool_[taker_slot];
    const Side other = opposite(taker.side);
    while (taker.visible > 0) {
      const Price p = book.best(other);
      if (p == kNoPrice || !OrderBook::crosses(taker.side, taker.price, p)) break;
      const Slot maker_slot = book.level(other, p).head;
      Order& maker = pool_[maker_slot];

      if (maker.owner == taker.owner) {
        if (taker.stp == Stp::CancelIncoming) return true;
        remove(book, maker_slot, Reason::SelfTrade, sink);
        continue;
      }

      const Qty qty = std::min(taker.visible, maker.visible);
      taker.visible -= qty;
      trade(book, maker_slot, taker_slot, p, qty, sink);
      refill_or_release(book, maker_slot, sink);
    }
    return false;
  }

  // Ends an auction. Everyone trades at the single price that maximises volume.
  template <class Sink>
  AuctionResult uncross(OrderBook& book, InstrumentId i, Sink& sink) {
    const AuctionResult result = indicative_auction(i);
    if (result.volume == 0) return {};
    while (true) {
      const Price bid = book.best(Side::Buy);
      const Price ask = book.best(Side::Sell);
      if (bid == kNoPrice || ask == kNoPrice || bid < result.price || ask > result.price) break;
      const Slot buy = book.level(Side::Buy, bid).head;
      const Slot sell = book.level(Side::Sell, ask).head;
      const Qty qty = std::min(pool_[buy].visible, pool_[sell].visible);
      book.reduce(pool_[sell], qty, 0);
      trade(book, buy, sell, result.price, qty, sink);
      refill_or_release(book, buy, sink);
      refill_or_release(book, sell, sink);
    }
    return result;
  }

  // Takes qty from the resting order `a`, settles, and reports. The caller has
  // already taken qty from `b`.
  template <class Sink>
  void trade(OrderBook& book, Slot a, Slot b, Price price, Qty qty, Sink& sink) {
    Order& x = pool_[a];
    const Order& y = pool_[b];
    book.reduce(x, qty, 0);
    book.last_trade = price;
    const Order& buy = x.side == Side::Buy ? x : y;
    const Order& sell = x.side == Side::Buy ? y : x;
    ledger_.settle(buy.owner, buy.price, sell.owner, x.instrument, price, qty);

    Event e = describe(a, EventType::Trade);
    e.price = price;
    e.qty = qty;
    e.contra = pool_.id(b);
    e.contra_token = y.token;
    e.contra_leaves = y.open();
    e.contra_owner = y.owner;
    sink(e);
  }

  // After a fill: an iceberg with hidden size shows its next slice at the back of the
  // queue; an order with nothing left goes away.
  template <class Sink>
  void refill_or_release(OrderBook& book, Slot s, Sink& sink) {
    Order& o = pool_[s];
    if (o.visible > 0) return;
    book.unlink(pool_, s);
    if (o.hidden == 0) {
      unlink_owner(s);
      pool_.release(s);
      return;
    }
    o.visible = std::min(o.peak, o.hidden);
    o.hidden -= o.visible;
    book.push_back(pool_, s);
    sink(describe(s, EventType::Rested));
  }

  bool would_trade(const OrderBook& book, Side side, Price limit) const {
    const Price touch = book.best(opposite(side));
    return touch != kNoPrice && OrderBook::crosses(side, limit, touch);
  }

  // Could a fill-or-kill order trade in full right now? Must agree exactly with what
  // match() would do, self-trade prevention included.
  bool fillable(const OrderBook& book, const Command& c, Price limit) const {
    const Side other = opposite(c.side);
    std::uint64_t found = 0;
    for (Price p = book.best(other); p != kNoPrice && OrderBook::crosses(c.side, limit, p);
         p = book.next_worse(other, p)) {
      std::uint64_t hidden = 0;
      for (Slot s = book.level(other, p).head; s != kNil; s = pool_[s].next) {
        const Order& o = pool_[s];
        if (o.owner == c.participant) {
          // match() would stop here. Hidden slices re-queue behind this order, so only
          // the visible quantity in front of it counts.
          if (c.stp == Stp::CancelIncoming) return found >= c.qty;
          continue;
        }
        found += o.visible;
        hidden += o.hidden;
        if (found >= c.qty) return true;
      }
      found += hidden;
      if (found >= c.qty) return true;
    }
    return false;
  }

  // --- Bookkeeping ------------------------------------------------------------

  template <class Sink>
  void remove(OrderBook& book, Slot s, Reason why, Sink& sink) {
    book.unlink(pool_, s);
    unlink_owner(s);
    retire(s, why, /*was_resting=*/true, sink);
  }

  template <class Sink>
  void retire(Slot s, Reason why, bool was_resting, Sink& sink) {
    const Order& o = pool_[s];
    ledger_.unreserve(o.owner, o.instrument, o.side, o.price, o.open());
    Event e = describe(s, EventType::Removed);
    e.qty = o.open();
    e.leaves = 0;
    e.reason = why;
    e.was_resting = was_resting;
    pool_.release(s);
    sink(e);
  }

  template <class Sink>
  void reject(const Command& c, Reason why, Sink& sink) {
    Event e;
    e.type = EventType::Rejected;
    e.order = c.order;
    e.token = c.token;
    e.owner = c.participant;
    e.instrument = c.instrument;
    e.side = c.side;
    e.price = c.price;
    e.qty = c.qty;
    e.reason = why;
    sink(e);
  }

  Event describe(Slot s, EventType type) const {
    const Order& o = pool_[s];
    Event e;
    e.type = type;
    e.order = pool_.id(s);
    e.token = o.token;
    e.price = o.price;
    e.qty = o.visible;
    e.leaves = o.open();
    e.owner = o.owner;
    e.instrument = o.instrument;
    e.side = o.side;
    e.phase = books_[o.instrument].phase;
    return e;
  }

  static bool valid_price(Price p) { return p >= 1 && p < kNumTicks; }
  static Reason short_of(Side side) {
    return side == Side::Buy ? Reason::InsufficientFunds : Reason::InsufficientLots;
  }

  // Someone else's order looks the same as a missing one, so ids cannot be probed.
  Slot find_owned(const Command& c) const {
    const Slot s = pool_.find(c.order);
    return s != kNil && pool_[s].owner == c.participant ? s : kNil;
  }

  void link_owner(Slot s) {
    Order& o = pool_[s];
    Slot& head = owner_head_[o.owner];
    o.owner_prev = kNil;
    o.owner_next = head;
    if (head != kNil) pool_[head].owner_prev = s;
    head = s;
  }

  void unlink_owner(Slot s) {
    const Order& o = pool_[s];
    (o.owner_prev == kNil ? owner_head_[o.owner] : pool_[o.owner_prev].owner_next) = o.owner_next;
    if (o.owner_next != kNil) pool_[o.owner_next].owner_prev = o.owner_prev;
  }

  EngineConfig config_;
  OrderPool pool_;
  std::vector<OrderBook> books_;
  Ledger ledger_;
  std::vector<Slot> owner_head_;  // each participant's open orders, newest first
  mutable std::vector<std::uint64_t> cumulative_buys_;  // scratch space for auctions
};

}  // namespace cx
