// Shows one instrument's book live in the terminal, built only from the public feed.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <string>
#include <thread>
#include <vector>

#include "args.hpp"
#include "cx/feed.hpp"
#include "cx/market.hpp"

namespace {

using namespace cx;

std::string row(const std::pair<const Price, std::uint64_t>& level, std::uint64_t biggest,
                const char* colour) {
  const auto width = static_cast<int>(40 * level.second / std::max<std::uint64_t>(biggest, 1));
  std::string bar;
  for (int i = 0; i < width; ++i) bar += "█";
  char text[256];
  std::snprintf(text, sizeof text, "  £%6.2f %10lu  %s%s\033[0m\n", level.first / 100.0,
                level.second * 100, colour, bar.c_str());
  return text;
}

std::string draw(const FeedBook& book, const std::string& name, std::size_t depth) {
  using Level = std::pair<const Price, std::uint64_t>;
  std::vector<Level> asks, bids;  // best first
  for (const auto& l : book.levels(Side::Sell)) {
    if (asks.size() == depth) break;
    asks.push_back(l);
  }
  const auto& all_bids = book.levels(Side::Buy);
  for (auto it = all_bids.rbegin(); it != all_bids.rend() && bids.size() < depth; ++it) {
    bids.push_back(*it);
  }
  std::uint64_t biggest = 0;
  for (const auto& l : asks) biggest = std::max(biggest, l.second);
  for (const auto& l : bids) biggest = std::max(biggest, l.second);

  std::string out = name + "    traded " + std::to_string(book.volume() * 100) + " views\n\n" +
                    "      CPM      views\n";
  for (auto it = asks.rbegin(); it != asks.rend(); ++it) out += row(*it, biggest, "\033[31m");
  char last[64] = "  -------\n";
  if (book.last_trade() != kNoPrice) {
    std::snprintf(last, sizeof last, "  ------- last £%.2f\n", book.last_trade() / 100.0);
  }
  out += last;
  for (const auto& l : bids) out += row(l, biggest, "\033[32m");
  return out;
}

}  // namespace

int main(int argc, char** argv) try {
  using Clock = std::chrono::steady_clock;
  const Args args(argc, argv,
                  "cx_viewer [--instrument 0] [--depth 10] [--once] [--feed-host 239.1.1.1]\n"
                  "          [--feed-port 9001] [--data data/niches.csv]");
  const auto niches = load_niches(args.text("--data", "data/niches.csv"));
  const std::size_t instruments = niches.size() * kWeeks;
  const std::size_t shown = args.number("--instrument", 0);
  if (shown >= instruments) throw std::runtime_error("no such instrument");
  const std::string name = instrument_name(niches, static_cast<InstrumentId>(shown));
  const std::size_t depth = args.number("--depth", 10);

  std::vector<FeedBook> books(instruments);
  FeedSubscriber feed({args.text("--feed-host", "239.1.1.1"),
                       static_cast<std::uint16_t>(args.number("--feed-port", 9001))},
                      [&](const wire::MdMessage& m) { books.at(m.instrument).apply(m); });
  auto next_frame = Clock::now();
  while (true) {
    if (feed.poll() == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
    if (Clock::now() < next_frame || !feed.in_sync()) continue;
    if (args.flag("--once")) {
      std::printf("%s", draw(books[shown], name, depth).c_str());
      return 0;
    }
    std::printf("\033[H\033[2J%s\n  message %lu, gaps repaired %lu\n",
                draw(books[shown], name, depth).c_str(), feed.next_seq() - 1, feed.gaps());
    std::fflush(stdout);
    next_frame = Clock::now() + std::chrono::milliseconds(100);
  }
} catch (const std::exception& e) {
  std::fprintf(stderr, "cx_viewer: %s\n", e.what());
  return 1;
}
