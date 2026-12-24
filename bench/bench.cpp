// Engine benchmarks. Every figure in the README comes from this program.
//
// The order flow is recorded once from a live engine, then replayed into fresh ones.
// Order ids are deterministic, so recorded cancels still point at the right orders,
// and nothing but the engine is inside the timed loop.
#include <x86intrin.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../apps/args.hpp"
#include "cx/engine.hpp"
#include "cx/histogram.hpp"
#include "cx/journal.hpp"
#include "cx/spsc_ring.hpp"

namespace {

using namespace cx;
using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

struct Flow {
  EngineConfig config;
  std::vector<Command> setup;
  std::vector<Command> commands;
  std::vector<std::uint64_t> target;  // token of the order each cancel/replace refers to
  std::uint64_t traded = 0;           // lots, to check that every replay did the same work
};

// 48% new orders near the touch, 42% cancels, 5% replaces, 5% aggressive orders, over
// a drifting mid-price: roughly the shape of real exchange traffic, where most orders
// are cancelled rather than filled.
Flow record_flow(std::size_t n, std::uint32_t instruments, std::size_t depth) {
  Flow f;
  f.config = {.instruments = instruments, .participants = 64, .max_open_orders = 1u << 20};
  Engine engine(f.config);
  const auto ignore = [](const Event&) {};
  const auto prepare = [&](Command c) {
    engine.apply(c, ignore);
    f.setup.push_back(c);
  };
  for (ParticipantId p = 0; p < 64; ++p) {
    prepare({.amount = 1'000'000'000'000, .participant = p, .type = CommandType::DepositCash});
    for (InstrumentId i = 0; i < instruments; ++i) {
      prepare({.amount = 1'000'000'000,
               .participant = p,
               .instrument = i,
               .type = CommandType::DepositLots});
    }
  }
  for (InstrumentId i = 0; i < instruments; ++i) {
    prepare({.instrument = i, .type = CommandType::SetPhase, .phase = Phase::Continuous});
  }

  struct Live {
    OrderId id;
    std::uint64_t token;
    ParticipantId owner;
  };
  std::vector<std::vector<Live>> live(instruments);
  std::vector<double> mid(instruments, 2000);
  std::mt19937_64 rng(42);
  std::geometric_distribution<Price> distance(0.08);
  std::uint64_t token = 0;

  const auto step = [&](std::vector<Command>& out, std::vector<std::uint64_t>* targets,
                        bool only_add) {
    const auto i = static_cast<InstrumentId>(rng() % instruments);
    auto& orders = live[i];
    mid[i] = std::clamp(mid[i] + 0.2 * std::normal_distribution<>(0, 1)(rng), 1000.0, 3000.0);
    Command c;
    c.token = ++token;
    c.instrument = i;
    c.participant = static_cast<ParticipantId>(rng() % 64);
    c.side = rng() % 2 == 0 ? Side::Buy : Side::Sell;
    c.qty = static_cast<Qty>(1 + rng() % 100);
    const Price away = 1 + distance(rng);
    const Price quote = static_cast<Price>(mid[i]) + (c.side == Side::Buy ? -away : away);
    c.price = quote;
    std::uint64_t target = 0;
    std::uint64_t kind = only_add ? 0 : rng() % 100;
    if (orders.size() > 2 * depth) kind = 60;  // keep the book near its target size
    if (kind >= 48 && kind < 95 && orders.empty()) kind = 0;
    if (kind >= 48 && kind < 95) {
      const std::size_t k = rng() % orders.size();
      const Live chosen = orders[k];
      orders[k] = orders.back();
      orders.pop_back();
      c.order = chosen.id;
      c.participant = chosen.owner;
      target = chosen.token;
      c.type = kind < 90 ? CommandType::Cancel : CommandType::Replace;
      if (c.type == CommandType::Replace) {
        const Slot s = engine.orders().find(chosen.id);
        if (s != kNil) {
          c.side = engine.orders()[s].side;
          c.price = static_cast<Price>(mid[i]) + (c.side == Side::Buy ? -away : away);
        }
      }
    } else if (kind >= 95) {
      c.order_type = OrderType::Ioc;
      c.price = static_cast<Price>(mid[i]) + (c.side == Side::Buy ? 10 : -10);
    }
    engine.apply(c, [&](const Event& e) {
      if (e.type == EventType::Rested) orders.push_back({e.order, e.token, e.owner});
      if (e.type == EventType::Reduced) orders.push_back({e.order, e.token, e.owner});
      if (e.type == EventType::Trade && targets != nullptr) f.traded += e.qty;
    });
    // Orders that traded away stay in `orders` until picked: some cancels arrive too
    // late and are rejected, as they are in real life.
    out.push_back(c);
    if (targets != nullptr) targets->push_back(target);
  };
  for (std::size_t k = 0; k < depth * instruments; ++k) step(f.setup, nullptr, true);
  f.commands.reserve(n);
  f.target.reserve(n);
  for (std::size_t k = 0; k < n; ++k) step(f.commands, &f.target, false);
  return f;
}

// The textbook design, for comparison: a std::map of price levels, each a std::list,
// with a hash map from id to order. It skips balances, order types and reporting, so
// it does strictly less work per command than the engine.
class MapBook {
 public:
  void apply(const Command& c, std::uint64_t target) {
    switch (c.type) {
      case CommandType::New: add(c, c.order_type == OrderType::Limit); break;
      case CommandType::Cancel: erase(target); break;
      case CommandType::Replace: {
        const auto it = index_.find(target);
        if (it == index_.end()) break;
        const auto& [side, where] = it->second;
        if (where->price == c.price && c.qty <= where->qty) {
          where->qty = c.qty;
          break;
        }
        Command n = c;
        n.side = side;
        n.participant = where->owner;
        erase(target);
        add(n, true);
        break;
      }
      default: break;
    }
  }
  std::uint64_t traded = 0;

