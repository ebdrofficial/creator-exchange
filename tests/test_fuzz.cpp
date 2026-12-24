#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "random_commands.hpp"
#include "reference_engine.hpp"

namespace cx {
namespace {

// Order ids are an implementation detail, so events are compared by client token.
auto comparable(const Event& e) {
  return std::tuple(e.type, e.reason, e.phase, e.instrument, e.side, e.price, e.qty, e.leaves,
                    e.contra_leaves, e.token, e.contra_token, e.owner, e.contra_owner,
                    e.was_resting);
}

std::string show(const Event& e) {
  return "type=" + std::to_string(static_cast<int>(e.type)) +
         " reason=" + std::to_string(static_cast<int>(e.reason)) +
         " token=" + std::to_string(e.token) + " contra=" + std::to_string(e.contra_token) +
         " price=" + std::to_string(e.price) + " qty=" + std::to_string(e.qty) +
         " leaves=" + std::to_string(e.leaves);
}

class Differential : public ::testing::TestWithParam<std::uint64_t> {};

TEST_P(Differential, SameEventsAsTheReferenceEngine) {
  const EngineConfig config{.instruments = 2,
                            .participants = 5,
                            .max_open_orders = 48,
                            .max_order_qty = 39,
                            .market_collar = 3};
  testing::RandomCommands commands(GetParam(), config);
  Engine engine(config);
  testing::ReferenceEngine reference(config);

  struct Ids {
    OrderId engine, reference;
    ParticipantId owner;
  };
  std::vector<Ids> known;  // every order ever accepted, so stale ids get used too
  std::array<std::uint64_t, 8> seen{};
  std::array<std::uint64_t, 17> reasons{};
  Money cash_in = 0;
  std::array<std::int64_t, 2> lots_in{};

  for (int step = 0; step < 20'000; ++step) {
    Command c = commands.next();
    Command r = c;
    if ((c.type == CommandType::Cancel || c.type == CommandType::Replace) && !known.empty()) {
      const std::size_t back =
          commands.pick(static_cast<std::uint32_t>(std::min<std::size_t>(known.size(), 60)));
      const Ids& ids = known[known.size() - 1 - back];
      c.order = ids.engine;
      r.order = ids.reference;
      if (commands.pick(20) != 0) c.participant = r.participant = ids.owner;
    }

    std::vector<Event> got;
    engine.apply(c, [&](const Event& e) { got.push_back(e); });
    const std::vector<Event> want = reference.apply(r);

    ASSERT_EQ(got.size(), want.size()) << "step " << step;
    for (std::size_t i = 0; i < got.size(); ++i) {
      ASSERT_EQ(comparable(got[i]), comparable(want[i]))
          << "step " << step << " event " << i << "\n  engine:    " << show(got[i])
          << "\n  reference: " << show(want[i]);
      ++seen[static_cast<std::size_t>(got[i].type)];
      ++reasons[static_cast<std::size_t>(got[i].reason)];
      if (got[i].type == EventType::Accepted)
        known.push_back({got[i].order, want[i].order, got[i].owner});
      if (got[i].type == EventType::Deposited) {
        (c.type == CommandType::DepositCash ? cash_in : lots_in[c.instrument]) += c.amount;
      }
    }

    // Checked occasionally only because each check walks the whole engine.
    if (step % 50 == 0) {
      const auto problem = engine.find_corruption();
      ASSERT_FALSE(problem) << "step " << step << ": " << *problem;
      Money cash = 0;
      std::array<std::int64_t, 2> lots{};
      for (ParticipantId p = 0; p < config.participants; ++p) {
        ASSERT_EQ(engine.ledger().cash(p).total, reference.cash(p));
        cash += engine.ledger().cash(p).total;
        for (InstrumentId i = 0; i < 2; ++i) lots[i] += engine.ledger().lots(p, i).total;
      }
      ASSERT_EQ(cash, cash_in) << "trading created or destroyed money";
      ASSERT_EQ(lots, lots_in) << "trading created or destroyed views";
    }
  }
  // A fuzz test that never reaches a feature proves nothing about it.
  for (std::size_t i = 0; i < seen.size(); ++i) EXPECT_GT(seen[i], 0u) << "event type " << i;
  for (const Reason r :
       {Reason::UnknownInstrument, Reason::UnknownOrder, Reason::BadPrice, Reason::BadQuantity,
        Reason::BadPhase, Reason::InsufficientFunds, Reason::InsufficientLots, Reason::WouldCross,
        Reason::NotFillable, Reason::NoLiquidity, Reason::Requested, Reason::Replaced,
        Reason::Unfilled, Reason::SelfTrade}) {
    EXPECT_GT(reasons[static_cast<std::size_t>(r)], 0u) << "reason " << static_cast<int>(r);
  }
}

// CX_FUZZ_SEEDS=1000 ./cx_tests --gtest_filter='*Differential*' for a longer run.
std::uint64_t seed_count() {
  const char* text = std::getenv("CX_FUZZ_SEEDS");
  return text != nullptr ? std::strtoull(text, nullptr, 10) : 25;
}
INSTANTIATE_TEST_SUITE_P(Seeds, Differential, ::testing::Range(std::uint64_t{1}, seed_count() + 1));

}  // namespace
}  // namespace cx
