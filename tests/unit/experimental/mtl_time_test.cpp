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
constexpr uint64_t kNow = 1798502437 * ST_NS_PER_S;  /* 2026-12-29 */
constexpr uint64_t kEnd = 16725225600 * ST_NS_PER_S; /* the year 2500 */

struct Rate {
  enum st_fps fps;
  uint32_t num, den; /* on purpose not from the helper */
};
const Rate kRates[] = {
    {ST_FPS_P59_94, 60000, 1001},
    {ST_FPS_P50, 50, 1},
    {ST_FPS_P29_97, 30000, 1001},
    {ST_FPS_P25, 25, 1},
    {ST_FPS_P119_88, 120000, 1001},
    {ST_FPS_P120, 120, 1},
    {ST_FPS_P100, 100, 1},
    {ST_FPS_P60, 60, 1},
    {ST_FPS_P30, 30, 1},
    {ST_FPS_P24, 24, 1},
    {ST_FPS_P23_98, 24000, 1001},
};

/* numbers near 0, near now, where the RTP timestamps start again, and of any time */
std::vector<uint64_t> Indices(uint64_t num, uint64_t den, uint64_t clock) {
  std::vector<uint64_t> v;
  auto around = [&](uint64_t middle, uint64_t n) {
    for (uint64_t i = middle > n ? middle - n : 0; i < middle + n; i++) v.push_back(i);
  };
  auto at = [&](u128 ns) {
    return static_cast<uint64_t>(ns * num / (u128{den} * ST_NS_PER_S));
  };
  around(0, 50000);
  around(at(kNow), 50000);
  uint64_t round = static_cast<uint64_t>(u128{kNow} * clock / ST_NS_PER_S >> 32);
  for (uint64_t r = round; r < round + 100; r++)
    around(at((u128{r} << 32) * ST_NS_PER_S / clock), 100);
  std::mt19937_64 random(1);
  for (int i = 0; i < 200000; i++) v.push_back(random() % at(kEnd));
  return v;
}

TEST(MtlTimeTest, KnowsEachRate) {
  ASSERT_EQ(sizeof(kRates) / sizeof(kRates[0]), size_t{ST_FPS_MAX});
  for (const Rate& r : kRates) {
    uint32_t num, den;
    struct st_fps_timing timing;
    st_fps_rational(r.fps, &num, &den);
    EXPECT_EQ(num, r.num) << "fps " << r.fps;
    EXPECT_EQ(den, r.den) << "fps " << r.fps;
    ASSERT_EQ(st_get_fps_timing(r.fps, &timing), 0);
    EXPECT_EQ(uint64_t{num} * timing.den, uint64_t{den} * timing.mul) << "fps " << r.fps;
  }
}

TEST(MtlTimeTest, FrameTimesAreExact) {
  for (const Rate& r : kRates) {
    for (uint64_t k : Indices(r.num, r.den, 90000)) {
      uint64_t time = st_frame_media_time(r.fps, k);
      ASSERT_EQ(time, static_cast<uint64_t>(u128{k} * r.den * ST_NS_PER_S / r.num))
          << "fps " << r.fps << " frame " << k;
      ASSERT_EQ(time, st_epoch_to_tai(k, r.num, r.den));
      ASSERT_EQ(st_frame_index_at(r.fps, time), k);
      ASSERT_EQ(st_frame_index_at(r.fps, time + 1), k + 1);
      if (k) {
        ASSERT_EQ(st_frame_index_at(r.fps, time - 1), k);
      }
    }
  }
}

TEST(MtlTimeTest, IndexAtRoundsUp) {
  std::mt19937_64 random(2);
  for (const Rate& r : kRates) {
    u128 period = u128{r.den} * ST_NS_PER_S;
    for (int i = 0; i < 200000; i++) {
      uint64_t time = random() % kEnd;
      ASSERT_EQ(st_frame_index_at(r.fps, time),
                static_cast<uint64_t>((u128{time} * r.num + period - 1) / period));
    }
    EXPECT_GT(st_frame_index_at(r.fps, UINT64_MAX), 0u) << "it ends";
  }
}

