#include <gtest/gtest.h>

#include "helpers.hpp"

namespace cx {
namespace {

using testing::Harness;
constexpr auto Buy = Side::Buy;
constexpr auto Sell = Side::Sell;

TEST(Matching, BestPriceFirstThenOldestFirst) {
  Harness h = Harness::open_market();
  const OrderId late_better = (h.place(1, Sell, 101, 5), h.place(2, Sell, 100, 5));
  const OrderId later_same = h.place(3, Sell, 100, 5);
  h.place(0, Buy, 101, 12);
  const auto trades = h.of(EventType::Trade);
  ASSERT_EQ(trades.size(), 3u);
  EXPECT_EQ(trades[0].order, late_better);
  EXPECT_EQ(trades[1].order, later_same);
  EXPECT_EQ(trades[2].price, 101);
  EXPECT_EQ(trades[2].qty, 2u);
  EXPECT_EQ(h.shown(Sell, 101), 3u);
}

TEST(Matching, TradesAtTheRestingPriceAndRefundsTheDifference) {
  Harness h;
  h.fund(0, 1000, 0);
  h.fund(1, 0, 10);
  h.phase(Phase::Continuous);
  h.place(1, Sell, 80, 10);
  h.place(0, Buy, 100, 10);  // reserves the full 1000, pays 800
  const Ledger& ledger = h.engine.ledger();
  EXPECT_EQ(ledger.cash(0).available(), 200);
  EXPECT_EQ(ledger.cash(1).available(), 800);
  EXPECT_EQ(ledger.lots(0, 0).available(), 10);
  EXPECT_EQ(ledger.lots(1, 0).available(), 0);
}

TEST(Risk, BudgetsAndCapacityAreHardLimits) {
  Harness h;
  h.fund(0, 1000, 0);
  h.fund(1, 0, 10);
  h.phase(Phase::Continuous);
  EXPECT_NE(h.place(0, Buy, 100, 6), 0u);
  EXPECT_EQ(h.place(0, Buy, 100, 5), 0u);
  EXPECT_EQ(h.reason(), Reason::InsufficientFunds);
  EXPECT_NE(h.place(0, Buy, 100, 4), 0u);
  EXPECT_EQ(h.place(1, Sell, 200, 11), 0u);
  EXPECT_EQ(h.reason(), Reason::InsufficientLots);
}

TEST(OrderTypes, IocCancelsItsRemainder) {
  Harness h = Harness::open_market();
  h.place(1, Sell, 100, 5);
  h.place(0, Buy, 100, 8, OrderType::Ioc);
  EXPECT_EQ(h.of(EventType::Trade).size(), 1u);
  EXPECT_EQ(h.events.back().type, EventType::Removed);
  EXPECT_EQ(h.events.back().qty, 3u);
  EXPECT_FALSE(h.events.back().was_resting);
  EXPECT_EQ(h.best(Buy), kNoPrice);
}

TEST(OrderTypes, FokIsAllOrNothing) {
  Harness h = Harness::open_market();
  h.place(1, Sell, 100, 5);
  h.place(1, Sell, 101, 5);
  h.place(0, Buy, 101, 11, OrderType::Fok);
  EXPECT_EQ(h.reason(), Reason::NotFillable);
  EXPECT_EQ(h.shown(Sell, 100), 5u);
  h.place(0, Buy, 101, 10, OrderType::Fok);
  EXPECT_EQ(h.of(EventType::Trade).size(), 2u);
}

TEST(OrderTypes, FokSeesThatHiddenSizeQueuesBehindItsOwnOrder) {
  Harness h = Harness::open_market();
  h.place(1, Sell, 100, 50, OrderType::Limit, /*peak=*/10);
  h.place(0, Sell, 100, 5);
  // 50 lots are for sale, but after the first 10 the iceberg re-queues behind
  // participant 0's own order, where self-trade prevention would stop the buy.
  h.place(0, Buy, 100, 20, OrderType::Fok, 0, Stp::CancelIncoming);
  EXPECT_EQ(h.reason(), Reason::NotFillable);
  h.place(0, Buy, 100, 10, OrderType::Fok, 0, Stp::CancelIncoming);
  EXPECT_EQ(h.of(EventType::Trade).size(), 1u);
}

TEST(OrderTypes, PostOnlyNeverTakes) {
  Harness h = Harness::open_market();
  h.place(1, Sell, 100, 5);
  h.place(0, Buy, 100, 5, OrderType::PostOnly);
  EXPECT_EQ(h.reason(), Reason::WouldCross);
  EXPECT_NE(h.place(0, Buy, 99, 5, OrderType::PostOnly), 0u);
}

TEST(OrderTypes, MarketOrdersStopAtTheCollar) {
  Harness h = Harness::open_market();
  h.place(0, Buy, 0, 5, OrderType::Market);
  EXPECT_EQ(h.reason(), Reason::NoLiquidity);
  h.place(1, Sell, 1000, 5);
  h.place(1, Sell, 1200, 5);  // exactly on the collar
  h.place(1, Sell, 1201, 5);  // just past it
  h.place(0, Buy, 0, 15, OrderType::Market);
  EXPECT_EQ(h.of(EventType::Trade).size(), 2u);
  EXPECT_EQ(h.shown(Sell, 1201), 5u);
}

TEST(Iceberg, ShowsSlicesAndLosesItsPlaceEachTime) {
  Harness h = Harness::open_market();
  const OrderId berg = h.place(1, Sell, 100, 25, OrderType::Limit, /*peak=*/10);
  const OrderId plain = h.place(2, Sell, 100, 10);
  EXPECT_EQ(h.shown(Sell, 100), 20u);
  h.place(0, Buy, 100, 30);
  const auto trades = h.of(EventType::Trade);
  ASSERT_EQ(trades.size(), 3u);
  EXPECT_EQ(trades[0].order, berg);
  EXPECT_EQ(trades[1].order, plain);
  EXPECT_EQ(trades[2].order, berg);
  EXPECT_EQ(h.shown(Sell, 100), 5u);
}

TEST(SelfTrade, EitherSideCanBeCancelled) {
  Harness h = Harness::open_market();
  h.place(0, Sell, 100, 5);
  h.place(1, Sell, 100, 5);
  h.place(0, Buy, 100, 5);  // default: own resting order goes, then trades with 1
  ASSERT_EQ(h.of(EventType::Removed).size(), 1u);
  EXPECT_EQ(h.of(EventType::Removed)[0].reason, Reason::SelfTrade);
  EXPECT_EQ(h.of(EventType::Trade).size(), 1u);

  h.place(0, Sell, 100, 5);
  h.place(0, Buy, 100, 5, OrderType::Limit, 0, Stp::CancelIncoming);
  EXPECT_TRUE(h.of(EventType::Trade).empty());
  EXPECT_EQ(h.shown(Sell, 100), 5u);
  EXPECT_EQ(h.best(Buy), kNoPrice);
}

TEST(Replace, KeepsPriorityOnlyWhenShrinking) {
  Harness h = Harness::open_market();
  const OrderId a = h.place(1, Sell, 100, 10);
  const OrderId b = h.place(2, Sell, 100, 10);
  h.replace(1, a, 100, 4);
  h.place(0, Buy, 100, 1);
  EXPECT_EQ(h.of(EventType::Trade)[0].order, a) << "a kept its place";

  h.replace(1, a, 100, 20);
  const OrderId a2 = h.of(EventType::Accepted)[0].order;
  EXPECT_EQ(h.of(EventType::Accepted)[0].contra, a);
  h.place(0, Buy, 100, 11);
  const auto trades = h.of(EventType::Trade);
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].order, b) << "growing sent a to the back";
  EXPECT_EQ(trades[1].order, a2);
}

