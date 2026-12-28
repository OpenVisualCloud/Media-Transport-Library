/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The recovery of the audio manager's shared queue after a hang: each session gets a new
 * pool, and the old one goes away only if no pkt of it is held in software. When no new
 * queue comes, the next attach gets it.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St30TxHangRecovery*'
 */

#include <gtest/gtest.h>

#include "session/st30_tx_harness.h"

namespace {

class St30TxHangRecoveryQueueTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
    ctx_ = ut_txa30_create();
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ut_txa30_shared_setup(ctx_), 0);
  }
  void TearDown() override {
    ut_txa30_shared_teardown(ctx_);
    ut_txa30_destroy(ctx_);
  }
  ut_txa30_ctx* ctx_ = nullptr;
};

class St30TxHangRecoveryTest : public St30TxHangRecoveryQueueTest,
                               public ::testing::WithParamInterface<ut_txa30_holder> {};

TEST_P(St30TxHangRecoveryTest, FreesThePktHeldAndItsPool) {
  bool pool_freed = false;

  ASSERT_EQ(ut_txa30_shared_hang(ctx_, GetParam(), true, &pool_freed), 0);
  EXPECT_TRUE(pool_freed);
}

INSTANTIATE_TEST_SUITE_P(Holders, St30TxHangRecoveryTest,
                         ::testing::Values(UT_TXA30_HELD_BY_TRS, UT_TXA30_HELD_BY_BUILDER,
                                           UT_TXA30_HELD_BY_PACING),
                         [](const ::testing::TestParamInfo<ut_txa30_holder>& info) {
                           switch (info.param) {
                             case UT_TXA30_HELD_BY_TRS:
                               return "Transmitter";
                             case UT_TXA30_HELD_BY_BUILDER:
                               return "Builder";
                             default:
                               return "Pacing";
                           }
                         });

/* the running sessions put to the ring, so the attach must not free it */
TEST_F(St30TxHangRecoveryQueueTest, AnAttachAfterAFailedNewQueueKeepsTheRing) {
  bool pool_freed = false, kept = false;
  ASSERT_EQ(ut_txa30_shared_hang(ctx_, UT_TXA30_HELD_BY_TRS, false, &pool_freed), 0);

  EXPECT_EQ(ut_txa30_shared_attach(ctx_, &kept), 0);
  EXPECT_TRUE(kept);
}

}  // namespace
