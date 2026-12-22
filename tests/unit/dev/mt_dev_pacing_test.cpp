/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include "dev/mt_dev_harness.h"

class MtDevPacingTest : public testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
  }

  void TearDown() override {
    ut_dev_destroy_ctx(ctx_);
  }

  int CountQueueNodes(bool with_shaper, int nb_tx_q = ut_dev_nb_tx_queues()) {
    int count = 0;
    for (int i = 0; i < ut_dev_tm_node_count(ctx_); i++) {
      ut_dev_tm_node node = ut_dev_tm_node_at(ctx_, i);
      if (node.node_id >= static_cast<uint32_t>(nb_tx_q)) continue;
      if ((node.shaper_profile_id != ut_dev_tm_shaper_none()) == with_shaper) count++;
    }
    return count;
  }

  ut_dev_tm_node QueueNode(uint32_t queue) {
    for (int i = 0; i < ut_dev_tm_node_count(ctx_); i++) {
      ut_dev_tm_node node = ut_dev_tm_node_at(ctx_, i);
      if (node.node_id == queue) return node;
    }
    ADD_FAILURE() << "no node of queue " << queue;
    return ut_dev_tm_node{};
  }

  void ExpectQueuesClearedOnce() {
    EXPECT_EQ(CountQueueNodes(false), ut_dev_nb_tx_queues());
    EXPECT_EQ(CountQueueNodes(true), 0);
    EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 1);
    for (int q = 0; q < ut_dev_nb_tx_queues(); q++) {
      EXPECT_EQ(ut_dev_tx_queue_rl_mapping(ctx_, q), -1);
      EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, q), 0u);
    }
  }

  ut_dev_ctx* ctx_ = nullptr;
};

TEST_F(MtDevPacingTest, IavfTmTscClearsEveryQueueRate) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_TSC);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  ExpectQueuesClearedOnce();
}

TEST_F(MtDevPacingTest, IavfTmBeClearsEveryQueueRate) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_BE);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ExpectQueuesClearedOnce();
}

TEST_F(MtDevPacingTest, IavfTmSharedTxqClearsEveryQueueRate) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_AUTO);
  ut_dev_set_shared_txq(ctx_);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  ExpectQueuesClearedOnce();
}

TEST_F(MtDevPacingTest, IavfTmClearCommitFailureKeepsTsc) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_TSC);
  ut_dev_fail_tm_commit(ctx_, -ENOTSUP);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 1);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
}

TEST_F(MtDevPacingTest, IavfTmRlSetsShaperOnEveryQueue) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
  EXPECT_EQ(CountQueueNodes(true), ut_dev_nb_tx_queues());
  EXPECT_EQ(CountQueueNodes(false), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 1);
}

TEST_F(MtDevPacingTest, NonIavfTscMakesNoTmCall) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_TSC);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_call_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, IavfTmNodeAddFailureKeepsTsc) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_TSC);
  ut_dev_fail_tm_node_add(ctx_, -ENOTSUP);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
}

TEST_F(MtDevPacingTest, IavfTmAutoRlQueueNodeFailureClearsEveryQueueRate) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_AUTO);
  ut_dev_fail_tm_queue_node_add(ctx_, 3, -EIO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  ExpectQueuesClearedOnce();
}

TEST_F(MtDevPacingTest, IavfTmAutoRlCommitFailureClearsEveryQueueRate) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_AUTO);
  ut_dev_fail_tm_commit(ctx_, -EIO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(CountQueueNodes(false), ut_dev_nb_tx_queues());
  EXPECT_EQ(CountQueueNodes(true), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 2);
}

TEST_F(MtDevPacingTest, IavfWithoutTmCapabilityMakesNoNodeAdd) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_TSC);
  ut_dev_fail_tm_capabilities(ctx_, -ENOTSUP);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_node_count(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
}

TEST_F(MtDevPacingTest, IavfTmCapabilityErrorStillClears) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_TSC);
  ut_dev_fail_tm_capabilities(ctx_, -EINVAL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ExpectQueuesClearedOnce();
}

