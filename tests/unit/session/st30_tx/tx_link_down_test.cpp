/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The hang time of the audio manager's queue starts at the first refused burst. Idle time
 * and time with no link do not count.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St30TxLinkDownTest.*'
 */

#include <gtest/gtest.h>

#include "session/st30_tx_harness.h"

namespace {

constexpr int kPort = 0;
constexpr uint64_t kThreshNs = 1000;

class St30TxLinkDownTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
    ctx_ = ut_txa30_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txa30_destroy(ctx_);
  }
  int RefuseAt(uint64_t tsc_ns) {
    ut_txa30_set_mock_tsc_time(ctx_, tsc_ns);
    return ut_txa30_trs_refuse(ctx_, kPort, kThreshNs);
  }
  ut_txa30_ctx* ctx_ = nullptr;
};

TEST_F(St30TxLinkDownTest, HangTimeStartsAtTheFirstRefusal) {
  EXPECT_EQ(RefuseAt(5000), 0) << "one refusal after a long idle time";
  EXPECT_EQ(RefuseAt(5000 + kThreshNs), 0);
  EXPECT_FALSE(ut_txa30_hung(ctx_, kPort));
  EXPECT_EQ(RefuseAt(5001 + kThreshNs), 1);
  EXPECT_TRUE(ut_txa30_hung(ctx_, kPort));
}

TEST_F(St30TxLinkDownTest, TimeWithNoLinkIsNoHangTime) {
  EXPECT_EQ(RefuseAt(5000), 0);
  ut_txa30_set_link_down(ctx_, true);
  EXPECT_EQ(RefuseAt(5000 + 3 * kThreshNs), 1) << "a pkt with no link is dropped";
  ut_txa30_set_link_down(ctx_, false);
  EXPECT_EQ(RefuseAt(5000 + 4 * kThreshNs), 0);
  EXPECT_FALSE(ut_txa30_hung(ctx_, kPort));
}

TEST_F(St30TxLinkDownTest, LinkDownDropDoesNotCountAsTransmittedBurst) {
  int bursts = -1, drops = -1;

  ASSERT_EQ(ut_txa30_trs_link_down_drop_stats(ctx_, &bursts, &drops), 0);

  EXPECT_EQ(drops, 1);
  EXPECT_EQ(bursts, 0);
}

}  // namespace
