// Two experiments on a simulated trading day, each repeated over many random days.
//
//   1. What changes when an agency acts as market maker?
//   2. How should a brand buy a large block of views?
//
// Order sizes come from real channels (data/niches.csv). Everything else about the
// traders - prices, patience, arrival rates - is an assumption, set in `Model`.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <functional>
#include <optional>
#include <queue>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "args.hpp"
#include "cx/engine.hpp"
#include "cx/market.hpp"

namespace {

using namespace cx;

struct Model {
  int minutes = 480;
  int auction_minutes = 30;
  double start_value = 1250;   // £12.50 CPM
  double volatility = 0.0015;  // of fair value, per minute
  double arrivals = 0.5;       // creators per minute, and the same again for brands
  double impatient = 0.3;      // share of the crowd that trades at market
  double margin_mean = 0.02;   // how far from fair value patient traders quote
  double margin_sd = 0.02;
  double patience = 60;  // mean minutes before an unfilled order is withdrawn

  double maker_half_spread = 0.015;
  double maker_skew = 0.03;  // quote shift when inventory is at zero or double its target
  Qty maker_size = 50;
  std::int64_t maker_target = 500;  // lots the agency pre-bought and wants to keep

  Qty parent_qty = 2000;  // experiment 2: 200,000 views
  int parent_start = 120;
  int parent_minutes = 240;
};

enum class Execution { None, Immediate, Twap, Passive };

struct DayResult {
  double spread_pct = 0;     // average quoted spread while both sides are quoted
  double two_sided_pct = 0;  // share of the day with both a bid and an ask
  double impatient_fill_pct = 0;
  double impatient_cost_pct = 0;  // paid (or given up) versus fair value
  double maker_pnl = 0;           // pounds, versus just holding the starting inventory
  double shortfall_pct = 0;       // parent order: average price versus value at the start
  double parent_filled_pct = 0;
};

constexpr ParticipantId kMaker = 0;
constexpr ParticipantId kBrand = 1;
constexpr ParticipantId kCrowd = 2;
constexpr std::uint32_t kCrowdSize = 400;

class Day {
 public:
  Day(const Model& model, const Niche& niche, std::uint64_t seed, bool maker, Execution execution)
      : m_(model),
        niche_(niche),
        value_rng_(seed * 2),
        crowd_rng_(seed * 2 + 1),  // separate streams, so changing a strategy leaves the
        has_maker_(maker),         // rest of the day the same and results can be paired
        execution_(execution),
        engine_({.instruments = 1, .participants = kCrowd + kCrowdSize, .max_open_orders = 4096}),
        value_(model.start_value) {}

