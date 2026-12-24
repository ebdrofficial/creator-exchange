// A second matching engine, written for obviousness instead of speed.
//
// It shares no code with the real engine beyond the Command and Event structs, and
// solves the hard parts a different way: orders live in one flat list, reservations
// are recounted from scratch every time, fill-or-kill is decided by trying it on a
// copy of the whole engine, and auctions try every price. The fuzz tests run both on
// the same commands and demand the same events.
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "cx/engine.hpp"

namespace cx::testing {

class ReferenceEngine {
 public:
  explicit ReferenceEngine(const EngineConfig& config)
      : config_(config),
        phase_(config.instruments, Phase::Auction),
        last_(config.instruments, kNoPrice) {}

  std::vector<Event> apply(const Command& c) {
    out_.clear();
    switch (c.type) {
      case CommandType::New: submit(c); break;
      case CommandType::Cancel: cancel(c); break;
      case CommandType::Replace: replace(c); break;
      case CommandType::CancelAll: cancel_all(c); break;
      case CommandType::SetPhase: set_phase(c); break;
      case CommandType::DepositCash:
      case CommandType::DepositLots: deposit(c); break;
    }
    return out_;
  }

  std::int64_t cash(ParticipantId p) const { return get(cash_, p); }
  std::int64_t lots(ParticipantId p, InstrumentId i) const { return get(lots_, std::pair{p, i}); }
  std::size_t open_orders() const { return book_.size(); }

 private:
  struct Resting {
    OrderId id;
    std::uint64_t token;
    std::uint64_t queue;    // when it last joined the back of its price level
    std::uint64_t arrival;  // when it was first placed
    ParticipantId owner;
    InstrumentId instrument;
    Side side;
    Price price;
    Qty visible, hidden, peak;
    Stp stp;
    bool post_only;
    Qty open() const { return visible + hidden; }
  };

  template <class M, class K>
  static std::int64_t get(const M& m, const K& k) {
    const auto it = m.find(k);
    return it == m.end() ? 0 : it->second;
  }

  static bool tradable(Side side, Price limit, Price other) {
    return side == Side::Buy ? other <= limit : other >= limit;
  }

  std::int64_t available(ParticipantId p, InstrumentId i, Side side) const {
    std::int64_t left = side == Side::Buy ? cash(p) : lots(p, i);
    for (const Resting& r : book_) {
      if (r.owner != p || r.side != side) continue;
      if (side == Side::Buy)
        left -= std::int64_t{r.price} * r.open();
      else if (r.instrument == i)
        left -= r.open();
    }
    return left;
  }
  static std::int64_t cost(Side side, Price price, Qty qty) {
    return side == Side::Buy ? std::int64_t{price} * qty : std::int64_t{qty};
  }

  // The order first in line on a side: best price, then longest in the queue.
  std::optional<std::size_t> front(InstrumentId i, Side side) const {
    std::optional<std::size_t> best;
    for (std::size_t k = 0; k < book_.size(); ++k) {
      const Resting& r = book_[k];
      if (r.instrument != i || r.side != side) continue;
      if (!best) {
        best = k;
        continue;
      }
      const Resting& b = book_[*best];
      const bool better = side == Side::Buy ? r.price > b.price : r.price < b.price;
      if (better || (r.price == b.price && r.queue < b.queue)) best = k;
    }
    return best;
  }

  void submit(const Command& c) {
    if (c.instrument >= config_.instruments) return reject(c, Reason::UnknownInstrument);
    if (c.participant >= config_.participants) return reject(c, Reason::UnknownParticipant);
    const Phase phase = phase_[c.instrument];
    if (phase == Phase::Halted) return reject(c, Reason::BadPhase);
    if (phase == Phase::Auction && c.order_type != OrderType::Limit)
      return reject(c, Reason::BadPhase);
    const bool rests = c.order_type == OrderType::Limit || c.order_type == OrderType::PostOnly;
    if (c.qty == 0 || c.qty > config_.max_order_qty || c.peak > c.qty || (!rests && c.peak != 0))
      return reject(c, Reason::BadQuantity);

    const Side other = c.side == Side::Buy ? Side::Sell : Side::Buy;
    const auto touch = front(c.instrument, other);
    Price limit = c.price;
    if (c.order_type == OrderType::Market) {
      if (!touch) return reject(c, Reason::NoLiquidity);
      limit = book_[*touch].price + (c.side == Side::Buy ? 1 : -1) * config_.market_collar;
      limit = std::max(1, std::min(4095, limit));
    }
    if (limit < 1 || limit > 4095) return reject(c, Reason::BadPrice);
    if (available(c.participant, c.instrument, c.side) < cost(c.side, limit, c.qty))
      return reject(c, c.side == Side::Buy ? Reason::InsufficientFunds : Reason::InsufficientLots);
    if (c.order_type == OrderType::PostOnly && touch &&
        tradable(c.side, limit, book_[*touch].price))
      return reject(c, Reason::WouldCross);
    if (c.order_type == OrderType::Fok) {
      ReferenceEngine trial = *this;
      ++trial.config_.max_open_orders;  // a full engine is a separate check, below
      Command ioc = c;
      ioc.order_type = OrderType::Ioc;
      std::uint64_t filled = 0;
      for (const Event& e : trial.apply(ioc))
        if (e.type == EventType::Trade) filled += e.qty;
      if (filled < c.qty) return reject(c, Reason::NotFillable);
    }
    if (book_.size() >= config_.max_open_orders) return reject(c, Reason::EngineFull);

    enter({next_id_++, c.token, 0, clock_++, c.participant, c.instrument, c.side, limit, c.qty, 0,
           c.peak, c.stp, c.order_type == OrderType::PostOnly},
          rests);
  }

