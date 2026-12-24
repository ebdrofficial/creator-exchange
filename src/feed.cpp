#include "cx/feed.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace cx {
namespace {

constexpr std::size_t kMaxPacket =
    sizeof(wire::MdHeader) + wire::kMaxPerPacket * sizeof(wire::MdMessage);
constexpr std::uint64_t kMaxRetransmit = 64 * wire::kMaxPerPacket;  // per request
constexpr int kSocketBuffer = 4 << 20;

}  // namespace

std::optional<wire::MdMessage> to_public(const Event& e) {
  wire::MdMessage m;
  m.side = e.side;
  m.instrument = e.instrument;
  m.price = e.price;
  m.qty = e.qty;
  m.phase = e.phase;
  m.order = e.order;
  switch (e.type) {
    case EventType::Rested: m.type = wire::MdType::Add; return m;
    case EventType::Trade:
      m.type = wire::MdType::Trade;
      // In continuous trading the incoming order was never shown, so naming it would
      // only confuse subscribers. In an auction both orders were in the book.
      if (e.phase != Phase::Continuous) m.contra = e.contra;
      return m;
    case EventType::Reduced:
      if (e.qty == 0) return std::nullopt;  // only hidden size changed: not public
      m.type = wire::MdType::Reduce;
      return m;
    case EventType::Removed:
      if (!e.was_resting) return std::nullopt;
      m.type = wire::MdType::Delete;
      m.qty = 0;  // e.qty includes hidden size
      return m;
    case EventType::PhaseChanged: m.type = wire::MdType::Phase; return m;
    case EventType::Accepted:
    case EventType::Rejected:
    case EventType::Deposited: return std::nullopt;
  }
  return std::nullopt;
}

// --- Publisher ---------------------------------------------------------------

FeedPublisher::FeedPublisher(std::uint64_t session, const Endpoint& destination,
                             std::size_t history)
    : session_(session),
      destination_(to_sockaddr(destination)),
      socket_(open_socket(SOCK_DGRAM | SOCK_NONBLOCK)),
      history_(history) {
  if (!std::has_single_bit(history)) throw std::invalid_argument("history must be 2^n");
  bind_to(socket_, {destination.host.starts_with("127.") || is_multicast(destination) ? "127.0.0.1"
                                                                                      : "0.0.0.0",
                    0});
  set_option(socket_, SOL_SOCKET, SO_SNDBUF, kSocketBuffer);
  if (is_multicast(destination)) {
    // This is a demo system: keep multicast on this machine.
    const in_addr loopback{htonl(INADDR_LOOPBACK)};
    check(::setsockopt(socket_.get(), IPPROTO_IP, IP_MULTICAST_IF, &loopback, sizeof loopback),
          "IP_MULTICAST_IF");
    set_option(socket_, IPPROTO_IP, IP_MULTICAST_TTL, 0);
  }
}

void FeedPublisher::record(const wire::MdMessage& m) {
  history_[next_seq_ & (history_.size() - 1)] = m;
  ++next_seq_;
}

void FeedPublisher::add(const Event& e) {
  const auto m = to_public(e);
  if (!m) return;
  record(*m);
  if (next_seq_ - sent_ == wire::kMaxPerPacket) flush();
}

void FeedPublisher::restore(const Event& e) {
  if (const auto m = to_public(e)) record(*m);
  sent_ = next_seq_;
}

void FeedPublisher::flush() {
  send(sent_, next_seq_, destination_);
  sent_ = next_seq_;
}

void FeedPublisher::heartbeat() {
  const wire::MdHeader h{.session = session_, .first_seq = sent_, .count = 0, .reserved = {}};
  ::sendto(socket_.get(), &h, sizeof h, 0, generic(destination_), sizeof destination_);
}

void FeedPublisher::send(std::uint64_t first, std::uint64_t end, const sockaddr_in& to) {
  std::array<std::byte, kMaxPacket> packet;
  while (first < end) {
    const std::uint64_t n = std::min<std::uint64_t>(end - first, wire::kMaxPerPacket);
    const wire::MdHeader h{.session = session_,
                           .first_seq = first,
                           .count = static_cast<std::uint16_t>(n),
                           .reserved = {}};
    std::memcpy(packet.data(), &h, sizeof h);
    for (std::uint64_t i = 0; i < n; ++i) {
      std::memcpy(packet.data() + sizeof h + i * sizeof(wire::MdMessage),
                  &history_[(first + i) & (history_.size() - 1)], sizeof(wire::MdMessage));
    }
    // A failed send is the same as a lost packet: subscribers will ask for it again.
    ::sendto(socket_.get(), packet.data(), sizeof h + n * sizeof(wire::MdMessage), 0, generic(to),
             sizeof to);
    first += n;
  }
}

void FeedPublisher::serve_retransmits() {
  wire::RetransmitRequest r;
  sockaddr_in from{};
  socklen_t from_size = sizeof from;
  while (::recvfrom(socket_.get(), &r, sizeof r, 0, reinterpret_cast<sockaddr*>(&from),
                    &from_size) == static_cast<ssize_t>(sizeof r)) {
    if (r.session == session_ && r.first_seq >= 1 && r.first_seq < sent_) {
      // If the start has been overwritten, sending what is left tells the subscriber so.
      const std::uint64_t oldest = next_seq_ > history_.size() ? next_seq_ - history_.size() : 1;
      const std::uint64_t first = std::max(r.first_seq, oldest);
      const std::uint64_t count = std::min({r.count, kMaxRetransmit, sent_ - first});
      send(first, first + count, from);
    }
    from_size = sizeof from;
  }
}