TEST_F(MtDevPacingTest, TsnRxOnlyPortBesideTxPortPacesWithTsc) {
  ut_dev_set_tx_queues_cnt(ctx_, MTL_PORT_P, 1);
  EXPECT_EQ(ut_dev_if_pacing_way(ctx_, MTL_PORT_R, ST21_TX_PACING_WAY_TSN),
            ST21_TX_PACING_WAY_TSC);
}

TEST_F(MtDevPacingTest, TsnTxPortKeepsTsn) {
  ut_dev_set_tx_queues_cnt(ctx_, MTL_PORT_P, 1);
  EXPECT_EQ(ut_dev_if_pacing_way(ctx_, MTL_PORT_P, ST21_TX_PACING_WAY_TSN),
            ST21_TX_PACING_WAY_TSN);
}

TEST_F(MtDevPacingTest, TsnDeprecatedTxSessionsMaxKeepsTsn) {
  ut_dev_set_tx_sessions_cnt_max(ctx_, 1);
  EXPECT_EQ(ut_dev_if_pacing_way(ctx_, MTL_PORT_P, ST21_TX_PACING_WAY_TSN),
            ST21_TX_PACING_WAY_TSN);
}

TEST_F(MtDevPacingTest, RlRxOnlyPortKeepsRl) {
  EXPECT_EQ(ut_dev_if_pacing_way(ctx_, MTL_PORT_P, ST21_TX_PACING_WAY_RL),
            ST21_TX_PACING_WAY_RL);
}

/* Explicit TSN or RL with MTL_FLAG_SHARED_TX_QUEUE must fail init, not switch to TSC. */
TEST_F(MtDevPacingTest, SharedTxqWithExplicitTsnReturnsError) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_TSN);
  ut_dev_set_tsn_features(ctx_, true, true);
  ut_dev_set_user_flags(ctx_, MTL_FLAG_PTP_ENABLE | MTL_FLAG_SHARED_TX_QUEUE);

  EXPECT_LT(ut_dev_init_pacing(ctx_), 0);
}

TEST_F(MtDevPacingTest, SharedTxqWithExplicitRlReturnsError) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ut_dev_set_shared_txq(ctx_);

  EXPECT_LT(ut_dev_init_pacing(ctx_), 0);
}

/* Explicit RL whose queue rate-limit fails in mt_dev_get_tx_queue() must fail queue
 * allocation and keep RL instead of silently switching the port to TSC. */
TEST_F(MtDevPacingTest, ExplicitRlQueueRateLimitFailureReturnsNullAndKeepsRl) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ut_dev_fail_tm_commit(ctx_, -EIO);

  EXPECT_FALSE(ut_dev_get_tx_queue_bps(ctx_, 100000000u));
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
}

/* Explicit PTP pacing needs a PTP time, the built-in PTP or the user's ptp_get_time_fn,
 * not the system time or the TSC. */
TEST_F(MtDevPacingTest, ExplicitPtpWithoutPtpServiceReturnsError) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_PTP);
  ut_dev_set_tsn_features(ctx_, false, false);
  ut_dev_set_user_flags(ctx_, 0);

  EXPECT_LT(ut_dev_init_pacing(ctx_), 0);
}

TEST_F(MtDevPacingTest, ExplicitPtpWithTscPtpSourceReturnsError) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_PTP);
  ut_dev_set_tsn_features(ctx_, false, true);
  ut_dev_set_user_flags(ctx_, MTL_FLAG_PTP_ENABLE | MTL_FLAG_PTP_SOURCE_TSC);

  EXPECT_LT(ut_dev_init_pacing(ctx_), 0);
}

/* Explicit TSN must fail init when hardware timesync did not come up (PHC read failed),
 * instead of letting PTP fall back to software time against a hardware PHC. */