  void enter(Resting o, bool rests) {
    emit(o, EventType::Accepted);
    Reason leftover = rests ? Reason::None : Reason::Unfilled;
    const Side other = o.side == Side::Buy ? Side::Sell : Side::Buy;
    while (phase_[o.instrument] == Phase::Continuous && o.visible > 0) {
      const auto k = front(o.instrument, other);
      if (!k || !tradable(o.side, o.price, book_[*k].price)) break;
      Resting& m = book_[*k];
      if (m.owner == o.owner) {
        if (o.stp == Stp::CancelIncoming) {
          leftover = Reason::SelfTrade;
          break;
        }
        take_out(*k, Reason::SelfTrade);
        continue;
      }
      const Qty qty = std::min(m.visible, o.visible);
      m.visible -= qty;
      o.visible -= qty;
      exchange(m, o, m.price, qty);
      after_fill(m.id);
    }
    if (o.visible == 0) return;
    if (leftover != Reason::None) {
      Event& e = emit(o, EventType::Removed);
      e.leaves = 0;
      e.reason = leftover;
      return;
    }
    if (o.peak != 0) {
      const Qty all = o.visible;
      o.visible = std::min(o.peak, all);
      o.hidden = all - o.visible;
    }
    o.queue = clock_++;
    book_.push_back(o);
    emit(o, EventType::Rested);
  }

  void exchange(const Resting& a, const Resting& b, Price price, Qty qty) {
    const Resting& buyer = a.side == Side::Buy ? a : b;
    const Resting& seller = a.side == Side::Buy ? b : a;
    cash_[buyer.owner] -= std::int64_t{price} * qty;
    cash_[seller.owner] += std::int64_t{price} * qty;
    lots_[{buyer.owner, a.instrument}] += qty;
    lots_[{seller.owner, a.instrument}] -= qty;
    last_[a.instrument] = price;
    Event& e = emit(a, EventType::Trade);
    e.price = price;
    e.qty = qty;
    e.contra_token = b.token;
    e.contra_owner = b.owner;
    e.contra_leaves = b.open();
  }

  void after_fill(OrderId id) {
    const auto it =
        std::find_if(book_.begin(), book_.end(), [&](const Resting& r) { return r.id == id; });
    if (it->visible > 0) return;
    if (it->hidden == 0) {
      book_.erase(it);
      return;
    }
    it->visible = std::min(it->peak, it->hidden);
    it->hidden -= it->visible;
    it->queue = clock_++;
    emit(*it, EventType::Rested);
  }

  void take_out(std::size_t k, Reason why) {
    const Resting r = book_[k];
    book_.erase(book_.begin() + static_cast<std::ptrdiff_t>(k));
    Event& e = emit(r, EventType::Removed);
    e.qty = r.open();
    e.leaves = 0;
    e.reason = why;
    e.was_resting = true;
  }

  std::optional<std::size_t> owned(const Command& c) const {
    for (std::size_t k = 0; k < book_.size(); ++k)
      if (book_[k].id == c.order && book_[k].owner == c.participant) return k;
    return std::nullopt;
  }

  void cancel(const Command& c) {
    const auto k = owned(c);
    if (!k) return reject(c, Reason::UnknownOrder);
    take_out(*k, Reason::Requested);
  }

  void replace(const Command& c) {
    const auto k = owned(c);
    if (!k) return reject(c, Reason::UnknownOrder);
    Resting& r = book_[*k];
    if (c.qty == 0 || c.qty > config_.max_order_qty) return reject(c, Reason::BadQuantity);
    if (c.price < 1 || c.price > 4095) return reject(c, Reason::BadPrice);
    if (c.price == r.price && c.qty <= r.open()) {
      const Qty shown = r.visible;
      r.visible = std::min(r.visible, c.qty);
      r.hidden = c.qty - r.visible;
      emit(r, EventType::Reduced).qty = shown - r.visible;
      return;
    }
    if (phase_[r.instrument] == Phase::Halted) return reject(c, Reason::BadPhase);
    if (available(r.owner, r.instrument, r.side) + cost(r.side, r.price, r.open()) <
        cost(r.side, c.price, c.qty))
      return reject(c, r.side == Side::Buy ? Reason::InsufficientFunds : Reason::InsufficientLots);
    if (r.post_only && phase_[r.instrument] == Phase::Continuous) {
      const auto touch = front(r.instrument, r.side == Side::Buy ? Side::Sell : Side::Buy);
      if (touch && tradable(r.side, c.price, book_[*touch].price))
        return reject(c, Reason::WouldCross);
    }
    Resting n = r;
    take_out(*k, Reason::Replaced);
    n.id = next_id_++;
    n.token = c.token;
    n.arrival = clock_++;
    n.price = c.price;
    n.visible = c.qty;
    n.hidden = 0;
    n.peak = std::min(n.peak, c.qty);
    enter(n, true);
  }

