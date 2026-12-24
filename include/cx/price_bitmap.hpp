// Which price levels are non-empty, as a two-level bitmap.
//
// Finding the best price is one or two "find first set bit" instructions, however
// far apart the occupied levels are. 64 words of 64 bits cover 4096 ticks; one root
// word says which of those 64 words are non-zero.
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

#include "cx/types.hpp"

namespace cx {

class PriceBitmap {
 public:
  void set(Price p) {
    leaf_[word(p)] |= bit(p);
    root_ |= std::uint64_t{1} << word(p);
  }

  void clear(Price p) {
    leaf_[word(p)] &= ~bit(p);
    if (leaf_[word(p)] == 0) root_ &= ~(std::uint64_t{1} << word(p));
  }

  bool test(Price p) const { return (leaf_[word(p)] & bit(p)) != 0; }

  Price lowest() const {
    if (root_ == 0) return kNoPrice;
    const auto w = static_cast<std::size_t>(std::countr_zero(root_));
    return join(w, std::countr_zero(leaf_[w]));
  }

  Price highest() const {
    if (root_ == 0) return kNoPrice;
    const auto w = static_cast<std::size_t>(63 - std::countl_zero(root_));
    return join(w, 63 - std::countl_zero(leaf_[w]));
  }

  // Closest occupied price strictly above / below p.
  Price next_above(Price p) const {
    const std::size_t w = word(p);
    if (const std::uint64_t rest = leaf_[w] & above(p & 63)) return join(w, std::countr_zero(rest));
    const std::uint64_t words = root_ & above(static_cast<int>(w));
    if (words == 0) return kNoPrice;
    const auto next = static_cast<std::size_t>(std::countr_zero(words));
    return join(next, std::countr_zero(leaf_[next]));
  }

  Price next_below(Price p) const {
    const std::size_t w = word(p);
    if (const std::uint64_t rest = leaf_[w] & (bit(p) - 1)) {
      return join(w, 63 - std::countl_zero(rest));
    }
    const std::uint64_t words = root_ & ((std::uint64_t{1} << w) - 1);
    if (words == 0) return kNoPrice;
    const auto next = static_cast<std::size_t>(63 - std::countl_zero(words));
    return join(next, 63 - std::countl_zero(leaf_[next]));
  }

 private:
  static_assert(kNumTicks == 64 * 64);

  static std::size_t word(Price p) { return static_cast<std::size_t>(p) >> 6; }
  static std::uint64_t bit(Price p) { return std::uint64_t{1} << (p & 63); }
  // Mask of the bits strictly above i. Two shifts, because shifting by 64 is undefined.
  static std::uint64_t above(int i) { return (~std::uint64_t{0} << i) << 1; }
  static Price join(std::size_t w, int b) { return static_cast<Price>(w * 64) + b; }

  std::array<std::uint64_t, 64> leaf_{};
  std::uint64_t root_ = 0;
};

}  // namespace cx
