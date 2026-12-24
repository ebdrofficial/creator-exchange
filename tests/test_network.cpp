#include <gtest/gtest.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "cx/client.hpp"
#include "cx/feed.hpp"
#include "cx/server.hpp"
#include "random_commands.hpp"

namespace cx {
namespace {

using namespace std::chrono_literals;
using wire::ReportType;
using wire::RequestType;

wire::Request order(Side side, Price price, Qty qty, std::uint64_t token) {
  wire::Request r;
  r.type = RequestType::New;
  r.side = side;
  r.price = price;
  r.qty = qty;
  r.token = token;
  return r;
}

void expect_same_book(const Engine& engine, const std::vector<FeedBook>& books) {
  for (InstrumentId i = 0; i < books.size(); ++i) {
    const OrderBook& real = engine.book(i);
    EXPECT_EQ(books[i].phase(), real.phase);
    for (const Side side : {Side::Buy, Side::Sell}) {
      std::map<Price, std::uint64_t> want;
      for (Price p = real.best(side); p != kNoPrice; p = real.next_worse(side, p)) {
        want[p] = real.level(side, p).visible;
      }
      EXPECT_EQ(books[i].levels(side), want);
    }
  }
}

// A subscriber that loses a third of its packets must still end up with the right book.
TEST(Feed, RebuildsTheBookDespitePacketLoss) {
  const EngineConfig config{.instruments = 2, .participants = 5, .max_open_orders = 512};
  std::vector<FeedBook> books(2);
  FeedSubscriber subscriber({"127.0.0.1", 0},
                            [&](const wire::MdMessage& m) { books[m.instrument].apply(m); });
  std::mt19937 rng(5);
  subscriber.drop_packet = [&] { return rng() % 3 == 0; };

  Engine engine(config);
  FeedPublisher publisher(1, {"127.0.0.1", subscriber.port()});
  testing::RandomCommands commands(11, config);
  std::vector<OrderId> ids(1, 0);
  for (int i = 0; i < 30'000; ++i) {
    Command c = commands.next();
    c.order = ids[commands.pick(static_cast<std::uint32_t>(ids.size()))];
    engine.apply(c, [&](const Event& e) {
      if (e.type == EventType::Accepted) ids.push_back(e.order);
      if (ids.size() > 40) ids.erase(ids.begin());
      publisher.add(e);
    });
    if (i % 10 == 0) {
      publisher.flush();
      publisher.serve_retransmits();
      subscriber.poll();
    }
  }
  publisher.flush();
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (subscriber.next_seq() != publisher.next_seq() &&
         std::chrono::steady_clock::now() < deadline) {
    publisher.heartbeat();
    publisher.serve_retransmits();
    subscriber.poll();
  }
  ASSERT_EQ(subscriber.next_seq(), publisher.next_seq());
  EXPECT_GT(subscriber.gaps(), 100u);
  expect_same_book(engine, books);
}

TEST(Feed, SaysSoWhenHistoryHasBeenOverwritten) {
  FeedSubscriber late({"127.0.0.1", 0}, [](const wire::MdMessage&) {});
  FeedPublisher publisher(1, {"127.0.0.1", late.port()}, /*history=*/16);
  Event e;
  e.type = EventType::PhaseChanged;
  for (int i = 0; i < 100; ++i) publisher.restore(e);
  EXPECT_THROW(
      {
        for (int i = 0; i < 1000; ++i) {
          publisher.heartbeat();
          late.poll();
          publisher.serve_retransmits();
          std::this_thread::sleep_for(1ms);
        }
      },
      std::runtime_error);
}

class ServerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    subscribe();
    config_.engine = {.instruments = 1, .participants = 16, .max_open_orders = 4096};
    config_.feed = {"127.0.0.1", subscriber_->port()};
    for (ParticipantId p = 0; p < 16; ++p) {
      Command c;
      c.type = CommandType::DepositCash;
      c.participant = p;
      c.amount = 1'000'000'000;
      config_.bootstrap.push_back(c);
      c.type = CommandType::DepositLots;
      c.amount = 1'000'000;
      config_.bootstrap.push_back(c);
    }
    Command open;
    open.type = CommandType::SetPhase;
    open.phase = Phase::Continuous;
    config_.bootstrap.push_back(open);
  }

