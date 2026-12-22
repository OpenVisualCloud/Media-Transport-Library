/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>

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

  int CountQueueNodes(bool with_shaper) {
    int count = 0;
    for (int i = 0; i < ut_dev_tm_node_count(ctx_); i++) {
      ut_dev_tm_node node = ut_dev_tm_node_at(ctx_, i);
      if (node.node_id >= static_cast<uint32_t>(ut_dev_nb_tx_queues())) continue;
      if ((node.shaper_profile_id != ut_dev_tm_shaper_none()) == with_shaper) count++;
    }
    return count;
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

/* the PTP time of the host page does not sync the PHC that the launch time is on, and the
 * MTL_FLAG_PTP_ENABLE that TSN needs is refused with that page */
TEST_F(MtDevPacingTest, ExplicitTsnWithPtpSharedMemoryNamesThatFlag) {
  for (uint64_t ptp_service : {(uint64_t)0, (uint64_t)MTL_FLAG_PTP_ENABLE}) {
    SCOPED_TRACE(ptp_service);
    ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_TSN);
    ut_dev_set_tsn_features(ctx_, true, true);
    ut_dev_set_user_flags(ctx_, MTL_FLAG_PTP_SHARED_MEMORY | ptp_service);

    ut_dev_log_start();
    EXPECT_EQ(ut_dev_init_pacing(ctx_), -EINVAL);
    ut_dev_log_stop();
    EXPECT_NE(strstr(ut_dev_last_err(), "MTL_FLAG_PTP_SHARED_MEMORY"), nullptr)
        << ut_dev_last_err();
  }
}

TEST_F(MtDevPacingTest, PfAutoRlCommitFailureDropsHierarchyAndRestartsPort) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ut_dev_fail_tm_commit(ctx_, -EIO);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_node_count(ctx_), 0);
  EXPECT_EQ(ut_dev_tx_queue_rl_mapping(ctx_, 0), -1);
  EXPECT_EQ(ut_dev_tx_queue_bps(ctx_, 0), 0u);
  ASSERT_EQ(ut_dev_event_count(ctx_), 1);
  EXPECT_EQ(ut_dev_event_at(ctx_, 0), UT_DEV_EVENT_PORT_START);
}

TEST_F(MtDevPacingTest, PfAutoRlFallbackFailsIfPortRestartFails) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ut_dev_fail_tm_commit(ctx_, -EIO);
  ut_dev_fail_port_start(ctx_, -EIO);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), -EIO);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_node_count(ctx_), 0);
}

/* ice gives a port 8 TX queues per TM queue group node, and the rl tree has one: a commit
 * leaves the port unable to start queue 8, so rl must not be tried at all. */
TEST_F(MtDevPacingTest, PfAutoWithMoreThan8TxQueuesSelectsTscWithNoTmCall) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 9), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(ut_dev_tm_call_count(ctx_), 0);
  EXPECT_EQ(ut_dev_event_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfRlWithMoreThan8TxQueuesFailsWithNoTmCall) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 9), 0);
  EXPECT_EQ(ut_dev_init_pacing(ctx_), -ENOTSUP);
  EXPECT_EQ(ut_dev_tm_call_count(ctx_), 0);
}

TEST_F(MtDevPacingTest, PfAutoWith8TxQueuesSelectsRl) {
  ut_dev_set_pacing_port(ctx_, false, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 8), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
}

TEST_F(MtDevPacingTest, IavfAutoWithMoreThan8TxQueuesSelectsRl) {
  ut_dev_set_pacing_port(ctx_, true, ST21_TX_PACING_WAY_AUTO);
  ASSERT_EQ(ut_dev_set_pacing_tx_queues(ctx_, 9), 0);
  ASSERT_EQ(ut_dev_init_pacing(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_RL);
}
