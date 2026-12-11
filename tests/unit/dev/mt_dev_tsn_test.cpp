/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "dev/mt_dev_harness.h"

class MtDevTsnTest : public testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
  }

  void TearDown() override {
    ut_dev_destroy_ctx(ctx_);
  }

  ut_dev_ctx* ctx_ = nullptr;
};

TEST_F(MtDevTsnTest, TsnWithThePtpServiceInits) {
  ut_dev_set_tsn_port(ctx_, false);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSN);
}

/* the PTP time of the host page does not sync the PHC that the launch time is on */
TEST_F(MtDevTsnTest, TsnWithThePtpPageOfTheHostFails) {
  ut_dev_set_tsn_port(ctx_, true);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), -EINVAL);
}