TEST(Replace, ARejectedReplaceLeavesTheOrderAlone) {
  Harness h;
  h.fund(0, 1000, 0);
  h.phase(Phase::Continuous);
  const OrderId a = h.place(0, Buy, 100, 10);
  const auto before = h.engine.state_hash();
  h.replace(0, a, 101, 10);
  EXPECT_EQ(h.reason(), Reason::InsufficientFunds);
  EXPECT_EQ(h.engine.state_hash(), before);
  h.replace(0, a, 50, 20);  // the old reservation counts towards the new order
  EXPECT_EQ(h.of(EventType::Rested).size(), 1u);
}

TEST(Cancel, OnlyTheOwnerCanAndOnlyOnce) {
  Harness h = Harness::open_market();
  const OrderId a = h.place(1, Sell, 100, 10);
  h.cancel(2, a);
  EXPECT_EQ(h.reason(), Reason::UnknownOrder);
  h.cancel(1, a);
  EXPECT_EQ(h.reason(), Reason::Requested);
  h.cancel(1, a);
  EXPECT_EQ(h.reason(), Reason::UnknownOrder);
}

TEST(Cancel, AllOfOneParticipantsOrders) {
  Harness h = Harness::open_market();
  h.place(1, Sell, 100, 10);
  h.place(2, Sell, 100, 10);
  h.place(1, Buy, 90, 10);
  h.send({.participant = 1, .type = CommandType::CancelAll});
  EXPECT_EQ(h.of(EventType::Removed).size(), 2u);
  EXPECT_EQ(h.shown(Sell, 100), 10u);
  EXPECT_EQ(h.best(Buy), kNoPrice);
}