 private:
  struct Resting {
    std::uint64_t token;
    ParticipantId owner;
    Price price;
    Qty qty;
  };
  using Queue = std::list<Resting>;

  template <class Book>
  void match(Book& book, const Command& c, Qty& left) {
    while (left > 0 && !book.empty()) {
      auto level = book.begin();
      if (!OrderBook::crosses(c.side, c.price, level->first)) return;
      Queue& q = level->second;
      Resting& r = q.front();
      if (r.owner != c.participant) {
        const Qty n = std::min(left, r.qty);
        left -= n;
        r.qty -= n;
        traded += n;
        if (r.qty > 0) return;
      }
      index_.erase(r.token);
      q.pop_front();
      if (q.empty()) book.erase(level);
    }
  }
  template <class Book>
  void rest(Book& book, const Command& c, Qty left) {
    Queue& q = book[c.price];
    q.push_back({c.token, c.participant, c.price, left});
    index_[c.token] = {c.side, std::prev(q.end())};
  }
  void add(const Command& c, bool rests) {
    Qty left = c.qty;
    if (c.side == Side::Buy)
      match(asks_, c, left);
    else
      match(bids_, c, left);
    if (left == 0 || !rests) return;
    if (c.side == Side::Buy)
      rest(bids_, c, left);
    else
      rest(asks_, c, left);
  }
  template <class Book>
  static void drop(Book& book, Queue::iterator where) {
    const auto level = book.find(where->price);
    level->second.erase(where);
    if (level->second.empty()) book.erase(level);
  }
  void erase(std::uint64_t token) {
    const auto it = index_.find(token);
    if (it == index_.end()) return;
    if (it->second.first == Side::Buy)
      drop(bids_, it->second.second);
    else
      drop(asks_, it->second.second);
    index_.erase(it);
  }

