// What trades here: niches measured from real channels, and the instruments built on them.
#pragma once

#include <array>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "cx/types.hpp"

namespace cx {

// How many views a typical video gets, as quantiles over the creators in a niche.
// Aggregated from 1,186 YouTube channels by tools/calibrate.py.
struct Niche {
  static constexpr std::array<double, 5> kQuantiles = {0.10, 0.25, 0.50, 0.75, 0.90};

  std::string name;
  int creators = 0;
  std::array<double, 5> views{};

  // Draws a creator at random and returns their typical views, in lots (at least 1).
  // Draws outside the measured 10%-90% range are pulled in to its ends.
  Qty sample_lots(std::mt19937_64& rng) const;
};

std::vector<Niche> load_niches(const std::string& csv_path);

// One instrument is "views in one niche, delivered in one week".
inline constexpr std::uint32_t kWeeks = 4;
inline InstrumentId instrument_id(std::size_t niche, std::uint32_t week) {
  return static_cast<InstrumentId>(niche * kWeeks + week);
}
std::string instrument_name(const std::vector<Niche>& niches, InstrumentId i);

}  // namespace cx
