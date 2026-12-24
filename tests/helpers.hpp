#pragma once

#include <gtest/gtest.h>

#include <vector>

#include "cx/engine.hpp"

namespace cx::testing {

// Drives an engine, keeps the events of the last command, and checks the engine's
// internal consistency after every single one.
class Harness {
 public:
  explicit Harness(EngineConfig config = {.instruments = 2,
                                          .participants = 8,
                                          .max_open_orders = 256})
      : engine(config) {}

  // Every participant gets ample cash and lots, and trading is open.
  static Harness open_market() {
    Harness h;
    for (ParticipantId p = 0; p < 8; ++p) {
      h.fund(p, 100'000'000, 100'000);
    }
    h.phase(Phase::Continuous);
    return h;
  }

  void fund(ParticipantId p, Money cash, std::int64_t lots) {
    if (cash > 0) send({.amount = cash, .participant = p, .type = CommandType::DepositCash});
    if (lots > 0) send({.amount = lots, .participant = p, .type = CommandType::DepositLots});
  }

  const std::vector<Event>& send(const Command& c) {
    events.clear();
    engine.apply(c, [this](const Event& e) { events.push_back(e); });
    const auto problem = engine.find_corruption();
    EXPECT_FALSE(problem) << *problem;
    return events;
  }

  // Places an order and returns its id, or 0 if it was rejected.
  OrderId place(ParticipantId p, Side side, Price price, Qty qty, OrderType type = OrderType::Limit,
                Qty peak = 0, Stp stp = Stp::CancelResting) {
    send({.price = price,
          .qty = qty,
          .peak = peak,
          .participant = p,
          .side = side,
          .order_type = type,
          .stp = stp});
    return events.front().type == EventType::Accepted ? events.front().order : 0;
  }

  const std::vector<Event>& cancel(ParticipantId p, OrderId id) {
    return send({.order = id, .participant = p, .type = CommandType::Cancel});
  }
  const std::vector<Event>& replace(ParticipantId p, OrderId id, Price price, Qty qty) {
    return send(
        {.order = id, .price = price, .qty = qty, .participant = p, .type = CommandType::Replace});
  }
  const std::vector<Event>& phase(Phase ph) {
    return send({.type = CommandType::SetPhase, .phase = ph});
  }

  std::vector<Event> of(EventType type) const {
    std::vector<Event> found;
    for (const Event& e : events) {
      if (e.type == type) found.push_back(e);
    }
    return found;
  }
  Reason reason() const { return events.back().reason; }
  Price best(Side s) const { return engine.book(0).best(s); }
  std::uint64_t shown(Side s, Price p) const { return engine.book(0).level(s, p).visible; }

  Engine engine;
  std::vector<Event> events;
};

}  // namespace cx::testing
