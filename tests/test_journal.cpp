#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "cx/journal.hpp"
#include "random_commands.hpp"

namespace cx {
namespace {

constexpr EngineConfig kConfig{.instruments = 2, .participants = 5, .max_open_orders = 512};
constexpr auto kIgnore = [](const Event&) {};
constexpr std::uintmax_t kHeader = 64;
constexpr std::uintmax_t kRecord = 64;

class JournalTest : public ::testing::Test {
 protected:
  void SetUp() override { std::filesystem::remove(path_); }
  void TearDown() override { std::filesystem::remove(path_); }

  // Runs n random commands through a journalled engine; returns the state after each.
  std::vector<std::uint64_t> record(int n) {
    Engine engine(kConfig);
    Journal journal(path_, kConfig, Durability::Process, [](const Command&) { FAIL(); });
    testing::RandomCommands commands(7, kConfig);
    std::vector<std::uint64_t> hashes{engine.state_hash()};
    for (int i = 0; i < n; ++i) {
      const Command c = commands.next();
      journal.append(c);
      journal.commit();
      engine.apply(c, kIgnore);
      hashes.push_back(engine.state_hash());
    }
    return hashes;
  }

  struct Recovered {
    std::uint64_t commands, hash;
  };
  Recovered recover(const EngineConfig& config = kConfig) {
    Engine engine(config);
    Journal journal(path_, config, Durability::Process,
                    [&](const Command& c) { engine.apply(c, kIgnore); });
    return {journal.size(), engine.state_hash()};
  }

  void flip_byte(std::uintmax_t at) {
    std::fstream f(path_, std::ios::in | std::ios::out | std::ios::binary);
    f.seekg(static_cast<std::streamoff>(at));
    const char c = static_cast<char>(f.get() ^ 0x40);
    f.seekp(static_cast<std::streamoff>(at));
    f.put(c);
  }

  std::string path_ = (std::filesystem::temp_directory_path() /
                       ("cx_test_" + std::to_string(::getpid()) + ".journal"))
                          .string();
};

TEST_F(JournalTest, ReplayRebuildsTheExactState) {
  const auto hashes = record(20'000);
  const Recovered r = recover();
  EXPECT_EQ(r.commands, 20'000u);
  EXPECT_EQ(r.hash, hashes.back());
}

TEST_F(JournalTest, ACrashAtAnyByteRecoversTheLastWholeCommand) {
  const auto hashes = record(300);
  // Cut the file at every length through the last three records.
  for (std::uintmax_t cut = 1; cut <= 3 * kRecord; ++cut) {
    std::filesystem::resize_file(path_, kHeader + 300 * kRecord - cut);
    const Recovered r = recover();
    const std::uintmax_t whole = 300 - (cut + kRecord - 1) / kRecord;
    ASSERT_EQ(r.commands, whole);
    ASSERT_EQ(r.hash, hashes[whole]);
    std::filesystem::remove(path_);
    record(300);
  }
}

TEST_F(JournalTest, ContinuesAfterATornWrite) {
  record(10);
  std::filesystem::resize_file(path_, kHeader + 10 * kRecord - 5);
  {
    Journal journal(path_, kConfig, Durability::Disk, [](const Command&) {});
    EXPECT_EQ(journal.size(), 9u);
    journal.append({.token = 99});
    journal.commit();
  }
  std::uint64_t last_token = 0;
  Journal journal(path_, kConfig, Durability::Process,
                  [&](const Command& c) { last_token = c.token; });
  EXPECT_EQ(journal.size(), 10u);
  EXPECT_EQ(last_token, 99u);
}

TEST_F(JournalTest, RefusesToSkipDamagedHistory) {
  record(10);
  flip_byte(kHeader + 4 * kRecord + 20);
  EXPECT_THROW(recover(), std::runtime_error);
}

TEST_F(JournalTest, ADamagedFinalRecordIsTreatedAsUnfinished) {
  const auto hashes = record(10);
  flip_byte(kHeader + 9 * kRecord + 20);
  const Recovered r = recover();
  EXPECT_EQ(r.commands, 9u);
  EXPECT_EQ(r.hash, hashes[9]);
}

TEST_F(JournalTest, RefusesADifferentConfiguration) {
  record(10);
  EngineConfig other = kConfig;
  other.market_collar = 1;  // would replay market orders differently
  EXPECT_THROW(recover(other), std::runtime_error);
}

}  // namespace
}  // namespace cx