  DayResult run() {
    if (has_maker_) {
      deposit(kMaker, CommandType::DepositCash, 100'000'000);
      deposit(kMaker, CommandType::DepositLots, m_.maker_target);
    }
    if (execution_ != Execution::None) deposit(kBrand, CommandType::DepositCash, 1'000'000'000);

    double spread_sum = 0;
    int two_sided = 0;
    for (minute_ = 0; minute_ < m_.minutes; ++minute_) {
      value_ *= std::exp(m_.volatility * normal(value_rng_));
      if (minute_ == m_.auction_minutes) {
        send({.type = CommandType::SetPhase, .phase = Phase::Continuous});
        const Price open = engine_.book(0).last_trade;
        belief_ = open != kNoPrice ? open : m_.start_value;
      }
      withdraw_expired();
      const bool open = minute_ >= m_.auction_minutes;
      if (open && has_maker_) quote();
      if (open && execution_ != Execution::None) execute_parent();
      crowd();
      if (open) {
        const Price bid = engine_.book(0).best(Side::Buy);
        const Price ask = engine_.book(0).best(Side::Sell);
        if (bid != kNoPrice && ask != kNoPrice) {
          ++two_sided;
          spread_sum += (ask - bid) / value_;
        }
      }
    }

    DayResult r;
    r.spread_pct = two_sided > 0 ? 100 * spread_sum / two_sided : 0;
    r.two_sided_pct = 100.0 * two_sided / (m_.minutes - m_.auction_minutes);
    r.impatient_fill_pct = 100 * impatient_filled_ / std::max(1.0, impatient_wanted_);
    r.impatient_cost_pct = 100 * impatient_cost_ / std::max(1.0, impatient_filled_);
    if (has_maker_) {
      const Ledger& l = engine_.ledger();
      const auto cash = static_cast<double>(l.cash(kMaker).total - 100'000'000);
      const auto lots = static_cast<double>(l.lots(kMaker, 0).total - m_.maker_target);
      r.maker_pnl = (cash + lots * value_) / 1000;  // tenths of a penny to pounds
    }
    if (bought_ > 0) {
      r.shortfall_pct = 100 * (spent_ / static_cast<double>(bought_) / arrival_value_ - 1);
      r.parent_filled_pct = 100.0 * bought_ / m_.parent_qty;
    }
    return r;
  }

 private:
  struct Fill {
    Qty qty = 0;
    double cost_over_value = 0;  // sum of qty * (signed distance from fair value)
  };

  static double normal(std::mt19937_64& rng) { return std::normal_distribution<>(0, 1)(rng); }
  static Price tick(double p) {
    return std::clamp(static_cast<Price>(std::lround(p)), 1, kNumTicks - 1);
  }

  // Sends a command; returns the new order's id if it is now resting, and what the
  // command itself traded.
  std::pair<OrderId, Fill> send(const Command& c) {
    OrderId resting = 0;
    Fill taken;
    engine_.apply(c, [&](const Event& e) {
      if (e.type == EventType::Rested && e.token == c.token && e.owner == c.participant) {
        resting = e.order;
      }
      if (e.type != EventType::Trade) return;
      belief_ += 0.1 * (e.price - belief_);  // the maker learns only from public trades
      if (e.phase == Phase::Continuous) {
        taken.qty += e.qty;
        const double over = (e.price - value_) / value_;
        taken.cost_over_value += e.qty * (c.side == Side::Buy ? over : -over);
      }
      const bool brand_bought = (e.owner == kBrand && e.side == Side::Buy) ||
                                (e.contra_owner == kBrand && e.side == Side::Sell);
      if (brand_bought) {
        bought_ += e.qty;
        spent_ += static_cast<double>(e.price) * e.qty;
      }
    });
    return {resting, taken};
  }

  void deposit(ParticipantId p, CommandType type, std::int64_t amount) {
    send({.amount = amount, .participant = p, .type = type});
  }

  std::pair<OrderId, Fill> place(ParticipantId p, Side side, Price price, Qty qty, OrderType type) {
    return send({.token = ++token_,
                 .price = price,
                 .qty = qty,
                 .participant = p,
                 .side = side,
                 .order_type = type});
  }
  void cancel(ParticipantId p, OrderId& id) {
    if (id != 0) send({.order = id, .participant = p, .type = CommandType::Cancel});
    id = 0;
  }

  // Creators selling and brands buying, each funded for exactly the order they place.
  void crowd() {
    for (const Side side : {Side::Sell, Side::Buy}) {
      const int n = std::poisson_distribution<>(m_.arrivals)(crowd_rng_);
      for (int i = 0; i < n; ++i) {
        const Qty qty = niche_.sample_lots(crowd_rng_);
        const double margin = m_.margin_mean + m_.margin_sd * normal(crowd_rng_);
        const bool impatient = std::uniform_real_distribution<>(0, 1)(crowd_rng_) < m_.impatient;
        const double wait = std::exponential_distribution<>(1 / m_.patience)(crowd_rng_);
        const ParticipantId p = kCrowd + next_trader_++ % kCrowdSize;
        if (side == Side::Buy)
          deposit(p, CommandType::DepositCash, Money{kNumTicks} * qty);
        else
          deposit(p, CommandType::DepositLots, qty);

        if (impatient && minute_ >= m_.auction_minutes) {
          const Fill f = place(p, side, 0, qty, OrderType::Market).second;
          impatient_wanted_ += qty;
          impatient_filled_ += f.qty;
          impatient_cost_ += f.cost_over_value;
        } else {
          const double price = value_ * (side == Side::Buy ? 1 - margin : 1 + margin);
          const OrderId id = place(p, side, tick(price), qty, OrderType::Limit).first;
          if (id != 0) expiries_.push({minute_ + wait, id, p});
        }
      }
    }
  }

  void withdraw_expired() {
    while (!expiries_.empty() && expiries_.top().at <= minute_) {
      Expiry e = expiries_.top();
      expiries_.pop();
      cancel(e.owner, e.id);  // rejected harmlessly if it has traded meanwhile
    }
  }

  // The agency quotes both sides around what recent trades suggest the price is. Holding
  // too much lowers both quotes, which attracts buyers; holding too little raises them.
  void quote() {
    cancel(kMaker, maker_bid_);
    cancel(kMaker, maker_ask_);
    const auto held = static_cast<double>(engine_.ledger().lots(kMaker, 0).total);
    const auto target = static_cast<double>(m_.maker_target);
    const double tilt = std::clamp((held - target) / target, -1.0, 1.0);
    const double centre = belief_ * (1 - m_.maker_skew * tilt);
    maker_bid_ = place(kMaker, Side::Buy, tick(centre * (1 - m_.maker_half_spread)), m_.maker_size,
                       OrderType::PostOnly)
                     .first;
    const Qty can_sell = static_cast<Qty>(std::min<double>(m_.maker_size, held));
    if (can_sell > 0) {
      maker_ask_ = place(kMaker, Side::Sell, tick(centre * (1 + m_.maker_half_spread)), can_sell,
                         OrderType::PostOnly)
                       .first;
    }
  }

  void execute_parent() {
    const int elapsed = minute_ - m_.parent_start;
    if (elapsed < 0 || bought_ >= m_.parent_qty) return;
    if (elapsed == 0) arrival_value_ = value_;
    const Qty left = m_.parent_qty - bought_;
    const auto market = [&](Qty qty) {
      if (qty > 0) place(kBrand, Side::Buy, 0, qty, OrderType::Market);
    };
    const bool deadline = elapsed >= m_.parent_minutes;
    const double progress = std::min(1.0, (elapsed + 1.0) / m_.parent_minutes);
    const auto scheduled = static_cast<Qty>(std::ceil(progress * m_.parent_qty));

    if (execution_ == Execution::Immediate || deadline) {
      cancel(kBrand, brand_bid_);
      market(left);
    } else if (execution_ == Execution::Twap) {
      if (scheduled > bought_) market(scheduled - bought_);
    } else {
      // Rest one tick above the best bid, and cross only to catch up when 5% behind.
      cancel(kBrand, brand_bid_);
      const Qty allowed_lag = m_.parent_qty / 20;
      if (scheduled > bought_ + allowed_lag) market(scheduled - bought_ - allowed_lag);
      if (bought_ >= m_.parent_qty) return;
      const Price bid = engine_.book(0).best(Side::Buy);
      if (bid == kNoPrice) return;
      const Qty show = std::min(m_.parent_qty - bought_, 2 * allowed_lag);
      brand_bid_ = place(kBrand, Side::Buy, bid + 1, show, OrderType::PostOnly).first;
    }
  }

  struct Expiry {
    double at;
    OrderId id;
    ParticipantId owner;
    bool operator<(const Expiry& o) const { return at > o.at; }  // soonest on top
  };

  const Model& m_;
  const Niche& niche_;
  std::mt19937_64 value_rng_, crowd_rng_;
  bool has_maker_;
  Execution execution_;
  Engine engine_;
  double value_;
  double belief_ = 0;
  int minute_ = 0;
  std::uint64_t token_ = 0;
  std::uint32_t next_trader_ = 0;
  std::priority_queue<Expiry> expiries_;
  OrderId maker_bid_ = 0, maker_ask_ = 0, brand_bid_ = 0;
  double impatient_wanted_ = 0, impatient_filled_ = 0, impatient_cost_ = 0;
  Qty bought_ = 0;
  double spent_ = 0, arrival_value_ = 0;
};

std::vector<DayResult> run_days(const Model& model, const Niche& niche, int days, bool maker,
                                Execution execution) {
  std::vector<DayResult> results(static_cast<std::size_t>(days));
  std::atomic<std::size_t> next{0};
  std::vector<std::jthread> workers;
  for (unsigned w = 0; w < std::max(1u, std::thread::hardware_concurrency()); ++w) {
    workers.emplace_back([&] {
      for (std::size_t d = next++; d < results.size(); d = next++) {
        results[d] = Day(model, niche, d + 1, maker, execution).run();
      }
    });
  }
  workers.clear();  // joins
  return results;
}

// Mean and 95% confidence half-width of field(day), over all days.
std::string summary(std::size_t days, const std::function<double(std::size_t)>& field) {
  double sum = 0;
  double squares = 0;
  for (std::size_t d = 0; d < days; ++d) sum += field(d);
  const double n = static_cast<double>(days);
  const double mean = sum / n;
  for (std::size_t d = 0; d < days; ++d) squares += (field(d) - mean) * (field(d) - mean);
  const double half = 1.96 * std::sqrt(squares / (n - 1) / n);
  char text[64];
  std::snprintf(text, sizeof text, "%8.2f ± %-6.2f", mean, half);
  return text;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args(argc, argv,
                  "cx_simulate [--days 1000] [--niche FASHION] [--data data/niches.csv]");
  const auto days = static_cast<int>(args.number("--days", 1000));
  const std::string wanted = args.text("--niche", "FASHION");
  const auto niches = load_niches(args.text("--data", "data/niches.csv"));
  const auto niche =
      std::find_if(niches.begin(), niches.end(), [&](const Niche& n) { return n.name == wanted; });
  if (niche == niches.end() || days < 2) {
    std::fprintf(stderr, "unknown niche, or fewer than 2 days\n");
    return 1;
  }
  const Model model;
  const auto n = static_cast<std::size_t>(days);
  std::printf("%s, %d simulated days, mean ± 95%% confidence interval\n\n", wanted.c_str(), days);

  const auto without = run_days(model, *niche, days, false, Execution::None);
  const auto with = run_days(model, *niche, days, true, Execution::None);
  std::printf("1. Agency as market maker\n");
  std::printf("%-34s %-18s %-18s %-18s\n", "", "without", "with", "difference");
  const auto row = [&](const char* name, double DayResult::*f) {
    std::printf("%-34s %s  %s  %s\n", name,
                summary(n, [&](auto d) { return without[d].*f; }).c_str(),
                summary(n, [&](auto d) { return with[d].*f; }).c_str(),
                summary(n, [&](auto d) { return with[d].*f - without[d].*f; }).c_str());
  };
  row("quoted spread, %", &DayResult::spread_pct);
  row("time with both sides quoted, %", &DayResult::two_sided_pct);
  row("market orders filled, %", &DayResult::impatient_fill_pct);
  row("market order cost vs value, %", &DayResult::impatient_cost_pct);
  std::printf("%-34s %-18s %s\n", "agency profit per day, GBP", "",
              summary(n, [&](auto d) { return with[d].maker_pnl; }).c_str());

  std::printf("\n2. Buying %u,000 views (cost vs fair value at the start, %%)\n",
              model.parent_qty / 10);
  const auto immediate = run_days(model, *niche, days, true, Execution::Immediate);
  const auto twap = run_days(model, *niche, days, true, Execution::Twap);
  const auto passive = run_days(model, *niche, days, true, Execution::Passive);
  const auto line = [&](const char* name, const std::vector<DayResult>& r) {
    std::printf("%-34s cost %s  filled %s  vs immediate %s\n", name,
                summary(n, [&](auto d) { return r[d].shortfall_pct; }).c_str(),
                summary(n, [&](auto d) { return r[d].parent_filled_pct; }).c_str(),
                summary(n, [&](auto d) {
                  return r[d].shortfall_pct - immediate[d].shortfall_pct;
                }).c_str());
  };
  line("all at once", immediate);
  line("evenly over 4 hours (TWAP)", twap);
  line("resting bids, crossing if late", passive);
}
