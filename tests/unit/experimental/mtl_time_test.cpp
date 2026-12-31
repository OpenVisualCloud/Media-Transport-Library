/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The helpers of mtl_time.h against exact arithmetic in 128 bits, and against the
 * functions with which the sessions make their timestamps.
 */

#include "experimental/mtl_time.h"

#include <gtest/gtest.h>

#include <random>
#include <vector>

extern "C" {
#include "st2110/st_fmt.h"
}

namespace {

typedef unsigned __int128 u128;
constexpr uint64_t kNow = 1798502437 * MTL_NS_PER_S;  /* 2026-12-29 */
constexpr uint64_t kEnd = 16725225600 * MTL_NS_PER_S; /* the year 2500 */

const mtl_rate kRates[] = {
    {60000, 1001}, {50, 1}, {30000, 1001}, {25, 1}, {120000, 1001}, {120, 1},
    {100, 1},      {60, 1}, {30, 1},       {24, 1}, {24000, 1001},
};
const mtl_rate kSamples[] = {{44100, 1}, {48000, 1}, {96000, 1}};

/* numbers near 0, near now, where the RTP timestamps start again, and of any time */
std::vector<uint64_t> Indices(uint64_t num, uint64_t den, uint64_t clock) {
  std::vector<uint64_t> v;
  auto around = [&](uint64_t middle, uint64_t n) {
    for (uint64_t i = middle > n ? middle - n : 0; i < middle + n; i++) v.push_back(i);
  };
  auto at = [&](u128 ns) {
    return static_cast<uint64_t>(ns * num / (u128{den} * MTL_NS_PER_S));
  };
  around(0, 50000);
  around(at(kNow), 50000);
  uint64_t round = static_cast<uint64_t>(u128{kNow} * clock / MTL_NS_PER_S >> 32);
  for (uint64_t r = round; r < round + 100; r++)
    around(at((u128{r} << 32) * MTL_NS_PER_S / clock), 100);
  std::mt19937_64 random(1);
  for (int i = 0; i < 200000; i++) v.push_back(random() % at(kEnd));
  return v;
}

TEST(MtlTimeTest, NearestRate) {
  struct {
    double fps;
    uint32_t num, den;
  } const cases[] = {{59.94, 60000, 1001},
                     {60000.0 / 1001, 60000, 1001},
                     {60, 60, 1},
                     {29.97, 30000, 1001},
                     {23.976, 24000, 1001},
                     {23.98, 24000, 1001},
                     {24, 24, 1},
                     {119.88, 120000, 1001},
                     {120, 120, 1},
                     {25, 25, 1},
                     {30, 30, 1},
                     {50, 50, 1},
                     {100, 100, 1},
                     {26, 0, 0},
                     {0, 0, 0},
                     {-25, 0, 0},
                     {24.975, 0, 0},
                     {49.95, 0, 0},
                     {99.9, 0, 0},
                     {59.5, 0, 0}};
  for (const auto& c : cases) {
    mtl_rate r = mtl_rate_nearest(c.fps);
    EXPECT_EQ(r.num, c.num) << c.fps;
    EXPECT_EQ(r.den, c.den) << c.fps;
  }
}

TEST(MtlTimeTest, ARateWithAZeroGivesZero) {
  for (mtl_rate r : {mtl_rate{0, 0}, mtl_rate{0, 1}, mtl_rate{50, 0}}) {
    EXPECT_EQ(mtl_media_time(r, 5), 0u);
    EXPECT_EQ(mtl_index_at(r, 5), 0u);
  }
}

TEST(MtlTimeTest, FrameTimesAreExact) {
  for (const mtl_rate& r : kRates) {
    for (uint64_t k : Indices(r.num, r.den, 90000)) {
      uint64_t time = mtl_media_time(r, k);
      ASSERT_EQ(time, static_cast<uint64_t>(u128{k} * r.den * MTL_NS_PER_S / r.num))
          << r.num << " frame " << k;
      ASSERT_EQ(time, st_epoch_to_tai(k, r.num, r.den));
      ASSERT_EQ(mtl_index_at(r, time), k);
      ASSERT_EQ(mtl_index_at(r, time + 1), k + 1);
      if (k) {
        ASSERT_EQ(mtl_index_at(r, time - 1), k);
      }
    }
  }
}

TEST(MtlTimeTest, IndexAtRoundsUp) {
  std::mt19937_64 random(2);
  for (const mtl_rate& r : kRates) {
    u128 period = u128{r.den} * MTL_NS_PER_S;
    for (int i = 0; i < 200000; i++) {
      uint64_t time = random() % kEnd;
      ASSERT_EQ(mtl_index_at(r, time),
                static_cast<uint64_t>((u128{time} * r.num + period - 1) / period));
    }
    EXPECT_GT(mtl_index_at(r, UINT64_MAX), 0u) << "it ends";
  }
}

TEST(MtlTimeTest, SampleTimesAreExact) {
  for (const mtl_rate& r : kSamples) {
    const uint32_t rate = r.num;
    for (uint64_t s : Indices(rate, 1, rate)) {
      uint64_t time = mtl_media_time(r, s);
      ASSERT_EQ(time, static_cast<uint64_t>(u128{s} * MTL_NS_PER_S / rate));
      ASSERT_EQ(st10_tai_to_media_clk(time, rate), static_cast<uint32_t>(s));
      ASSERT_EQ(mtl_index_at(r, time), s);
      ASSERT_EQ(mtl_index_at(r, time + 1), s + 1);
      if (s) {
        ASSERT_EQ(mtl_index_at(r, time - 1), s);
      }
    }
    std::mt19937_64 random(4);
    for (int i = 0; i < 200000; i++) {
      uint64_t time = random() % kEnd;
      ASSERT_EQ(
          mtl_index_at(r, time),
          static_cast<uint64_t>((u128{time} * rate + MTL_NS_PER_S - 1) / MTL_NS_PER_S));
    }
  }
}

TEST(MtlTimeTest, CommonStartIsAFrameAndASample) {
  std::mt19937_64 random(3);
  for (const mtl_rate& r : kRates) {
    for (int i = 0; i < 100000; i++) {
      uint64_t time = i < 2 ? i : random() % kEnd;
      uint64_t start = mtl_common_start(r, time);
      ASSERT_GE(start, time);
      ASSERT_LE(start - time, 500500000u);
      ASSERT_EQ(mtl_common_start(r, start), start);
      ASSERT_TRUE(u128{start} * r.num % (u128{r.den} * MTL_NS_PER_S) == 0);
      ASSERT_TRUE(u128{start} * 48000 % MTL_NS_PER_S == 0);
      uint64_t k = mtl_index_at(r, start);
      if (r.num == 50 || r.num == 60000 || r.num == 60) {
        ASSERT_EQ(k % 2, 0u) << "a first field";
      }
      ASSERT_EQ(start + mtl_media_time(r, i), mtl_media_time(r, k + i));
    }
  }
}

const mtl_rate k5994 = {60000, 1001};

/* the example of doc/session_api, calculated by hand there */
TEST(MtlTimeTest, WorkedExample) {
  uint64_t start = mtl_common_start(k5994, kNow + 100000000);
  EXPECT_EQ(start, 1798502437231500000u);
  EXPECT_EQ(mtl_index_at(k5994, start), 107802343890u);
  EXPECT_EQ(mtl_media_time({48000, 1}, 86328116987112), start);
}

}  // namespace
