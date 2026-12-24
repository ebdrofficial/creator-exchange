// Latency histogram with a fixed memory cost and at most ~1.6% error per value.
//
// Values below 64 get a bucket each. Above that, every power of two is split into 64
// equal buckets, so the error scales with the value (the idea behind HdrHistogram).
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace cx {

class Histogram {
 public:
  void add(std::uint64_t v) {
    ++counts_[bucket(v)];
    ++total_;
    max_ = std::max(max_, v);
  }

  // Upper edge of the bucket holding the q-th quantile, q in [0, 1].
  std::uint64_t quantile(double q) const {
    if (total_ == 0) return 0;
    const auto rank = static_cast<std::uint64_t>(q * static_cast<double>(total_ - 1)) + 1;
    std::uint64_t seen = 0;
    for (std::size_t b = 0; b < counts_.size(); ++b) {
      seen += counts_[b];
      if (seen >= rank) return std::min(upper_edge(b), max_);
    }
    return max_;
  }

  std::uint64_t max() const { return max_; }
  std::uint64_t count() const { return total_; }

 private:
  static constexpr int kBits = 6;
  static constexpr std::size_t kSub = std::size_t{1} << kBits;

  static std::size_t bucket(std::uint64_t v) {
    if (v < kSub) return static_cast<std::size_t>(v);
    const int shift = std::bit_width(v) - 1 - kBits;
    return kSub * static_cast<std::size_t>(shift) + static_cast<std::size_t>(v >> shift);
  }
  static std::uint64_t upper_edge(std::size_t b) {
    if (b < kSub) return b;
    const std::size_t shift = b / kSub - 1;
    const std::uint64_t base = b - kSub * shift;
    return ((base + 1) << shift) - 1;
  }

  std::array<std::uint64_t, kSub * (64 - kBits + 1)> counts_{};
  std::uint64_t total_ = 0;
  std::uint64_t max_ = 0;
};

}  // namespace cx