// --- Subscriber --------------------------------------------------------------

FeedSubscriber::FeedSubscriber(const Endpoint& feed, Handler handler)
    : handler_(std::move(handler)),
      live_(open_socket(SOCK_DGRAM | SOCK_NONBLOCK)),
      recovery_(open_socket(SOCK_DGRAM | SOCK_NONBLOCK)) {
  set_option(live_, SOL_SOCKET, SO_RCVBUF, kSocketBuffer);
  set_option(recovery_, SOL_SOCKET, SO_RCVBUF, kSocketBuffer);
  if (is_multicast(feed)) {
    set_option(live_, SOL_SOCKET, SO_REUSEADDR, 1);
    ip_mreq group{};
    group.imr_multiaddr = to_sockaddr(feed).sin_addr;
    group.imr_interface.s_addr = htonl(INADDR_LOOPBACK);
    check(::setsockopt(live_.get(), IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof group),
          "IP_ADD_MEMBERSHIP");
  }
  bind_to(live_, feed);
}

std::size_t FeedSubscriber::poll() {
  std::size_t delivered = drain(recovery_, false);
  delivered += drain(live_, true);
  if (next_seq_ < known_end_) request_missing();
  return delivered;
}

std::size_t FeedSubscriber::drain(const Fd& socket, bool live) {
  std::array<std::byte, kMaxPacket> packet;
  std::size_t delivered = 0;
  // Bounded, so a busy feed cannot keep poll() from ever returning.
  for (int i = 0; i < 256; ++i) {
    sockaddr_in from{};
    socklen_t from_size = sizeof from;
    const ssize_t n = ::recvfrom(socket.get(), packet.data(), packet.size(), 0,
                                 reinterpret_cast<sockaddr*>(&from), &from_size);
    if (n < 0) break;
    if (live) publisher_ = from;  // retransmit requests go back to the sender
    if (live && drop_packet && drop_packet()) continue;
    delivered += on_packet(packet.data(), static_cast<std::size_t>(n), live);
  }
  return delivered;
}

std::size_t FeedSubscriber::on_packet(const std::byte* data, std::size_t n, bool live) {
  wire::MdHeader h;
  if (n < sizeof h) return 0;
  std::memcpy(&h, data, sizeof h);
  if (n != sizeof h + h.count * sizeof(wire::MdMessage)) return 0;
  if (session_ == 0) session_ = h.session;
  if (h.session != session_) throw std::runtime_error("the exchange started a new session");

  const std::uint64_t end = h.first_seq + h.count;
  if (h.first_seq > next_seq_) {
    if (!live) throw std::runtime_error("missed messages are no longer available");
    if (known_end_ <= next_seq_) ++gaps_;
    known_end_ = std::max(known_end_, end);
    return 0;  // dropped; the retransmission will include it
  }
  known_end_ = std::max(known_end_, end);

  // The packet may start before what we need, if a retransmission overlaps the feed.
  std::size_t delivered = 0;
  for (std::uint64_t seq = next_seq_; seq < end; ++seq) {
    wire::MdMessage m;
    std::memcpy(&m, data + sizeof h + (seq - h.first_seq) * sizeof m, sizeof m);
    handler_(m);
    ++next_seq_;
    ++delivered;
  }
  return delivered;
}

void FeedSubscriber::request_missing() {
  if (!publisher_) return;
  // One request at a time, repeated if the answer itself gets lost.
  const auto now = Clock::now();
  const bool waiting = next_seq_ < requested_end_;
  if (waiting && now - requested_at_ < std::chrono::milliseconds(5)) return;
  const wire::RetransmitRequest r{.session = session_,
                                  .first_seq = next_seq_,
                                  .count = std::min(known_end_ - next_seq_, kMaxRetransmit)};
  ::sendto(recovery_.get(), &r, sizeof r, 0, generic(*publisher_), sizeof *publisher_);
  requested_end_ = r.first_seq + r.count;
  requested_at_ = now;
}

// --- Book --------------------------------------------------------------------

void FeedBook::apply(const wire::MdMessage& m) {
  switch (m.type) {
    case wire::MdType::Add:
      orders_[m.order] = {m.side, m.price, m.qty};
      (m.side == Side::Buy ? bids_ : asks_)[m.price] += m.qty;
      break;
    case wire::MdType::Trade:
      last_trade_ = m.price;
      volume_ += m.qty;
      take(m.order, m.qty);
      if (m.contra != 0) take(m.contra, m.qty);
      break;
    case wire::MdType::Reduce: take(m.order, m.qty); break;
    case wire::MdType::Delete:
      if (const auto it = orders_.find(m.order); it != orders_.end()) take(m.order, it->second.qty);
      break;
    case wire::MdType::Phase: phase_ = m.phase; break;
  }
}

void FeedBook::take(OrderId id, Qty qty) {
  const auto it = orders_.find(id);
  if (it == orders_.end() || it->second.qty < qty) {
    throw std::runtime_error("feed does not match the book built from it");
  }
  auto& side = it->second.side == Side::Buy ? bids_ : asks_;
  const auto level = side.find(it->second.price);
  level->second -= qty;
  if (level->second == 0) side.erase(level);
  it->second.qty -= qty;
  if (it->second.qty == 0) orders_.erase(it);
}

}  // namespace cx
