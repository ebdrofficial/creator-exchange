// Random but plausible command streams for the fuzz and recovery tests.
#pragma once

#include <random>
#include <vector>

#include "cx/engine.hpp"

namespace cx::testing {

// Small ranges on purpose: few prices, few participants and tight balances make
// collisions, self-trades, partial fills and rejections common.
class RandomCommands {
 public:
  RandomCommands(std::uint64_t seed, const EngineConfig& config) : rng_(seed), config_(config) {}

  Command next() {
    Command c;
    c.token = ++token_;
    c.participant = pick(config_.participants);
    c.instrument = static_cast<InstrumentId>(pick(config_.instruments));
    c.side = pick(2) == 0 ? Side::Buy : Side::Sell;
    c.price = 1000 + static_cast<Price>(pick(12));
    c.qty = 1 + pick(40);
    const std::uint32_t kind = pick(1000);
    if (kind < 550) {
      c.type = CommandType::New;
      const std::uint32_t t = pick(10);
      c.order_type = t < 6 ? OrderType::Limit : static_cast<OrderType>(t - 5);
      c.stp = pick(2) == 0 ? Stp::CancelResting : Stp::CancelIncoming;
      if (c.order_type <= OrderType::PostOnly && pick(3) == 0) c.peak = 1 + pick(c.qty);
      if (pick(100) == 0) c.price = pick(2) == 0 ? 0 : kNumTicks;
      if (pick(100) == 0) c.qty = 0;
      if (pick(200) == 0) c.instrument = static_cast<InstrumentId>(config_.instruments);
    } else if (kind < 750) {
      c.type = CommandType::Cancel;
    } else if (kind < 930) {
      c.type = CommandType::Replace;
    } else if (kind < 940) {
      c.type = CommandType::CancelAll;
    } else if (kind < 960) {
      c.type = CommandType::SetPhase;
      const std::uint32_t p = pick(6);
      c.phase = p == 0 ? Phase::Halted : p < 3 ? Phase::Auction : Phase::Continuous;
    } else {
      c.type = pick(2) == 0 ? CommandType::DepositCash : CommandType::DepositLots;
      c.amount = c.type == CommandType::DepositCash ? 1 + pick(60'000) : 1 + pick(60);
    }
    return c;
  }

  std::uint32_t pick(std::uint32_t n) { return static_cast<std::uint32_t>(rng_() % n); }

 private:
  std::mt19937_64 rng_;
  EngineConfig config_;
  std::uint64_t token_ = 0;
};

}  // namespace cx::testing