TEST_F(MtDevPacingTest, ExplicitTsnWithoutTimesyncReturnsError) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_TSN);
  ut_dev_set_tsn_features(ctx_, true, false);
  ut_dev_set_user_flags(ctx_, MTL_FLAG_PTP_ENABLE);

  EXPECT_LT(ut_dev_init_pacing(ctx_), 0);
}

/* shared tx queue mode takes auto and tsc, both paced tsc, and refuses every other way */
TEST_F(MtDevPacingTest, SharedTxqTakesOnlyAutoAndTsc) {
  ut_dev_set_shared_txq(ctx_);
  for (int w = ST21_TX_PACING_WAY_AUTO; w < ST21_TX_PACING_WAY_MAX; w++) {
    SCOPED_TRACE(w);
    ut_dev_set_pacing_port(ctx_, false, (enum st21_tx_pacing_way)w);
    if (w == ST21_TX_PACING_WAY_AUTO || w == ST21_TX_PACING_WAY_TSC) {
      EXPECT_EQ(ut_dev_init_pacing(ctx_), 0);
      EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
    } else {
      EXPECT_LT(ut_dev_init_pacing(ctx_), 0);
    }
  }
}

/* an explicit rl queue rate that fails hands out no queue and unlocks the tx queues */
TEST_F(MtDevPacingTest, ExplicitRlQueueRateLimitFailureReleasesTheTxQueues) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ut_dev_fail_tm_commit(ctx_, -EIO);

  ASSERT_FALSE(ut_dev_get_tx_queue_bps(ctx_, 100000000u));
  EXPECT_FALSE(ut_dev_tx_queues_left_locked(ctx_));
  EXPECT_EQ(ut_dev_active_tx_queues(ctx_), 0);
}

/* rl the port chose for auto falls back to tsc when a queue rate fails */
TEST_F(MtDevPacingTest, AutoRlQueueRateLimitFailureFallsBackToTsc) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
  ut_dev_fail_tm_commit(ctx_, -EIO);

  EXPECT_TRUE(ut_dev_get_tx_queue_bps(ctx_, 100000000u));
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
}

/* free iavf queues at 100 and 300 MB/s, one at 300 MB/s in use, the next rate fails */
static void IavfFreeQueuesKeepTwoRates(ut_dev_ctx* ctx) {
  ut_dev_set_pacing_port(ctx, true, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx, 3), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx, 100000000u, false), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx, 300000000u, false), 1);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx, 300000000u, false), 2);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx, 0), 0);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx, 2), 0);
  ut_dev_fail_tm_commit(ctx, -EIO);
}

TEST_F(MtDevPacingTest, IavfAutoRlFallbackToTscTakesTheFreeQueueWhoseRateFits) {
  ASSERT_NO_FATAL_FAILURE(IavfFreeQueuesKeepTwoRates(ctx_));

  EXPECT_EQ(ut_dev_get_tx_queue(ctx_, 200000000u, false), 2);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_active_tx_queues(ctx_), 2);
}

TEST_F(MtDevPacingTest, IavfTscFlowTakesACappedQueueOnceWithAWarningWhenNoneFits) {
  ASSERT_NO_FATAL_FAILURE(IavfFreeQueuesKeepTwoRates(ctx_));
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 200000000u, false), 2);

  ut_dev_log_start();
  int queue = ut_dev_get_tx_queue(ctx_, 200000000u, false);
  ut_dev_log_stop();
  EXPECT_EQ(queue, 0);
  EXPECT_EQ(ut_dev_warn_lines(), 1);
  EXPECT_EQ(ut_dev_active_tx_queues(ctx_), 3);
  EXPECT_EQ(ut_dev_get_tx_queue(ctx_, 200000000u, false), -1);
}

TEST_F(MtDevPacingTest, IavfAutoRlFallbackToTscTakesTheLastFreeQueue) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 1), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_LT(ut_dev_tx_queue_bps(ctx_, 0), 200000000u);
  ut_dev_fail_tm_commit(ctx_, -EIO);

  EXPECT_EQ(ut_dev_get_tx_queue(ctx_, 200000000u, false), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
}