  void cancel_all(const Command& c) {
    if (c.participant >= config_.participants) return reject(c, Reason::UnknownParticipant);
    while (true) {  // newest first
      std::optional<std::size_t> newest;
      for (std::size_t k = 0; k < book_.size(); ++k)
        if (book_[k].owner == c.participant &&
            (!newest || book_[k].arrival > book_[*newest].arrival))
          newest = k;
      if (!newest) return;
      take_out(*newest, Reason::Requested);
    }
  }

  void set_phase(const Command& c) {
    if (c.instrument >= config_.instruments) return reject(c, Reason::UnknownInstrument);
    Price price = kNoPrice;
    std::int64_t volume = 0;
    if (c.phase == Phase::Continuous) {
      std::int64_t best_gap = 0, best_distance = 0;
      for (Price p = 1; p <= 4095; ++p) {
        std::int64_t buys = 0, sells = 0;
        for (const Resting& r : book_) {
          if (r.instrument != c.instrument) continue;
          if (r.side == Side::Buy && r.price >= p) buys += r.open();
          if (r.side == Side::Sell && r.price <= p) sells += r.open();
        }
        const std::int64_t v = std::min(buys, sells);
        const std::int64_t gap = std::max(buys, sells) - v;
        const Price last = last_[c.instrument];
        const std::int64_t distance = last == kNoPrice ? 0 : (p > last ? p - last : last - p);
        // Lexicographic: more volume, then smaller gap, then closer, then lower price.
        if (v > 0 && std::tuple(-v, gap, distance) < std::tuple(-volume, best_gap, best_distance)) {
          price = p;
          volume = v;
          best_gap = gap;
          best_distance = distance;
        }
      }
      std::int64_t left = volume;
      while (left > 0) {
        Resting& b = book_[*front(c.instrument, Side::Buy)];
        Resting& s = book_[*front(c.instrument, Side::Sell)];
        const Qty qty = std::min(b.visible, s.visible);
        b.visible -= qty;
        s.visible -= qty;
        left -= qty;
        const OrderId buy = b.id, sell = s.id;
        exchange(b, s, price, qty);
        after_fill(buy);
        after_fill(sell);
      }
    }
    phase_[c.instrument] = c.phase;
    Event e;
    e.type = EventType::PhaseChanged;
    e.instrument = c.instrument;
    e.phase = c.phase;
    e.price = price;
    e.qty = static_cast<Qty>(volume);
    out_.push_back(e);
  }

  void deposit(const Command& c) {
    if (c.participant >= config_.participants) return reject(c, Reason::UnknownParticipant);
    const bool is_cash = c.type == CommandType::DepositCash;
    if (!is_cash && c.instrument >= config_.instruments)
      return reject(c, Reason::UnknownInstrument);
    std::int64_t& b = is_cash ? cash_[c.participant] : lots_[{c.participant, c.instrument}];
    if (c.amount <= 0 || c.amount > 1'000'000'000'000'000 - b)
      return reject(c, Reason::BadQuantity);
    b += c.amount;
    Event e;
    e.type = EventType::Deposited;
    e.token = c.token;
    e.owner = c.participant;
    e.instrument = c.instrument;
    out_.push_back(e);
  }

  Event& emit(const Resting& r, EventType type) {
    Event e;
    e.type = type;
    e.order = r.id;
    e.token = r.token;
    e.owner = r.owner;
    e.instrument = r.instrument;
    e.side = r.side;
    e.price = r.price;
    e.qty = r.visible;
    e.leaves = r.open();
    e.phase = phase_[r.instrument];
    out_.push_back(e);
    return out_.back();
  }

  void reject(const Command& c, Reason why) {
    Event e;
    e.type = EventType::Rejected;
    e.order = c.order;
    e.token = c.token;
    e.owner = c.participant;
    e.instrument = c.instrument;
    e.side = c.side;
    e.price = c.price;
    e.qty = c.qty;
    e.reason = why;
    out_.push_back(e);
  }

  EngineConfig config_;
  std::vector<Phase> phase_;
  std::vector<Price> last_;
  std::vector<Resting> book_;
  std::map<ParticipantId, std::int64_t> cash_;
  std::map<std::pair<ParticipantId, InstrumentId>, std::int64_t> lots_;
  std::uint64_t clock_ = 0;
  OrderId next_id_ = 1;
  std::vector<Event> out_;
};

}  // namespace cx::testing
