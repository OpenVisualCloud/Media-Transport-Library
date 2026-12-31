/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * With MTL_FLAG_SHARED_TX_QUEUE a burst of one session frees pkts of another. This must
 * not run a callback of a session that is freed, nor free a pkt twice.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='TxSharedQueue*'
 */

#include <gtest/gtest.h>

#include "session/tx_shared_queue_harness.h"

TEST(TxSharedQueueTest, AFreeWaitsForTheCallbackThatAnotherSessionRuns) {
  ut_shared_tx_result r = {};
  ASSERT_EQ(ut_shared_tx_free(true, false, &r), 0);
  EXPECT_EQ(r.free_ret, 0);
  EXPECT_TRUE(r.callback_ran);
  EXPECT_FALSE(r.freed_during_callback) << "the frames and the handle are gone";
}

TEST(TxSharedQueueTest, AFreeWaitsForTheCallbackOnAQueueThatARecoveryLeft) {
  ut_shared_tx_result r = {};
  ASSERT_EQ(ut_shared_tx_free(true, true, &r), 0);
  EXPECT_EQ(r.free_ret, 0);
  EXPECT_FALSE(r.freed_during_callback);
}

TEST(TxSharedQueueTest, APktThatComesBackAfterTheFreeCallsNobody) {
  ut_shared_tx_result r = {};
  ASSERT_EQ(ut_shared_tx_free(false, false, &r), 0);
  EXPECT_EQ(r.free_ret, 0);
  EXPECT_FALSE(r.callback_ran);
}

TEST(TxSharedQueueTest, ACleanupAndABurstTakeTurns) {
  EXPECT_FALSE(ut_shared_tx_cleanup_meets_burst());
}

TEST(TxSharedQueueTest, NoCleanupWhereTheDriverFreesTwice) {
  EXPECT_EQ(ut_shared_tx_unsafe_cleanups(), 0);
}