TEST(MtlTimeTest, SampleTimesAreExact) {
  for (uint32_t rate : {44100u, 48000u, 96000u}) {
    for (uint64_t s : Indices(rate, 1, rate)) {
      uint64_t time = st_sample_media_time(rate, s);
      ASSERT_EQ(time, static_cast<uint64_t>(u128{s} * ST_NS_PER_S / rate));
      ASSERT_EQ(st10_tai_to_media_clk(time, rate), static_cast<uint32_t>(s));
      ASSERT_EQ(st_sample_index_at(rate, time), s);
      ASSERT_EQ(st_sample_index_at(rate, time + 1), s + 1);
      if (s) {
        ASSERT_EQ(st_sample_index_at(rate, time - 1), s);
      }
    }
    std::mt19937_64 random(4);
    for (int i = 0; i < 200000; i++) {
      uint64_t time = random() % kEnd;
      ASSERT_EQ(
          st_sample_index_at(rate, time),
          static_cast<uint64_t>((u128{time} * rate + ST_NS_PER_S - 1) / ST_NS_PER_S));
    }
  }
}

TEST(MtlTimeTest, CommonStartIsAFrameAndASample) {
  std::mt19937_64 random(3);
  for (const Rate& r : kRates) {
    for (int i = 0; i < 100000; i++) {
      uint64_t time = i < 2 ? i : random() % kEnd;
      uint64_t start = st_common_start(r.fps, time);
      ASSERT_GE(start, time);
      ASSERT_LE(start - time, 500500000u);
      ASSERT_EQ(st_common_start(r.fps, start), start);
      ASSERT_TRUE(u128{start} * r.num % (u128{r.den} * ST_NS_PER_S) == 0);
      ASSERT_TRUE(u128{start} * 48000 % ST_NS_PER_S == 0);
      uint64_t k = st_frame_index_at(r.fps, start);
      if (r.fps == ST_FPS_P50 || r.fps == ST_FPS_P59_94 || r.fps == ST_FPS_P60) {
        ASSERT_EQ(k % 2, 0u) << "a first field";
      }
      ASSERT_EQ(start + st_frame_media_time(r.fps, i), st_frame_media_time(r.fps, k + i));
    }
  }
}

TEST(MtlTimeTest, FollowKeepsToTheNextFrame) {
  for (const Rate& r : kRates) {
    const uint64_t k = st_frame_index_at(r.fps, kNow);
    const uint64_t start = st_frame_media_time(r.fps, k);
    const uint64_t length = st_frame_media_time(r.fps, k + 1) - start;
    const uint64_t most = length * 5 / 8;
    EXPECT_EQ(st_frame_index_follow(r.fps, k, start), k);
    EXPECT_EQ(st_frame_index_follow(r.fps, k, start + most), k);
    EXPECT_EQ(st_frame_index_follow(r.fps, k, start - most), k);
    EXPECT_EQ(st_frame_index_follow(r.fps, k, start + most + 1), k + 1);
    EXPECT_EQ(st_frame_index_follow(r.fps, k, start - most - 1), k - 1);
    EXPECT_EQ(st_frame_index_follow(r.fps, k, start + 7 * length + length / 4), k + 7);
    EXPECT_EQ(st_frame_index_follow(r.fps, k, start + 7 * length + length * 3 / 4),
              k + 8);
    EXPECT_EQ(st_frame_index_follow(r.fps, k, 0), 0u);
  }
}

/* How often 60.0 pictures per second, in a session of 59.94, go a frame back or ahead. */
void Follow(uint64_t jitter, uint64_t* back, uint64_t* ahead) {
  std::mt19937_64 random(4);
  uint64_t next = st_frame_index_at(ST_FPS_P59_94, kNow);
  *back = *ahead = 0;
  for (uint64_t i = 0; i < 60000; i++) {
    uint64_t time = kNow + i * ST_NS_PER_S / 60 + random() % jitter;
    uint64_t k = st_frame_index_follow(ST_FPS_P59_94, next, time);
    if (k < next) (*back)++;
    if (k > next) (*ahead)++;
    next = k + 1;
  }
}

/* The limit is a quarter of a frame time, 4.17 ms here: more makes pairs of a skipped and
 * a repeated frame. */
TEST(MtlTimeTest, FollowLosesOnlyTheDifferenceOfTheRates) {
  uint64_t back, ahead;
  Follow(4100000, &back, &ahead);
  EXPECT_NEAR(static_cast<double>(back), 60, 1);
  EXPECT_EQ(ahead, 0u);
  Follow(5000000, &back, &ahead);
  EXPECT_GT(ahead, 0u);
}

/* the example of doc/session_api, calculated by hand there */
TEST(MtlTimeTest, WorkedExample) {
  uint64_t start = st_common_start(ST_FPS_P59_94, kNow + 100000000);
  EXPECT_EQ(start, 1798502437231500000u);
  EXPECT_EQ(st_frame_index_at(ST_FPS_P59_94, start), 107802343890u);
  EXPECT_EQ(st_sample_media_time(48000, 86328116987112), start);
}

}  // namespace