  void subscribe() {
    books_.assign(1, {});
    subscriber_ = std::make_unique<FeedSubscriber>(
        Endpoint{"127.0.0.1", 0},
        [this](const wire::MdMessage& m) { books_[m.instrument].apply(m); });
  }

  static wire::Report expect(Client& c, ReportType type) {
    const auto r = c.receive(5s);
    EXPECT_TRUE(r.has_value());
    if (!r) return {};
    EXPECT_EQ(static_cast<int>(r->type), static_cast<int>(type));
    return *r;
  }

  template <class Done>
  void poll_feed_until(Done done) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      if (subscriber_->poll() == 0) std::this_thread::sleep_for(1ms);
    }
    EXPECT_TRUE(done());
  }

  ServerConfig config_;
  std::vector<FeedBook> books_;
  std::unique_ptr<FeedSubscriber> subscriber_;
};

TEST_F(ServerTest, TwoClientsTrade) {
  Server server(config_);
  Client creator({"127.0.0.1", server.port()}, 1);
  Client brand({"127.0.0.1", server.port()}, 2);
  expect(creator, ReportType::LoggedIn);
  expect(brand, ReportType::LoggedIn);

  creator.send(order(Side::Sell, 1200, 10, 7));
  EXPECT_EQ(expect(creator, ReportType::Accepted).token, 7u);
  brand.send(order(Side::Buy, 1250, 4, 8));
  expect(brand, ReportType::Accepted);

  const wire::Report bought = expect(brand, ReportType::Filled);
  EXPECT_EQ(bought.token, 8u);
  EXPECT_EQ(bought.price, 1200);
  EXPECT_EQ(bought.leaves, 0u);
  const wire::Report sold = expect(creator, ReportType::Filled);
  EXPECT_EQ(sold.token, 7u);
  EXPECT_EQ(sold.leaves, 6u);

  poll_feed_until([&] { return books_[0].volume() == 4; });
  EXPECT_EQ(books_[0].levels(Side::Sell).at(1200), 6u);
}

TEST_F(ServerTest, HandlesRequestsSplitAcrossPackets) {
  Server server(config_);
  Client c({"127.0.0.1", server.port()}, 1);
  expect(c, ReportType::LoggedIn);
  const wire::Request r = order(Side::Buy, 1000, 1, 3);
  const auto* bytes = reinterpret_cast<const char*>(&r);
  c.send_bytes(bytes, 13);
  std::this_thread::sleep_for(20ms);
  c.send_bytes(bytes + 13, sizeof r - 13);
  EXPECT_EQ(expect(c, ReportType::Accepted).token, 3u);
}

TEST_F(ServerTest, DropsClientsThatBreakTheProtocol) {
  Server server(config_);
  const Endpoint at{"127.0.0.1", server.port()};
  Client bad(at, 1);
  expect(bad, ReportType::LoggedIn);
  wire::Request r = order(Side::Buy, 1000, 1, 1);
  r.order_type = static_cast<OrderType>(200);
  bad.send(r);
  EXPECT_THROW(bad.receive(5s), std::exception);

  Client first(at, 2);
  expect(first, ReportType::LoggedIn);
  Client impostor(at, 2);
  EXPECT_THROW(impostor.receive(5s), std::exception);
  first.send(order(Side::Buy, 1000, 1, 1));
  expect(first, ReportType::Accepted);
}

TEST_F(ServerTest, DisconnectingCancelsOpenOrders) {
  Server server(config_);
  {
    Client c({"127.0.0.1", server.port()}, 1);
    expect(c, ReportType::LoggedIn);
    c.send(order(Side::Buy, 1000, 5, 1));
    expect(c, ReportType::Accepted);
    poll_feed_until([&] { return books_[0].levels(Side::Buy).size() == 1; });
  }
  poll_feed_until([&] { return books_[0].levels(Side::Buy).empty(); });
}

