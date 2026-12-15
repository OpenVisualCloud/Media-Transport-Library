/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The RTCP retransmit queue against the RL shaper of its last user: mt_txq_get() of no
 * rate leaves a queue that rate, so on an RL port mt_rtcp_tx_create() takes the queue
 * off its shaper.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='RtcpTxQueueRateTest.*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "session/rtcp_attack_harness.h"

namespace {

class RtcpTxQueueRateTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    ASSERT_EQ(ut_rtk_init(), 0);
  }
};

TEST_F(RtcpTxQueueRateTest, AnRlPortTakesTheQueueOffItsShaper) {
  ut_rtk_queue_rate r = ut_rtk_tx_create_queue_rate(ST21_TX_PACING_WAY_RL, 0);
  ASSERT_TRUE(r.created);
  EXPECT_EQ(r.set_calls, 1);
  EXPECT_EQ(r.set_bps, 0u);
}

/* iavf without the unshaped queue patch refuses bps 0 */
TEST_F(RtcpTxQueueRateTest, AQueueThatKeepsItsRateStillCreates) {
  ut_rtk_queue_rate r = ut_rtk_tx_create_queue_rate(ST21_TX_PACING_WAY_RL, -ENOTSUP);
  EXPECT_TRUE(r.created);
  EXPECT_EQ(r.set_calls, 1);
}

TEST_F(RtcpTxQueueRateTest, ATscPortLeavesTheQueueRateAlone) {
  ut_rtk_queue_rate r = ut_rtk_tx_create_queue_rate(ST21_TX_PACING_WAY_TSC, 0);
  ASSERT_TRUE(r.created);
  EXPECT_EQ(r.set_calls, 0);
}

}  // namespace
