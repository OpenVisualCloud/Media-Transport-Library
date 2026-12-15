/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include "dev/mt_dev_harness.h"

namespace {

constexpr uint16_t kQueue = 0;
/* two rates apart from each other and from RL init's 1 Gbit/s default */
constexpr uint64_t kFirstBytesPerSec = 100ull * 1000 * 1000;
constexpr uint64_t kSecondBytesPerSec = 2 * kFirstBytesPerSec;
constexpr int kCommitError = -EIO;
constexpr int kShaperUpdateError = -EIO;

}  // namespace

class MtDevSetTxBpsTest : public testing::Test {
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

/* mt_dev_set_tx_bps() returns the TM commit result of a rate change */
TEST_F(MtDevSetTxBpsTest, FailedCommitIsReturned) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_NE(ut_dev_tx_queue_bps(ctx_, kQueue), kFirstBytesPerSec);
  ASSERT_EQ(ut_dev_set_tx_bps(ctx_, kQueue, kFirstBytesPerSec), 0);
  ut_dev_fail_tm_commit(ctx_, kCommitError);

  EXPECT_EQ(ut_dev_set_tx_bps(ctx_, kQueue, kSecondBytesPerSec), kCommitError);
}

/* as mt_dev_get_tx_queue() does: a recovery calls it from a tasklet while another session
 * may get or put a queue of the port */
TEST_F(MtDevSetTxBpsTest, RateChangeEditsTheHierarchyUnderTheTxQueuesLock) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);

  ASSERT_EQ(ut_dev_set_tx_bps(ctx_, kQueue, kFirstBytesPerSec), 0);

  EXPECT_TRUE(ut_dev_tm_commit_queues_locked(ctx_));
}

class MtDevSetTxBpsNoShaperTest : public MtDevSetTxBpsTest,
                                  public testing::WithParamInterface<bool> {
 protected:
  uint32_t QueueShaper() {
    for (int i = 0; i < ut_dev_tm_node_count(ctx_); i++) {
      ut_dev_tm_node node = ut_dev_tm_node_at(ctx_, i);
      if (node.node_id == kQueue) return node.shaper_profile_id;
    }
    return 0;
  }
};

/* the PMD and the PF apply a queue node without a shaper as no limit */
TEST_P(MtDevSetTxBpsNoShaperTest, ZeroLinksTheQueueToNoShaper) {
  ut_dev_set_pacing_port(ctx_, GetParam(), ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_set_tx_bps(ctx_, kQueue, kFirstBytesPerSec), 0);
  const int commits = ut_dev_tm_commit_count(ctx_);

  ASSERT_EQ(ut_dev_set_tx_bps(ctx_, kQueue, 0), 0);

  EXPECT_EQ(QueueShaper(), ut_dev_tm_shaper_none());
  EXPECT_EQ(ut_dev_tx_queue_rl_mapping(ctx_, kQueue), -1);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, kQueue), 0u);
  /* an ice PF drops the shaper of its queue node with no commit */
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), commits + (GetParam() ? 1 : 0));
}

INSTANTIATE_TEST_SUITE_P(Drivers, MtDevSetTxBpsNoShaperTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "Iavf" : "IcePf";
                         });

TEST_F(MtDevSetTxBpsTest, PfFailedShaperUpdateIsReturned) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ut_dev_fail_tm_shaper_update(ctx_, kShaperUpdateError);

  EXPECT_EQ(ut_dev_set_tx_bps(ctx_, kQueue, kFirstBytesPerSec), kShaperUpdateError);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 1);
}

/* the ice PMD reads the peak rate as a 32-bit byte rate */
TEST_F(MtDevSetTxBpsTest, PfRateAboveTheIcePeakLimitIsRefused) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  uint64_t bps = ut_dev_tx_queue_bps(ctx_, kQueue);

  EXPECT_LT(ut_dev_set_tx_bps(ctx_, kQueue, UINT32_MAX + 1ull), 0);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, kQueue), bps);
  EXPECT_EQ(ut_dev_tm_shaper_update_count(ctx_), 0);
}
