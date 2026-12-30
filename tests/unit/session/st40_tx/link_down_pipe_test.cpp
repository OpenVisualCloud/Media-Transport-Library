/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The production ancillary session, one pkt a frame at 59.94 fps, on the manager's queue
 * or its own, through a link down period. The link flag follows the link a poll period
 * later. While it says down each pkt is dropped at its time and the app is told so.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St40TxLinkDown*'
 */

#include <gtest/gtest.h>

#include "common/ut_tx_ring.h"
#include "session/st40_tx_harness.h"

namespace {

constexpr int kP = 0;
constexpr int kR = 1;
constexpr uint64_t kStepNs = 20000;
constexpr uint64_t kFrameNs = 16683333;
constexpr uint64_t kUpNs = 200000000;
constexpr uint64_t kPullNs = 3000000000;
/* the poll period before the flag follows the link, and a frame */
constexpr uint64_t kFindNs = 100000000 + kFrameNs;

class St40TxLinkDownPipeTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa_init(), 0);
    ctx_ = ut_txa_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    EXPECT_EQ(ut_txa_pipe_teardown(ctx_), 0);
    ut_txa_destroy(ctx_);
  }
  void Start(int num_port) {
    ut_txa_pipe_case c = {};
    c.num_port = num_port;
    c.shared = GetParam();
    c.ring_mode = UT_TXR_FREE_ON_CLEANUP;
    c.free_thresh = 32;
    for (int i = 0; i < num_port; i++) c.nb_tx_desc[i] = 512;
    ASSERT_EQ(ut_txa_pipe_setup(ctx_, &c), 0);
    ut_txa_pipe_run(ctx_, kUpNs, kStepNs);
  }
  /* what the app is told over ns */
  void Told(uint64_t ns) {
    ut_txa_pipe_run(ctx_, ns, kStepNs);
    ut_txa_pipe_get_told(ctx_, &complete_, &dropped_);
  }
  ut_txa_ctx* ctx_ = nullptr;
  int complete_ = 0;
  int dropped_ = 0;
};

TEST_P(St40TxLinkDownPipeTest, FramesOfACablePullAreToldAsDropped) {
  Start(1);
  Told(0);
  EXPECT_GT(complete_, 0);
  EXPECT_EQ(dropped_, 0);

  ut_txa_pipe_set_link(ctx_, kP, false);
  Told(kFindNs);
  uint64_t frames = ut_txa_pipe_frames(ctx_, kP);
  uint64_t pkts = ut_txa_pipe_packets(ctx_, kP);
  ut_txa_pipe_take_accepted(ctx_, kP);
  Told(kPullNs - kFindNs);
  EXPECT_EQ(complete_, 0);
  EXPECT_NEAR(dropped_, (kPullNs - kFindNs) / kFrameNs, 2);
  EXPECT_EQ(ut_txa_pipe_frames(ctx_, kP), frames);
  EXPECT_EQ(ut_txa_pipe_packets(ctx_, kP), pkts);
  EXPECT_EQ(ut_txa_pipe_take_accepted(ctx_, kP), 0u) << "pkts that leave in a late burst";

  ut_txa_pipe_set_link(ctx_, kP, true);
  Told(kFindNs);
  Told(kUpNs);
  EXPECT_NEAR(complete_, kUpNs / kFrameNs, 1);
  EXPECT_EQ(dropped_, 0);
}

TEST_P(St40TxLinkDownPipeTest, FramesThatLeaveOnTheOtherLegAreToldAsSent) {
  Start(2);
  ut_txa_pipe_set_link(ctx_, kP, false);
  Told(kFindNs);
  EXPECT_EQ(dropped_, 0);
  uint64_t frames = ut_txa_pipe_frames(ctx_, kP);
  ut_txa_pipe_take_accepted(ctx_, kR);
  Told(kPullNs);
  EXPECT_NEAR(complete_, kPullNs / kFrameNs, 1);
  EXPECT_EQ(dropped_, 0);
  EXPECT_EQ(ut_txa_pipe_frames(ctx_, kP), frames);
  EXPECT_NEAR(ut_txa_pipe_take_accepted(ctx_, kR), kPullNs / kFrameNs, 1);
}

INSTANTIATE_TEST_SUITE_P(Queues, St40TxLinkDownPipeTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "Shared" : "Dedicated";
                         });

}  // namespace
