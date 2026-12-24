// Network message layouts.
//
// Every message is a fixed-size struct sent as raw little-endian bytes: decoding is a
// memcpy, and a TCP stream splits into messages by counting bytes. Bytes from the
// network are never trusted: to_command() checks every enum before the engine sees it.
#pragma once

#include <bit>
#include <cstdint>
#include <optional>

#include "cx/types.hpp"

namespace cx::wire {

static_assert(std::endian::native == std::endian::little, "messages are sent in host byte order");

// --- Order entry, TCP --------------------------------------------------------

enum class RequestType : std::uint8_t { Login, New, Cancel, Replace, CancelAll };

struct Request {
  RequestType type = RequestType::Login;
  Side side = Side::Buy;
  OrderType order_type = OrderType::Limit;
  Stp stp = Stp::CancelResting;
  InstrumentId instrument = 0;
  std::uint16_t reserved = 0;
  Price price = 0;
  Qty qty = 0;
  Qty peak = 0;
  ParticipantId participant = 0;  // Login only; afterwards the connection implies it
  OrderId order = 0;
  std::uint64_t token = 0;
};
static_assert(sizeof(Request) == 40);

enum class ReportType : std::uint8_t { LoggedIn, Accepted, Rejected, Filled, Reduced, Removed };

struct Report {
  ReportType type = ReportType::LoggedIn;
  Side side = Side::Buy;
  Reason reason = Reason::None;
  std::uint8_t reserved = 0;
  InstrumentId instrument = 0;
  std::uint16_t reserved2 = 0;
  Price price = 0;
  Qty qty = 0;
  Qty leaves = 0;
  std::uint32_t reserved3 = 0;
  OrderId order = 0;
  std::uint64_t token = 0;
};
static_assert(sizeof(Report) == 40);

// nullopt if any field holds a value that does not exist.
inline std::optional<Command> to_command(const Request& r, ParticipantId session_owner) {
  if (r.side > Side::Sell || r.order_type > OrderType::Market || r.stp > Stp::CancelIncoming) {
    return std::nullopt;
  }
  Command c;
  switch (r.type) {
    case RequestType::New: c.type = CommandType::New; break;
    case RequestType::Cancel: c.type = CommandType::Cancel; break;
    case RequestType::Replace: c.type = CommandType::Replace; break;
    case RequestType::CancelAll: c.type = CommandType::CancelAll; break;
    default: return std::nullopt;
  }
  c.token = r.token;
  c.order = r.order;
  c.price = r.price;
  c.qty = r.qty;
  c.peak = r.peak;
  c.participant = session_owner;
  c.instrument = r.instrument;
  c.side = r.side;
  c.order_type = r.order_type;
  c.stp = r.stp;
  return c;
}

// --- Market data, UDP --------------------------------------------------------

// The public feed is anonymous: it carries order ids but no owners, tokens or hidden size.
enum class MdType : std::uint8_t {
  Add,     // order joined the back of a price level (again, for an iceberg's next slice)
  Trade,   // reduce `order`, and in an auction also `contra`, by qty
  Reduce,  // reduce `order` by qty
  Delete,  // remove `order`
  Phase,   // the instrument changed phase; price/qty give the auction result, if any
};

struct MdMessage {
  MdType type = MdType::Add;
  Side side = Side::Buy;
  InstrumentId instrument = 0;
  Price price = 0;
  Qty qty = 0;
  cx::Phase phase = cx::Phase::Continuous;
  std::uint8_t reserved[3] = {};
  OrderId order = 0;
  OrderId contra = 0;  // only set when both orders were resting
};
static_assert(sizeof(MdMessage) == 32);

// One datagram: this header, then `count` messages numbered from first_seq.
// count == 0 is a heartbeat, announcing the next sequence number.
struct MdHeader {
  std::uint64_t session = 0;
  std::uint64_t first_seq = 0;
  std::uint16_t count = 0;
  std::uint16_t reserved[3] = {};
};
static_assert(sizeof(MdHeader) == 24);

inline constexpr std::uint16_t kMaxPerPacket = 43;  // 24 + 43 * 32 = 1400 bytes, under the MTU

struct RetransmitRequest {
  std::uint64_t session = 0;
  std::uint64_t first_seq = 0;
  std::uint64_t count = 0;
};

}  // namespace cx::wire