/* ptp pacing takes the built-in ptp or the user's ptp_get_time_fn */
TEST_F(MtDevPacingTest, ExplicitPtpWithPtpServiceKeepsPtp) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_PTP);
  ut_dev_set_user_flags(ctx_, MTL_FLAG_PTP_ENABLE);

  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_PTP);
}

TEST_F(MtDevPacingTest, ExplicitPtpWithUserPtpTimeKeepsPtp) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_PTP);
  ut_dev_set_user_flags(ctx_, 0);
  ut_dev_set_user_ptp_time_fn(ctx_);

  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_PTP);
}

/* MTL_FLAG_PTP_SOURCE_TSC beats a user ptp time, as in mt_dev_if_init() */
TEST_F(MtDevPacingTest, ExplicitPtpWithUserPtpTimeAndTscSourceReturnsError) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_PTP);
  ut_dev_set_user_flags(ctx_, MTL_FLAG_PTP_SOURCE_TSC);
  ut_dev_set_user_ptp_time_fn(ctx_);

  EXPECT_LT(ut_dev_init_pacing(ctx_), 0);
}

TEST_F(MtDevPacingTest, ExplicitTsnWithTimesyncKeepsTsn) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_TSN);
  ut_dev_set_tsn_features(ctx_, true, true);
  ut_dev_set_user_flags(ctx_, MTL_FLAG_PTP_ENABLE);

  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSN);
}

TEST_F(MtDevPacingTest, PfAutoRlCommitFailureDropsHierarchyAndRestartsPort) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ut_dev_fail_tm_commit(ctx_, -EIO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_node_count(ctx_), 0);
  EXPECT_EQ(ut_dev_tx_queue_rl_mapping(ctx_, 0), -1);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 0u);
  ASSERT_EQ(ut_dev_event_count(ctx_), 2);
  EXPECT_EQ(ut_dev_event_at(ctx_, 0), UT_DEV_EVENT_TM_COMMIT);
  EXPECT_EQ(ut_dev_event_at(ctx_, 1), UT_DEV_EVENT_PORT_START);
}

TEST_F(MtDevPacingTest, PfAutoRlFallbackFailsIfPortRestartFails) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ut_dev_fail_tm_commit(ctx_, -EIO);
  ut_dev_fail_port_start(ctx_, -EIO);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), -EIO);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_node_count(ctx_), 0);
}

/* 8 queue groups of 8 queues each, as ice gives its levels 5 and 6 */
TEST_F(MtDevPacingTest, PfAutoWithMoreThan64TxQueuesSelectsTscWithNoTmCall) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 65), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_call_count(ctx_), 0);
  EXPECT_EQ(ut_dev_event_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfRlWithMoreThan64TxQueuesFailsWithNoTmCall) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 65), 0);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), -ENOTSUP);
  EXPECT_EQ(ut_dev_tm_call_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfAutoWith8TxQueuesSelectsRl) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 8), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
}

/* with no shaper update each session restarts the port: rl keeps to one queue group */
TEST_F(MtDevPacingTest, PfAutoWith9TxQueuesWithoutShaperUpdateSelectsTsc) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 9), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -ENOSYS);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_call_count(ctx_), 0);
  EXPECT_EQ(ut_dev_event_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfRlWith9TxQueuesWithoutShaperUpdateFails) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 9), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -ENOSYS);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), -ENOTSUP);
  EXPECT_EQ(ut_dev_tm_call_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfAutoWith8TxQueuesWithoutShaperUpdateSelectsRl) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 8), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -ENOSYS);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
}

/* mt_dev_create() waits for the link after the pacing init of each port */
TEST_F(MtDevPacingTest, PfRlCommitReadsNoLink) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 1);
  EXPECT_EQ(ut_dev_link_reads(ctx_), 0);
}

TEST_F(MtDevPacingTest, IavfRlCommitReadsNoLink) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_link_reads(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfAutoWith64TxQueuesSelectsRl) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 64), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
  EXPECT_EQ(CountQueueNodes(true, 64) + CountQueueNodes(false, 64), 64);
}

