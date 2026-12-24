#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "cx/crc32c.hpp"
#include "cx/histogram.hpp"
#include "cx/order_pool.hpp"
#include "cx/price_bitmap.hpp"
#include "cx/spsc_ring.hpp"

namespace cx {
namespace {

TEST(PriceBitmap, AgreesWithAnOrderedSet) {
  std::mt19937 rng(1);
  PriceBitmap map;
  std::set<Price> set;
  // Few live prices, clustered round word boundaries, where off-by-one bugs live.
  const auto pick = [&] {
    const Price anchor = static_cast<Price>(rng() % 65) * 64;
    return std::clamp(anchor + static_cast<Price>(rng() % 5) - 2, 0, kNumTicks - 1);
  };
  for (int i = 0; i < 200'000; ++i) {
    const Price p = pick();
    if (rng() % 2 == 0 && set.size() < 12) {
      map.set(p);
      set.insert(p);
    } else {
      map.clear(p);
      set.erase(p);
    }
    const Price q = pick();
    const auto above = set.upper_bound(q);
    const auto below = set.lower_bound(q);
    ASSERT_EQ(map.lowest(), set.empty() ? kNoPrice : *set.begin());
    ASSERT_EQ(map.highest(), set.empty() ? kNoPrice : *set.rbegin());
    ASSERT_EQ(map.next_above(q), above == set.end() ? kNoPrice : *above);
    ASSERT_EQ(map.next_below(q), below == set.begin() ? kNoPrice : *std::prev(below));
    ASSERT_EQ(map.test(q), set.contains(q));
  }
}

TEST(OrderPool, StaleIdsNeverResolve) {
  OrderPool pool(2);
  const Slot a = pool.allocate();
  const OrderId old_id = pool.id(a);
  EXPECT_EQ(pool.find(old_id), a);
  pool.release(a);
  EXPECT_EQ(pool.find(old_id), kNil);
  const Slot b = pool.allocate();
  ASSERT_EQ(b, a) << "the slot should be reused straight away";
  EXPECT_NE(pool.id(b), old_id);
  EXPECT_EQ(pool.find(old_id), kNil);
  EXPECT_EQ(pool.find(0), kNil);
  EXPECT_EQ(pool.find(~OrderId{0}), kNil);
  pool.allocate();
  EXPECT_TRUE(pool.full());
}

TEST(SpscRing, KeepsOrderAcrossThreads) {
  constexpr std::uint64_t kCount = 1'000'000;
  SpscRing<std::uint64_t> ring(64);
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kCount; ++i) {
      while (!ring.try_push(i)) std::this_thread::yield();
    }
  });
  bool in_order = true;
  for (std::uint64_t i = 0; i < kCount; ++i) {
    std::uint64_t got = 0;
    while (!ring.try_pop(got)) std::this_thread::yield();
    in_order &= got == i;
  }
  producer.join();
  EXPECT_TRUE(in_order);
}

TEST(SpscRing, ReportsFullAndEmpty) {
  SpscRing<int> ring(2);
  int out = 0;
  EXPECT_FALSE(ring.try_pop(out));
  EXPECT_TRUE(ring.try_push(1));
  EXPECT_TRUE(ring.try_push(2));
  EXPECT_FALSE(ring.try_push(3));
  EXPECT_TRUE(ring.try_pop(out));
  EXPECT_EQ(out, 1);
  EXPECT_TRUE(ring.try_push(3));
}

TEST(Crc32c, MatchesThePublishedCheckValue) {
  EXPECT_EQ(crc32c("123456789", 9), 0xE3069283u);
  EXPECT_EQ(crc32c_table("123456789", 9), 0xE3069283u);
}

TEST(Histogram, QuantilesAreWithinOneBucket) {
  std::mt19937_64 rng(3);
  std::vector<std::uint64_t> values;
  Histogram h;
  for (int i = 0; i < 100'000; ++i) {
    values.push_back(std::uint64_t{1} << (rng() % 40) | (rng() % 1000));
    h.add(values.back());
  }
  std::sort(values.begin(), values.end());
  for (const double q : {0.0, 0.5, 0.9, 0.99, 0.999, 1.0}) {
    const auto exact = static_cast<double>(
        values[static_cast<std::size_t>(q * static_cast<double>(values.size() - 1))]);
    const auto approx = static_cast<double>(h.quantile(q));
    EXPECT_GE(approx, exact);
    EXPECT_LE(approx, exact * (1 + 1.0 / 64) + 1);
  }
}

}  // namespace
}  // namespace cx
