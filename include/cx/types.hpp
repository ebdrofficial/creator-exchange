// Vocabulary shared by every component: units, ids, and the two plain structs
// that flow through the system. Commands go in, Events come out.
#pragma once

#include <cstdint>
#include <type_traits>

namespace cx {

// A price is a tick index. One tick is 1p per 1,000 views (CPM), so 1250 = £12.50 CPM.
using Price = std::int32_t;
// A quantity is a number of lots. One lot is 100 guaranteed views.
using Qty = std::uint32_t;
// price * lots, i.e. tenths of a penny. Integer, so balances never drift.
using Money = std::int64_t;

using OrderId = std::uint64_t;  // generation << 32 | pool slot, see order_pool.hpp
using ParticipantId = std::uint32_t;
using InstrumentId = std::uint16_t;

inline constexpr Price kNumTicks = 4096;  // valid prices are 1..4095, up to £40.95 CPM
inline constexpr Price kNoPrice = -1;

enum class Side : std::uint8_t { Buy, Sell };
constexpr Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

enum class OrderType : std::uint8_t {
  Limit,     // rest whatever does not match
  PostOnly,  // rest, or be rejected if it would match immediately
  Ioc,       // immediate-or-cancel: match what you can, cancel the rest
  Fok,       // fill-or-kill: match everything now, or reject
  Market,    // IOC with a protection price set by the engine
};

// Self-trade prevention: what to cancel when an order meets one from the same participant.
enum class Stp : std::uint8_t { CancelResting, CancelIncoming };

enum class Phase : std::uint8_t {
  Auction,     // orders collect without matching
  Continuous,  // orders match on arrival; entering this phase uncrosses the auction
  Halted,      // cancels only
};

enum class CommandType : std::uint8_t {
  New,
  Cancel,
  Replace,
  CancelAll,  // every open order of one participant (used on disconnect)
  SetPhase,
  DepositCash,  // fund a brand's budget
  DepositLots,  // credit a creator with views they can deliver
};

// Everything that can change engine state. This is also exactly what the journal stores.
struct Command {
  std::uint64_t token = 0;  // chosen by the client and echoed on every report
  OrderId order = 0;        // Cancel, Replace
  std::int64_t amount = 0;  // DepositCash, DepositLots
  Price price = 0;
  Qty qty = 0;
  Qty peak = 0;  // iceberg display size; 0 shows the whole order
  ParticipantId participant = 0;
  InstrumentId instrument = 0;
  CommandType type = CommandType::New;
  Side side = Side::Buy;
  OrderType order_type = OrderType::Limit;
  Stp stp = Stp::CancelResting;
  Phase phase = Phase::Auction;
  std::uint8_t reserved = 0;
};
static_assert(sizeof(Command) == 48 && std::is_trivially_copyable_v<Command>);

enum class EventType : std::uint8_t {
  Accepted,
  Rejected,
  Rested,  // order (or an iceberg's next slice) joined the back of a price level
  Trade,
  Reduced,  // size cut in place, queue position kept
  Removed,
  PhaseChanged,
  Deposited,
};

enum class Reason : std::uint8_t {
  None,
  // Rejections
  UnknownInstrument,
  UnknownParticipant,
  UnknownOrder,
  BadPrice,
  BadQuantity,
  BadPhase,
  InsufficientFunds,
  InsufficientLots,
  WouldCross,
  NotFillable,
  NoLiquidity,
  EngineFull,
  // Removals
  Requested,
  Replaced,
  Unfilled,  // remainder of an IOC or market order
  SelfTrade,
};

struct Event {
  OrderId order = 0;   // the subject; the resting order in a trade
  OrderId contra = 0;  // Trade: the other order. Accepted: the order it replaced, if any
  std::uint64_t token = 0;
  std::uint64_t contra_token = 0;
  Price price = 0;
  Qty qty = 0;
  Qty leaves = 0;  // still open on `order`, hidden quantity included
  Qty contra_leaves = 0;
  ParticipantId owner = 0;
  ParticipantId contra_owner = 0;
  InstrumentId instrument = 0;
  EventType type = EventType::Accepted;
  Side side = Side::Buy;  // side of `order`
  Reason reason = Reason::None;
  Phase phase = Phase::Continuous;  // the phase in which this happened
  bool was_resting = false;         // Removed: the order was visible in the book
  std::uint8_t reserved = 0;
};
static_assert(sizeof(Event) == 64 && std::is_trivially_copyable_v<Event>);

}  // namespace cx
