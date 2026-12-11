/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include "ptp/ptp_harness.h"

class PtpResultTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_ptp_init(), 0);
    ctx_ = ut_ptp_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_ptp_destroy(ctx_);
  }
  ut_ptp_ctx* ctx_ = nullptr;
};

TEST_F(PtpResultTest, ResetClearsBothExpectedPathDeltas) {
  ut_ptp_set_expect_t2_t1_delta_avg(ctx_, 400);
  ut_ptp_set_expect_t4_t3_delta_avg(ctx_, 500);
  ut_ptp_result_reset(ctx_);
  EXPECT_EQ(ut_ptp_expect_t2_t1_delta_avg(ctx_), 0);
  EXPECT_EQ(ut_ptp_expect_t4_t3_delta_avg(ctx_), 0);
}

TEST_F(PtpResultTest, ExpectResultAvgIsTheMeanOfTenDeltas) {
  ut_ptp_set_delta_result_cnt(ctx_, 11);
  for (int i = 0; i < 10; i++) {
    /* delta = ((t4 - t3) - (t2 - t1)) / 2 = (4000 - 2000) / 2 = 1000 */
    ut_ptp_set_t1(ctx_, 10000);
    ut_ptp_set_t2(ctx_, 12000);
    ut_ptp_set_t3(ctx_, 20000);
    ut_ptp_set_t4(ctx_, 24000);
    ASSERT_EQ(ut_ptp_parse_result(ctx_), 0);
  }
  EXPECT_EQ(ut_ptp_expect_result_avg(ctx_), 1000);
}