TEST_F(MtDevPacingTest, PfRlWith16TxQueuesPutsEach8InTheirOwnGroup) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 16), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(CountQueueNodes(true, 16) + CountQueueNodes(false, 16), 16);
  EXPECT_EQ(QueueNode(7).parent_node_id, QueueNode(0).parent_node_id);
  EXPECT_EQ(QueueNode(15).parent_node_id, QueueNode(8).parent_node_id);
  EXPECT_NE(QueueNode(8).parent_node_id, QueueNode(0).parent_node_id);
}

/* the PMD restarts a started port at each commit, so init commits the whole tree once */
TEST_F(MtDevPacingTest, PfRlInitCommitsEveryQueueNodeOnceWithNoShaper) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 1);
  EXPECT_EQ(CountQueueNodes(false), ut_dev_nb_tx_queues());
  for (int q = 0; q < ut_dev_nb_tx_queues(); q++) {
    EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, q), 0u);
    EXPECT_EQ(ut_dev_tx_queue_rl_mapping(ctx_, q), -1);
  }
}

/* an audio or ancillary manager queue with tsc pacing, or a rtcp queue */
TEST_F(MtDevPacingTest, PfRlQueueTakenWithNoRateHasNoShaper) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 0, false), 0); /* the system queue */

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 0, false), 1);
  EXPECT_EQ(QueueNode(1).shaper_profile_id, ut_dev_tm_shaper_none());
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 1), 0u);
}

TEST_F(MtDevPacingTest, PfAutoRlAfterTscFallbackGivesLaterQueuesNoShaper) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 0, false), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -EIO);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 1);
  ASSERT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  ut_dev_fail_tm_shaper_update(ctx_, 0);

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 2);
  EXPECT_EQ(QueueNode(1).shaper_profile_id, ut_dev_tm_shaper_none());
  EXPECT_EQ(QueueNode(2).shaper_profile_id, ut_dev_tm_shaper_none());
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 2), 0u);
}

/* without the shaper update a release keeps the rate; a commit restarts the port */
TEST_F(MtDevPacingTest, PfRlQueueTakenWithNoRateSkipsAKeptRateForAFreeQueueWithNoCommit) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -ENOSYS);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 0);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx_, 0), 0);
  ASSERT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
  int commits = ut_dev_tm_commit_count(ctx_);

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 0, false), 1);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), commits);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 1), 0u);
}

/* queues 0 and 1 of 2 keep 100 MB/s from their release, with no shaper update */
static void EachFreeQueueKeepsARate(ut_dev_ctx* ctx) {
  ut_dev_set_pacing_port(ctx, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx, 2), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx), 0);
  ut_dev_fail_tm_shaper_update(ctx, -ENOSYS);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx, 100000000u, false), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx, 100000000u, false), 1);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx, 0), 0);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx, 1), 0);
  ASSERT_EQ(ut_dev_tx_queue_bps(ctx, 0), 100000000u);
  ASSERT_EQ(ut_dev_tx_queue_bps(ctx, 1), 100000000u);
}

TEST_F(MtDevPacingTest, PfRlQueueTakenWithNoRateWhenEachFreeQueueKeepsARateDropsOne) {
  ASSERT_NO_FATAL_FAILURE(EachFreeQueueKeepsARate(ctx_));
  int commits = ut_dev_tm_commit_count(ctx_);

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 0, false), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), commits + 1);
  EXPECT_EQ(QueueNode(0).shaper_profile_id, ut_dev_tm_shaper_none());
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 0u);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 1), 100000000u);
}

TEST_F(MtDevPacingTest, PfRlKeptRateThatFailsToDropSkipsTheQueue) {
  ASSERT_NO_FATAL_FAILURE(EachFreeQueueKeepsARate(ctx_));
  ut_dev_fail_tm_queue_node_add(ctx_, 5, -EIO); /* init 2, get 2, then the drop of q 0 */

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 0, false), 1);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 1), 0u);
}