// Many clients at once, sending faster than they read, with a journal. Afterwards the
// feed's book, the live engine and an engine rebuilt from the journal must all agree.
TEST_F(ServerTest, StressThenRecover) {
  const std::string path = (std::filesystem::temp_directory_path() /
                            ("cx_net_" + std::to_string(::getpid()) + ".journal"))
                               .string();
  std::filesystem::remove(path);
  config_.journal_path = path;
  auto server = std::make_unique<Server>(config_);
  const Endpoint at{"127.0.0.1", server->port()};

  constexpr int kClients = 6;
  constexpr int kOrders = 20'000;
  std::vector<std::thread> threads;
  std::atomic<int> answered{0};
  std::atomic<bool> finish{false};
  for (int t = 0; t < kClients; ++t) {
    threads.emplace_back([&, t] {
      Client c(at, static_cast<ParticipantId>(t));
      std::mt19937 rng(static_cast<unsigned>(t));
      std::vector<OrderId> mine;
      int answers = 0;
      const auto take = [&](std::chrono::milliseconds wait) {
        const auto r = c.receive(wait);
        if (!r) return false;
        // Every request gets exactly one of these as its direct answer.
        if (r->type == ReportType::Accepted) mine.push_back(r->order);
        if (r->type == ReportType::Accepted || r->type == ReportType::Rejected) ++answers;
        if (r->type == ReportType::Removed && r->reason == Reason::Requested) ++answers;
        return true;
      };
      for (int i = 0; i < kOrders; ++i) {
        wire::Request r =
            order(rng() % 2 == 0 ? Side::Buy : Side::Sell, 990 + static_cast<Price>(rng() % 20),
                  static_cast<Qty>(1 + rng() % 20), static_cast<std::uint64_t>(i));
        if (!mine.empty() && rng() % 3 == 0) {
          r.type = RequestType::Cancel;
          r.order = mine.back();
          mine.pop_back();
        }
        c.send(r);
        while (take(0ms)) {
        }
      }
      while (answers < kOrders && take(10s)) {
      }
      answered += answers;
      while (!finish) std::this_thread::sleep_for(1ms);  // stay connected
    });
  }
  std::thread([&] {
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    while (answered < kClients * kOrders && std::chrono::steady_clock::now() < deadline) {
      subscriber_->poll();
    }
  }).join();
  EXPECT_EQ(answered, kClients * kOrders);
  finish = true;
  for (auto& t : threads) t.join();

  // Everyone has left, so cancel-on-disconnect should empty the book.
  poll_feed_until([&] {
    return subscriber_->in_sync() && books_[0].levels(Side::Buy).empty() &&
           books_[0].levels(Side::Sell).empty();
  });
  server->stop();
  EXPECT_FALSE(server->engine().find_corruption());
  EXPECT_EQ(server->engine().orders().live_count(), 0u);
  const std::uint64_t before = server->engine().state_hash();
  const std::uint64_t seq = subscriber_->next_seq();
  server.reset();

  Server restarted(config_);
  EXPECT_GE(restarted.recovered_commands(), static_cast<std::uint64_t>(kClients * kOrders));
  // The same subscriber carries on: same session, same numbering.
  Client c({"127.0.0.1", restarted.port()}, 1);
  expect(c, ReportType::LoggedIn);
  c.send(order(Side::Buy, 1000, 5, 1));
  expect(c, ReportType::Accepted);
  poll_feed_until([&] { return subscriber_->next_seq() == seq + 1; });
  EXPECT_EQ(books_[0].levels(Side::Buy).at(1000), 5u);
  c.send([] {
    wire::Request r;
    r.type = RequestType::CancelAll;
    return r;
  }());
  expect(c, ReportType::Removed);
  restarted.stop();
  EXPECT_FALSE(restarted.engine().find_corruption());
  // Ids differ after new orders, but balances and an empty book hash the same.
  EXPECT_EQ(restarted.engine().state_hash(), before);
  std::filesystem::remove(path);
}

}  // namespace
}  // namespace cx
