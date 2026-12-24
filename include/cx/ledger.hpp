// Pre-trade risk: nobody can trade money or views they do not have.
//
// Placing a buy order reserves its worst-case cost from the brand's cash. Placing a
// sell order reserves lots from the creator's deliverable views. Trades move cash
// one way and lots the other, so the totals across all participants never change.
#pragma once

#include <cstddef>
#include <vector>

#include "cx/types.hpp"

namespace cx {

struct Balance {
  std::int64_t total = 0;
  std::int64_t reserved = 0;
  std::int64_t available() const { return total - reserved; }
};

class Ledger {
 public:
  Ledger(std::uint32_t participants, std::uint32_t instruments)
      : instruments_(instruments),
        cash_(participants),
        lots_(std::size_t{participants} * instruments) {}

  Balance& cash(ParticipantId p) { return cash_[p]; }
  const Balance& cash(ParticipantId p) const { return cash_[p]; }
  Balance& lots(ParticipantId p, InstrumentId i) { return lots_[index(p, i)]; }
  const Balance& lots(ParticipantId p, InstrumentId i) const { return lots_[index(p, i)]; }

  // What an open order ties up: money for a buy, lots for a sell.
  static std::int64_t requirement(Side side, Price price, Qty qty) {
    return side == Side::Buy ? Money{price} * qty : std::int64_t{qty};
  }
  Balance& backing(ParticipantId p, InstrumentId i, Side side) {
    return side == Side::Buy ? cash(p) : lots(p, i);
  }

  void reserve(ParticipantId p, InstrumentId i, Side side, Price price, Qty qty) {
    backing(p, i, side).reserved += requirement(side, price, qty);
  }
  void unreserve(ParticipantId p, InstrumentId i, Side side, Price price, Qty qty) {
    backing(p, i, side).reserved -= requirement(side, price, qty);
  }

  // The buyer reserved at their limit but pays the trade price, so any price
  // improvement goes straight back to their available cash.
  void settle(ParticipantId buyer, Price buyer_limit, ParticipantId seller, InstrumentId i,
              Price price, Qty qty) {
    const Money value = Money{price} * qty;
    cash(buyer).reserved -= Money{buyer_limit} * qty;
    cash(buyer).total -= value;
    cash(seller).total += value;
    lots(seller, i).reserved -= qty;
    lots(seller, i).total -= qty;
    lots(buyer, i).total += qty;
  }

  std::uint32_t participants() const { return static_cast<std::uint32_t>(cash_.size()); }
  std::uint32_t instruments() const { return instruments_; }

 private:
  std::size_t index(ParticipantId p, InstrumentId i) const {
    return std::size_t{p} * instruments_ + i;
  }

  std::uint32_t instruments_;
  std::vector<Balance> cash_;
  std::vector<Balance> lots_;
};

}  // namespace cx