/* the failed rate update leaves queue 0 at the 100 MB/s that its release kept */
TEST_F(MtDevPacingTest, PfAutoRlFallbackToTscSkipsAQueueWhoseKeptRateCapsTheFlow) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -ENOSYS);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 0);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx_, 0), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -EIO);

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 150000000u, false), 1);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 1), 0u);
}

/* queues 0 and 1 keep 100 MB/s on a port that fell back to tsc, with no shaper update */
static void KeptRateQueuesOnTscFallbackPort(ut_dev_ctx* ctx) {
  ut_dev_set_pacing_port(ctx, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_init_pacing(ctx), 0);
  ut_dev_fail_tm_shaper_update(ctx, -ENOSYS);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx, 100000000u, false), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx, 100000000u, false), 1);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx, 0), 0);
  ut_dev_fail_tm_shaper_update(ctx, -EIO);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx, 150000000u, false), 2);
  ASSERT_EQ(ut_dev_pacing_way(ctx), ST21_TX_PACING_WAY_TSC);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx, 1), 0);
  ut_dev_fail_tm_shaper_update(ctx, -ENOSYS);
  ASSERT_EQ(ut_dev_tx_queue_bps(ctx, 0), 100000000u);
  ASSERT_EQ(ut_dev_tx_queue_bps(ctx, 1), 100000000u);
}

TEST_F(MtDevPacingTest, PfAutoRlTscFlowAboveTheKeptRateTakesAFreeQueueWithNoCommit) {
  ASSERT_NO_FATAL_FAILURE(KeptRateQueuesOnTscFallbackPort(ctx_));
  int commits = ut_dev_tm_commit_count(ctx_);

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 200000000u, false), 3);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), commits);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 3), 0u);
}

TEST_F(MtDevPacingTest, PfAutoRlTscFlowAtTheKeptRateKeepsItWithNoCommit) {
  ASSERT_NO_FATAL_FAILURE(KeptRateQueuesOnTscFallbackPort(ctx_));
  int commits = ut_dev_tm_commit_count(ctx_);

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 0);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), commits);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
}

/* a session after the fallback to tsc paces its queue itself */
TEST_F(MtDevPacingTest, PfAutoRlQueueTakenAfterTscFallbackDropsTheRateTheReleaseKept) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -EIO);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 1);
  ASSERT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  ASSERT_EQ(ut_dev_put_tx_queue(ctx_, 0), 0);
  ASSERT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
  ut_dev_fail_tm_shaper_update(ctx_, 0);

  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 0);
  EXPECT_EQ(QueueNode(0).shaper_profile_id, ut_dev_tm_shaper_none());
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 0u);
}

TEST_F(MtDevPacingTest, PfRlReleasedQueueDropsItsShaperWithNoCommit) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 0, false), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 1);

  ASSERT_EQ(ut_dev_put_tx_queue(ctx_, 1), 0);
  EXPECT_EQ(QueueNode(1).shaper_profile_id, ut_dev_tm_shaper_none());
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 1), 0u);
  EXPECT_EQ(ut_dev_tx_queue_rl_mapping(ctx_, 1), -1);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 1);
}

