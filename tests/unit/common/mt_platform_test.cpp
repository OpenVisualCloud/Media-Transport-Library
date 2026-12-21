/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * timespec_add_ns() makes the deadline of each blocking get_frame. tv_nsec is a
 * long, which has 32 bits on Windows, so the sum must stay below 2^31.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='MtPlatformTest.*'
 */

#include <gtest/gtest.h>

#include <cstdint>

extern "C" {
void ut_timespec_add_ns(int64_t* sec, int64_t* nsec, uint64_t ns);
}

namespace {

constexpr uint64_t kNsPerS = 1000ULL * 1000 * 1000;

TEST(MtPlatformTest, TimespecAddNsTwoSecondsLateInTheSecond) {
  int64_t sec = 100;
  int64_t nsec = 999999999;

  ut_timespec_add_ns(&sec, &nsec, 2 * kNsPerS);

  EXPECT_EQ(sec, 102);
  EXPECT_EQ(nsec, 999999999);
}

TEST(MtPlatformTest, TimespecAddNsCarriesIntoSeconds) {
  int64_t sec = 7;
  int64_t nsec = 600000000;

  ut_timespec_add_ns(&sec, &nsec, 400000001);

  EXPECT_EQ(sec, 8);
  EXPECT_EQ(nsec, 1);
}

TEST(MtPlatformTest, TimespecAddNsTenSeconds) {
  int64_t sec = 0;
  int64_t nsec = 500000000;

  ut_timespec_add_ns(&sec, &nsec, 10 * kNsPerS);

  EXPECT_EQ(sec, 10);
  EXPECT_EQ(nsec, 500000000);
}

}  // namespace
