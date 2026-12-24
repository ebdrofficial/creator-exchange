#include "cx/market.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace cx {

Qty Niche::sample_lots(std::mt19937_64& rng) const {
  const double u = std::clamp(std::uniform_real_distribution<>(0, 1)(rng), kQuantiles.front(),
                              kQuantiles.back());
  std::size_t i = 0;
  while (i + 2 < kQuantiles.size() && u > kQuantiles[i + 1]) ++i;
  // Interpolate in log space: view counts span several orders of magnitude.
  const double t = (u - kQuantiles[i]) / (kQuantiles[i + 1] - kQuantiles[i]);
  const double v = std::exp(std::log(views[i]) * (1 - t) + std::log(views[i + 1]) * t);
  return static_cast<Qty>(std::max(1.0, std::round(v / 100)));
}

std::vector<Niche> load_niches(const std::string& csv_path) {
  std::ifstream file(csv_path);
  if (!file) throw std::runtime_error("cannot open " + csv_path);
  std::vector<Niche> niches;
  std::string line;
  std::getline(file, line);  // header
  while (std::getline(file, line)) {
    std::replace(line.begin(), line.end(), ',', ' ');
    std::istringstream row(line);
    Niche n;
    row >> n.name >> n.creators;
    for (double& v : n.views) row >> v;
    if (!row || n.views.front() <= 0) throw std::runtime_error("bad row in " + csv_path);
    niches.push_back(n);
  }
  if (niches.empty()) throw std::runtime_error("no niches in " + csv_path);
  return niches;
}

std::string instrument_name(const std::vector<Niche>& niches, InstrumentId i) {
  return niches[i / kWeeks].name + "-W" + std::to_string(i % kWeeks + 1);
}

}  // namespace cx