/* tv_attach() trains the rate on the control thread while other sessions take queues */
TEST_F(MtDevPacingTest, PfRlSetTxBpsUpdatesTheShaperUnderTheTxQueuesMutex) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);

  ASSERT_EQ(ut_dev_set_tx_bps(ctx_, 1, 100000000u), 0);
  ASSERT_EQ(ut_dev_tm_shaper_update_count(ctx_), 1);
  EXPECT_EQ(ut_dev_tm_unlocked_shaper_updates(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfRlReleaseUpdatesTheShaperUnderTheTxQueuesMutex) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 0);

  ASSERT_EQ(ut_dev_put_tx_queue(ctx_, 0), 0);
  ASSERT_EQ(ut_dev_tm_shaper_update_count(ctx_), 2);
  EXPECT_EQ(ut_dev_tm_unlocked_shaper_updates(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfRlQueueRateOnStartedPortUpdatesTheShaperWithNoCommit) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_tm_commit_count(ctx_), 1);
  int events = ut_dev_event_count(ctx_);

  ASSERT_TRUE(ut_dev_get_tx_queue_bps(ctx_, 100000000u));
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 1);
  EXPECT_EQ(ut_dev_tm_shaper_update_count(ctx_), 1);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
  EXPECT_NE(QueueNode(0).shaper_profile_id, QueueNode(1).shaper_profile_id);
  EXPECT_NE(ut_dev_tx_queue_rl_mapping(ctx_, 0), ut_dev_tx_queue_rl_mapping(ctx_, 1));
  EXPECT_EQ(ut_dev_event_count(ctx_), events);
}

/* a DPDK without the patch of the ice PMD has no shaper update */
TEST_F(MtDevPacingTest, PfRlQueueRateWithoutShaperUpdateCommitsTheQueueNode) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ut_dev_fail_tm_shaper_update(ctx_, -ENOSYS);

  ASSERT_TRUE(ut_dev_get_tx_queue_bps(ctx_, 100000000u));
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 2);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
  EXPECT_NE(QueueNode(0).shaper_profile_id, QueueNode(1).shaper_profile_id);
}

TEST_F(MtDevPacingTest, IavfRlQueueRateCommitsWithNoShaperUpdate) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);

  ASSERT_TRUE(ut_dev_get_tx_queue_bps(ctx_, 100000000u));
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 2);
  EXPECT_EQ(ut_dev_tm_shaper_update_count(ctx_), 0);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
}

/* iavf sends the queue rates to the PF only at a commit */
TEST_F(MtDevPacingTest, IavfRlReleaseMakesNoShaperUpdate) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_get_tx_queue(ctx_, 100000000u, false), 0);

  ASSERT_EQ(ut_dev_put_tx_queue(ctx_, 0), 0);
  EXPECT_EQ(ut_dev_tm_shaper_update_count(ctx_), 0);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 100000000u);
}

TEST_F(MtDevPacingTest, PfAutoRlQueueNodeFailureWithTwoGroupsDropsEveryNode) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 16), 0);
  ut_dev_fail_tm_queue_node_add(ctx_, 3, -EIO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_node_count(ctx_), 0);
  ASSERT_EQ(ut_dev_event_count(ctx_), 1);
  EXPECT_EQ(ut_dev_event_at(ctx_, 0), UT_DEV_EVENT_PORT_START);
}

/* nodes 1 to 6 are the chain above the groups, 7 and 8 the two groups */
TEST_F(MtDevPacingTest, PfAutoRlSecondGroupFailureLeavesNoNode) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 16), 0);
  ut_dev_fail_tm_nonleaf_node_add(ctx_, 8, -EIO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 0);
  EXPECT_EQ(ut_dev_tm_node_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, IavfAutoWithMoreThan8TxQueuesSelectsRl) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 9), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
}

/* the ice PMD reads the peak rate as a 32-bit byte rate, 34.36 Gbit/s at most */
TEST_F(MtDevPacingTest, PfRlQueueRateAboveTheIcePeakLimitFailsAndKeepsRl) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);

  EXPECT_FALSE(ut_dev_get_tx_queue_bps(ctx_, UINT32_MAX + 1ull));
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
  EXPECT_EQ(ut_dev_tm_shaper_update_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfAutoRlQueueRateAboveTheIcePeakLimitFallsBackToTsc) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  ASSERT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);

  EXPECT_TRUE(ut_dev_get_tx_queue_bps(ctx_, UINT32_MAX + 1ull));
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_shaper_update_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfRlQueueRateAtTheIcePeakLimitIsSet) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);

  ASSERT_TRUE(ut_dev_get_tx_queue_bps(ctx_, UINT32_MAX));
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), UINT32_MAX);
}
