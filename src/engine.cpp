// The engine's cold paths: auction pricing and self-checks.
#include "cx/engine.hpp"

#include <string>

namespace cx {

AuctionResult Engine::indicative_auction(InstrumentId i) const {
  const OrderBook& book = books_[i];
  const auto at = [](Price p) { return static_cast<std::size_t>(p); };

  // cumulative_buys_[p]: how much would be bought if the price were p.
  cumulative_buys_[at(kNumTicks)] = 0;
  for (Price p = kNumTicks - 1; p >= 0; --p) {
    cumulative_buys_[at(p)] = cumulative_buys_[at(p) + 1] + book.level(Side::Buy, p).total();
  }

  // Most volume wins. Ties go to the smallest leftover imbalance, then the price
  // closest to the last trade, then the lowest price.
  AuctionResult best;
  std::uint64_t best_gap = 0;
  Price best_distance = 0;
  std::uint64_t sells = 0;
  for (Price p = 1; p < kNumTicks; ++p) {
    sells += book.level(Side::Sell, p).total();
    const std::uint64_t buys = cumulative_buys_[at(p)];
    const std::uint64_t volume = std::min(buys, sells);
    if (volume == 0 || volume < best.volume) continue;
    const std::uint64_t gap = std::max(buys, sells) - volume;
    const Price distance = book.last_trade == kNoPrice ? 0 : std::abs(p - book.last_trade);
    if (volume > best.volume || gap < best_gap || (gap == best_gap && distance < best_distance)) {
      best = {p, volume};
      best_gap = gap;
      best_distance = distance;
    }
  }
  return best;
}

std::uint64_t Engine::state_hash() const {
  std::uint64_t h = 0xcbf29ce484222325;  // FNV-1a, a word at a time
  const auto mix = [&h](auto value) {
    h ^= static_cast<std::uint64_t>(value);
    h *= 0x100000001b3;
    h ^= h >> 32;
  };
  for (const OrderBook& book : books_) {
    mix(book.phase);
    mix(book.last_trade);
    for (const Side side : {Side::Buy, Side::Sell}) {
      for (Price p = book.best(side); p != kNoPrice; p = book.next_worse(side, p)) {
        for (Slot s = book.level(side, p).head; s != kNil; s = pool_[s].next) {
          const Order& o = pool_[s];
          mix(pool_.id(s));
          mix(o.token);
          mix(o.price);
          mix(o.visible);
          mix(o.hidden);
          mix(o.peak);
          mix(o.owner);
        }
      }
    }
  }
  for (ParticipantId p = 0; p < ledger_.participants(); ++p) {
    mix(ledger_.cash(p).total);
    mix(ledger_.cash(p).reserved);
    for (std::uint32_t i = 0; i < ledger_.instruments(); ++i) {
      mix(ledger_.lots(p, static_cast<InstrumentId>(i)).total);
      mix(ledger_.lots(p, static_cast<InstrumentId>(i)).reserved);
    }
  }
  return h;
}

std::optional<std::string> Engine::find_corruption() const {
  Ledger expected(ledger_.participants(), ledger_.instruments());
  std::uint32_t live = 0;

  for (std::size_t b = 0; b < books_.size(); ++b) {
    const OrderBook& book = books_[b];
    const auto instrument = static_cast<InstrumentId>(b);
    const std::string where = "book " + std::to_string(b) + ": ";

    const Price bid = book.best(Side::Buy);
    const Price ask = book.best(Side::Sell);
    if (book.phase == Phase::Continuous && bid != kNoPrice && ask != kNoPrice && bid >= ask) {
      return where + "crossed during continuous trading";
    }

    for (const Side side : {Side::Buy, Side::Sell}) {
      for (Price p = 0; p < kNumTicks; ++p) {
        const Level& lvl = book.level(side, p);
        if (book.prices(side).test(p) != (lvl.count > 0)) return where + "bitmap out of step";
        std::uint64_t visible = 0;
        std::uint64_t hidden = 0;
        std::uint32_t count = 0;
        Slot prev = kNil;
        for (Slot s = lvl.head; s != kNil; prev = s, s = pool_[s].next) {
          const Order& o = pool_[s];
          if (!o.live || o.price != p || o.side != side || o.instrument != instrument) {
            return where + "order in the wrong queue";
          }
          if (o.prev != prev) return where + "broken queue links";
          if (o.visible == 0) return where + "order with nothing showing";
          visible += o.visible;
          hidden += o.hidden;
          ++count;
          expected.reserve(o.owner, instrument, side, p, o.open());
        }
        if (lvl.tail != prev) return where + "wrong queue tail";
        if (visible != lvl.visible || hidden != lvl.hidden || count != lvl.count) {
          return where + "level totals out of step";
        }
        live += count;
      }
    }
  }
  if (live != pool_.live_count()) return "orders leaked from the pool";

  std::uint32_t owned = 0;
  for (ParticipantId p = 0; p < ledger_.participants(); ++p) {
    for (Slot s = owner_head_[p]; s != kNil; s = pool_[s].owner_next) {
      if (!pool_[s].live || pool_[s].owner != p) return "broken owner list";
      ++owned;
    }
    const Balance& cash = ledger_.cash(p);
    if (cash.reserved != expected.cash(p).reserved) return "cash reservation out of step";
    if (cash.available() < 0) return "participant spent more than its budget";
    for (std::uint32_t i = 0; i < ledger_.instruments(); ++i) {
      const Balance& lots = ledger_.lots(p, static_cast<InstrumentId>(i));
      if (lots.reserved != expected.lots(p, static_cast<InstrumentId>(i)).reserved) {
        return "lot reservation out of step";
      }
      if (lots.available() < 0) return "participant sold views it does not have";
    }
  }
  if (owned != live) return "owner lists out of step with the books";
  return std::nullopt;
}

}  // namespace cx
