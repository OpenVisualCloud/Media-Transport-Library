/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The phc2sys frequency step of Windows: the system time advances nominal units for
 * each adjustment units of the reference, so its rate is nominal / adjustment.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='PtpWinTimeAdjustment*'
 */

#include <gtest/gtest.h>

#include <cmath>

#include "ptp/ptp_harness.h"

namespace {

/* GetSystemTimeAdjustmentPrecise() increment of an E810 Windows host */
constexpr uint64_t kNominal = 10000000;

TEST(PtpWinTimeAdjustment, ZeroPpbIsNominal) {
  double residue = 0;
  for (int i = 0; i < 10; i++)
    EXPECT_EQ(ut_ptp_win_time_adjustment(kNominal, 0, &residue), kNominal);
  EXPECT_DOUBLE_EQ(residue, 0);
}

/* measured: an adjustment of 1.01 x the increment runs 9901 ppm slow */
TEST(PtpWinTimeAdjustment, LargerAdjustmentIsSlowerClock) {
  double residue = 0;
  EXPECT_EQ(ut_ptp_win_time_adjustment(kNominal, (1 / 1.01 - 1) * 1e9, &residue),
            kNominal * 101 / 100);
}

TEST(PtpWinTimeAdjustment, FasterClockIsSmallerAdjustment) {
  double residue = 0;
  EXPECT_EQ(ut_ptp_win_time_adjustment(kNominal, 2000, &residue), kNominal - 20);
  residue = 0;
  EXPECT_EQ(ut_ptp_win_time_adjustment(kNominal, -2000, &residue), kNominal + 20);
}

/* one unit is 100 ppb of 1e7; the mean of many calls holds the fraction */
TEST(PtpWinTimeAdjustment, DitherGivesTheWantedMeanRate) {
  const double ppb = 1234.5;
  const int calls = 1000;
  double residue = 0;
  double sum = 0;

  for (int i = 0; i < calls; i++) {
    uint64_t adj = ut_ptp_win_time_adjustment(kNominal, ppb, &residue);
    sum += (double)adj;
    EXPECT_LE(std::fabs((double)adj - kNominal / (1 + ppb / 1e9)), 1.0);
  }
  double mean_ppb = (kNominal / (sum / calls) - 1) * 1e9;
  EXPECT_NEAR(mean_ppb, ppb, 1.0);
}

/* 10 %, as ADJ_TICK of Linux; past -1e9 ppb the adjustment would be negative */
TEST(PtpWinTimeAdjustment, PpbIsHeldTo10Percent) {
  double residue = 0;
  EXPECT_EQ(ut_ptp_win_time_adjustment(kNominal, 2e9, &residue), 9090909u);
  residue = 0;
  EXPECT_EQ(ut_ptp_win_time_adjustment(kNominal, -2e9, &residue), 11111111u);
}

}  // namespace
