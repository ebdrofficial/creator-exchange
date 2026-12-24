// The public market data feed: publisher, subscriber, and a book rebuilt from it.
//
// UDP loses packets, so every message has a sequence number. A subscriber that sees a
// jump asks the publisher to send the missing range again. (Nasdaq's MoldUDP64 works
// the same way.)
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "cx/net.hpp"
#include "cx/types.hpp"
#include "cx/wire.hpp"

namespace cx {

// The public view of an engine event, or nullopt if the public should not see it.
std::optional<wire::MdMessage> to_public(const Event& e);

class FeedPublisher {
 public:
  // Keeps the last `history` messages (a power of two) for retransmission.
  FeedPublisher(std::uint64_t session, const Endpoint& destination, std::size_t history = 1u << 20);

  void add(const Event& e);      // queue an event's public message, if it has one
  void restore(const Event& e);  // same, for recovery: number and keep it, do not send
  void flush();                  // send everything queued
  void heartbeat();              // lets subscribers notice that the *last* packet was lost
  void serve_retransmits();      // answer waiting requests, without blocking

  std::uint64_t next_seq() const { return next_seq_; }

 private:
  void record(const wire::MdMessage& m);
  void send(std::uint64_t first, std::uint64_t end, const sockaddr_in& to);

  std::uint64_t session_;
  sockaddr_in destination_;
  Fd socket_;
  std::vector<wire::MdMessage> history_;  // ring, indexed by sequence number
  std::uint64_t next_seq_ = 1;
  std::uint64_t sent_ = 1;  // everything below this has been sent
};

class FeedSubscriber {
 public:
  using Handler = std::function<void(const wire::MdMessage&)>;

  // Joins the group if `feed` is multicast. Port 0 picks a free port (see port()).
  FeedSubscriber(const Endpoint& feed, Handler handler);

  // Handles whatever has arrived. Returns how many messages were delivered, always in
  // sequence with none missing. Throws if the publisher no longer has a missing range.
  std::size_t poll();

  std::uint16_t port() const { return local_port(live_); }
  std::uint64_t next_seq() const { return next_seq_; }
  std::uint64_t gaps() const { return gaps_; }
  // Caught up with everything the publisher is known to have sent.
  bool in_sync() const { return next_seq_ > 1 && next_seq_ == known_end_; }

  // Test hook: return true to pretend a live packet was lost.
  std::function<bool()> drop_packet;

 private:
  using Clock = std::chrono::steady_clock;

  std::size_t drain(const Fd& socket, bool live);
  std::size_t on_packet(const std::byte* data, std::size_t n, bool live);
  void request_missing();

  Handler handler_;
  Fd live_;
  Fd recovery_;  // own socket, because several subscribers may share the live port
  std::optional<sockaddr_in> publisher_;
  std::uint64_t session_ = 0;
  std::uint64_t next_seq_ = 1;
  std::uint64_t known_end_ = 1;
  std::uint64_t requested_end_ = 0;
  Clock::time_point requested_at_{};
  std::uint64_t gaps_ = 0;
};

// Rebuilds one instrument's visible book from the feed alone.
class FeedBook {
 public:
  void apply(const wire::MdMessage& m);

  // Price -> visible lots.
  const std::map<Price, std::uint64_t>& levels(Side s) const {
    return s == Side::Buy ? bids_ : asks_;
  }
  Phase phase() const { return phase_; }
  Price last_trade() const { return last_trade_; }
  std::uint64_t volume() const { return volume_; }

 private:
  struct Shown {
    Side side;
    Price price;
    Qty qty;
  };
  void take(OrderId id, Qty qty);

  std::unordered_map<OrderId, Shown> orders_;
  std::map<Price, std::uint64_t> bids_, asks_;
  Phase phase_ = Phase::Auction;
  Price last_trade_ = kNoPrice;
  std::uint64_t volume_ = 0;
};

}  // namespace cx