TEST(Auction, ClearsAtTheVolumeMaximisingPrice) {
  Harness h;
  for (ParticipantId p = 0; p < 4; ++p) h.fund(p, 1'000'000, 1000);
  h.place(0, Buy, 105, 10);
  h.place(1, Buy, 102, 20);
  h.place(2, Sell, 98, 15);
  h.place(3, Sell, 101, 10);
  EXPECT_TRUE(h.of(EventType::Trade).empty()) << "nothing matches during the auction";
  // Volume at p: 98-100 -> 15, 101-102 -> min(30, 25) = 25, 103+ -> 10.
  h.phase(Phase::Continuous);
  std::uint64_t volume = 0;
  for (const Event& t : h.of(EventType::Trade)) {
    EXPECT_EQ(t.price, 101);
    volume += t.qty;
  }
  EXPECT_EQ(volume, 25u);
  EXPECT_EQ(h.events.back().type, EventType::PhaseChanged);
  EXPECT_EQ(h.events.back().qty, 25u);
  EXPECT_EQ(h.shown(Buy, 102), 5u);
}

TEST(Phases, HaltedAllowsOnlyCancels) {
  Harness h = Harness::open_market();
  const OrderId a = h.place(1, Sell, 100, 10);
  h.phase(Phase::Halted);
  h.place(0, Buy, 100, 1);
  EXPECT_EQ(h.reason(), Reason::BadPhase);
  h.cancel(1, a);
  EXPECT_EQ(h.reason(), Reason::Requested);
}

TEST(Capacity, AFullPoolRejectsInsteadOfGrowing) {
  Harness h({.instruments = 1, .participants = 1, .max_open_orders = 2});
  h.fund(0, 1'000'000, 0);
  h.phase(Phase::Continuous);
  EXPECT_NE(h.place(0, Buy, 10, 1), 0u);
  const OrderId second = h.place(0, Buy, 10, 1);
  EXPECT_EQ(h.place(0, Buy, 10, 1), 0u);
  EXPECT_EQ(h.reason(), Reason::EngineFull);
  h.replace(0, second, 11, 1);
  EXPECT_EQ(h.of(EventType::Rested).size(), 1u) << "a replace needs no spare slot";
}

}  // namespace
}  // namespace cx