  std::map<Price, Queue, std::greater<>> bids_;
  std::map<Price, Queue> asks_;
  std::unordered_map<std::uint64_t, std::pair<Side, Queue::iterator>> index_;
};

// Counts traded lots, which also stops the compiler discarding the work.
struct Tally {
  std::uint64_t traded = 0;
  void operator()(const Event& e) {
    if (e.type == EventType::Trade) traded += e.qty;
  }
};

void verify(std::uint64_t traded, const Flow& f, const char* who) {
  if (traded != f.traded) {
    std::fprintf(stderr, "%s traded %lu lots, expected %lu\n", who, traded, f.traded);
    std::exit(1);
  }
}

double engine_rate(const Flow& f) {
  Engine engine(f.config);
  Tally warm, tally;
  for (const Command& c : f.setup) engine.apply(c, warm);
  const auto start = Clock::now();
  for (const Command& c : f.commands) engine.apply(c, tally);
  const double rate = static_cast<double>(f.commands.size()) / seconds_since(start);
  verify(tally.traded, f, "engine");
  return rate;
}

double map_rate(const Flow& f) {
  std::vector<MapBook> books(f.config.instruments);
  for (const Command& c : f.setup) books[c.instrument].apply(c, 0);
  std::uint64_t before = 0, after = 0;
  for (const MapBook& b : books) before += b.traded;
  const auto start = Clock::now();
  for (std::size_t i = 0; i < f.commands.size(); ++i) {
    books[f.commands[i].instrument].apply(f.commands[i], f.target[i]);
  }
  const double rate = static_cast<double>(f.commands.size()) / seconds_since(start);
  for (const MapBook& b : books) after += b.traded;
  verify(after - before, f, "map book");
  return rate;
}

// lfence stops the CPU reordering the clock read with the work being timed.
std::uint64_t ticks() {
  _mm_lfence();
  const std::uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
}

double ticks_per_ns() {
  const auto start = Clock::now();
  const std::uint64_t t = ticks();
  while (seconds_since(start) < 0.2) {
  }
  return static_cast<double>(ticks() - t) / (seconds_since(start) * 1e9);
}

void latency(const Flow& f) {
  const double scale = ticks_per_ns();
  Histogram overhead;
  for (int i = 0; i < 1'000'000; ++i) {
    const std::uint64_t t = ticks();
    overhead.add(ticks() - t);
  }
  const std::uint64_t cost = overhead.quantile(0.5);

  Engine engine(f.config);
  Tally tally;
  for (const Command& c : f.setup) engine.apply(c, tally);
  Histogram all, news, cancels, takes;
  for (const Command& c : f.commands) {
    const std::uint64_t t = ticks();
    engine.apply(c, tally);
    const std::uint64_t took = ticks() - t;
    const std::uint64_t net = took > cost ? took - cost : 0;
    all.add(net);
    if (c.type == CommandType::Cancel)
      cancels.add(net);
    else if (c.order_type == OrderType::Ioc)
      takes.add(net);
    else if (c.type == CommandType::New)
      news.add(net);
  }
  std::printf("\nLatency per command, ns (timer cost of %.0f ns subtracted)\n",
              static_cast<double>(cost) / scale);
  std::printf("  %-18s %8s %8s %8s %8s %10s\n", "", "p50", "p90", "p99", "p99.9", "max");
  const auto row = [&](const char* name, const Histogram& h) {
    const auto ns = [&](std::uint64_t t) { return static_cast<double>(t) / scale; };
    std::printf("  %-18s %8.0f %8.0f %8.0f %8.0f %10.0f\n", name, ns(h.quantile(0.5)),
                ns(h.quantile(0.9)), ns(h.quantile(0.99)), ns(h.quantile(0.999)), ns(h.max()));
  };
  row("all", all);
  row("new order", news);
  row("cancel", cancels);
  row("aggressive (IOC)", takes);
}

void journal(const Flow& f, const std::string& dir) {
  std::printf("\nJournal, batches of 256\n");
  const std::string path = dir + "/cx_bench.journal";
  for (const auto& [name, mode, limit] :
       {std::tuple{"write()", Durability::Process, f.commands.size()},
        std::tuple{"write() + fdatasync()", Durability::Disk, std::size_t{256 * 2000}}}) {
    std::filesystem::remove(path);
    const std::size_t n = std::min(limit, f.commands.size());
    Journal j(path, f.config, mode, [](const Command&) {});
    const auto start = Clock::now();
    for (std::size_t i = 0; i < n; ++i) {
      j.append(f.commands[i]);
      if (i % 256 == 255) j.commit();
    }
    j.commit();
    std::printf("  %-28s %8.2f M commands/s\n", name,
                static_cast<double>(n) / seconds_since(start) / 1e6);
  }
  std::filesystem::remove(path);
  {
    Journal j(path, f.config, Durability::Process, [](const Command&) {});
    for (const Command& c : f.setup) j.append(c);
    for (const Command& c : f.commands) j.append(c);
    j.commit();
  }
  Engine engine(f.config);
  Tally tally;
  const auto start = Clock::now();
  const Journal j(path, f.config, Durability::Process,
                  [&](const Command& c) { engine.apply(c, tally); });
  std::printf("  %-28s %8.2f M commands/s\n", "recovery (read + replay)",
              static_cast<double>(j.size()) / seconds_since(start) / 1e6);
  std::filesystem::remove(path);
}

void ring() {
  constexpr std::uint64_t kCount = 50'000'000;
  SpscRing<Command> ring(1u << 14);
  const auto start = Clock::now();
  std::thread producer([&] {
    Command c;
    for (std::uint64_t i = 0; i < kCount; ++i) {
      c.token = i;
      while (!ring.try_push(c)) _mm_pause();
    }
  });
  Command c;
  for (std::uint64_t i = 0; i < kCount; ++i) {
    while (!ring.try_pop(c)) _mm_pause();
  }
  producer.join();
  std::printf("\nQueue between two threads: %.0f M commands/s\n",
              static_cast<double>(kCount) / seconds_since(start) / 1e6);
}

double median(std::vector<double> xs) {
  std::sort(xs.begin(), xs.end());
  return xs[xs.size() / 2];
}

}  // namespace

int main(int argc, char** argv) {
  const Args args(argc, argv, "cx_bench [--commands 5000000] [--rounds 7] [--dir /tmp]");
  const auto n = static_cast<std::size_t>(args.number("--commands", 5'000'000));
  const auto rounds = args.number("--rounds", 7);

  std::printf("Throughput, one thread, median of %lu rounds of %zu commands\n", rounds, n);
  std::printf("  %-34s %12s %12s %8s\n", "", "engine", "std::map", "ratio");
  Flow main_flow;
  for (const auto& [instruments, depth] :
       {std::pair{1u, std::size_t{1'000}}, std::pair{24u, std::size_t{1'000}},
        std::pair{24u, std::size_t{10'000}}}) {
    Flow f = record_flow(n, instruments, depth);
    std::vector<double> ours, theirs;
    for (std::uint64_t r = 0; r < rounds; ++r) {  // alternate, so noise hits both alike
      ours.push_back(engine_rate(f));
      theirs.push_back(map_rate(f));
    }
    std::printf("  %2u instruments, %6zu orders each    %8.2f M/s %8.2f M/s %7.1fx\n", instruments,
                depth, median(ours) / 1e6, median(theirs) / 1e6, median(ours) / median(theirs));
    if (instruments == 24 && depth == 1'000) main_flow = std::move(f);
  }
  latency(main_flow);
  journal(main_flow, args.text("--dir", "/tmp"));
  ring();
}
