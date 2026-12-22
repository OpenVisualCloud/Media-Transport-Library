/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins the async delay_req tx-timestamp (t3) state machine that runs on the
 * EAL alarm thread: the sequence guard that drops a stale alarm, the deadline
 * give-up that clears t3_pending and counts a timeout, and the single-owner
 * claim that makes a cycle's result apply exactly once when t3 and t4 complete
 * concurrently on two threads.
 *
 * Run: ./build/tests/unit/UnitTest --gtest_filter='PtpT3*'
 */

#include <gtest/gtest.h>

#include <cstring>

#include "ptp/ptp_harness.h"

class PtpT3Test : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_ptp_init(), 0);
    ctx_ = ut_ptp_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_ptp_set_read_tx_ret(0); /* restore default for the next test */
    ut_ptp_set_read_tx_ns(0);
    ut_ptp_destroy(ctx_);
  }
  ut_ptp_ctx* ctx_ = nullptr;
};

/* A pending read whose sequence id no longer matches the latest delay_req is a
 * stale alarm: the handler clears t3_pending and returns without reading a
 * timestamp or counting a timeout. */
TEST_F(PtpT3Test, SequenceGuardDropsStaleAlarm) {
  ut_ptp_set_t3_sequence_id(ctx_, 7);
  ut_ptp_set_t3_pending(ctx_, true, 6); /* armed for an older delay_req */

  ut_ptp_run_t3_handler(ctx_);

  EXPECT_FALSE(ut_ptp_t3_pending(ctx_));
  EXPECT_EQ(ut_ptp_t3(ctx_), 0u);             /* no timestamp accepted */
  EXPECT_EQ(ut_ptp_stat_t3_timeout(ctx_), 0); /* not a deadline timeout */
}

/* Once the deadline has passed and the tx timestamp is still not ready, the
 * handler gives up: it clears t3_pending and increments the timeout counter so
 * the next sync starts clean. */
TEST_F(PtpT3Test, DeadlineGiveUpClearsPendingAndCounts) {
  ut_ptp_set_no_timesync(ctx_, false); /* route the read into the override */
  ut_ptp_set_read_tx_ret(-1);          /* tx timestamp not ready */
  ut_ptp_set_t3_sequence_id(ctx_, 5);
  ut_ptp_set_t3_pending(ctx_, true, 5);
  ut_ptp_set_t2(ctx_, 1000);
  ut_ptp_set_t3_deadline_ns(ctx_, 1); /* already in the past */

  ut_ptp_run_t3_handler(ctx_);

  EXPECT_FALSE(ut_ptp_t3_pending(ctx_));
  EXPECT_EQ(ut_ptp_stat_t3_timeout(ctx_), 1);
  EXPECT_EQ(ut_ptp_t3(ctx_), 0u);
}

/* A successfully read tx timestamp that predates t2 is a stale value latched by
 * an earlier cycle (the single HW slot is identity-less). It must be rejected
 * rather than accepted as t3, so a stale read on the deadline gives up instead
 * of feeding the implausible value into the result before lock. */
TEST_F(PtpT3Test, StaleTimestampBeforeT2Rejected) {
  ut_ptp_set_no_timesync(ctx_, false);
  ut_ptp_set_read_tx_ret(0);  /* read "succeeds" ... */
  ut_ptp_set_read_tx_ns(500); /* ... but returns a timestamp older than t2 */
  ut_ptp_set_t2(ctx_, 1000);
  ut_ptp_set_t3_sequence_id(ctx_, 9);
  ut_ptp_set_t3_pending(ctx_, true, 9);
  ut_ptp_set_t3_deadline_ns(ctx_, 1); /* already in the past */

  ut_ptp_run_t3_handler(ctx_);

  EXPECT_EQ(ut_ptp_t3(ctx_), 0u); /* stale value not accepted */
  EXPECT_FALSE(ut_ptp_t3_pending(ctx_));
  EXPECT_EQ(ut_ptp_stat_t3_timeout(ctx_), 1); /* went to give-up, not success */
}

/* The core race fix: when all four timestamps are present, two concurrent
 * completion attempts (t3 on the alarm thread, t4 on the rx thread) must apply
 * the result exactly once. The second attempt -- modelling the loser thread
 * that read the four stamps before the winner cleared them -- is replayed here
 * by restoring the timestamps without resetting the claim; it must be a no-op.
 */
TEST_F(PtpT3Test, ResultAppliedExactlyOncePerCycle) {
  ut_ptp_set_t1(ctx_, 1000);
  ut_ptp_set_t2(ctx_, 2000);
  ut_ptp_set_t3(ctx_, 3000);
  ut_ptp_set_t4(ctx_, 4000);

  ut_ptp_try_complete_result(ctx_); /* winner consumes the cycle */
  ASSERT_EQ(ut_ptp_stat_delta_cnt(ctx_), 1);
  EXPECT_EQ(ut_ptp_result_claimed(ctx_), 1);

  /* loser thread: it had observed all four stamps before the winner cleared
   * them, so replay that view without a fresh cycle (no claim reset) */
  ut_ptp_set_t1(ctx_, 1000);
  ut_ptp_set_t2(ctx_, 2000);
  ut_ptp_set_t3(ctx_, 3000);
  ut_ptp_set_t4(ctx_, 4000);

  ut_ptp_try_complete_result(ctx_); /* must NOT apply the result again */
  EXPECT_EQ(ut_ptp_stat_delta_cnt(ctx_), 1);
  EXPECT_EQ(ut_ptp_result_claimed(ctx_), 1);
}

/* A NIC or PMD that latches no TX timestamp (for example ixgbe without the
 * runtime IEEE1588 TX bit) makes every delay_req time out. After
 * ut_ptp_t3_no_tx_ts_limit() timeouts in a row the handler reports it once, so
 * the fault is not a silent loop of timeouts. */
class PtpT3NoTxTimestampTest : public PtpT3Test {
 protected:
  void RunOneTimeout(uint16_t seq) {
    ut_ptp_set_no_timesync(ctx_, false);
    ut_ptp_set_read_tx_ret(-1);
    ut_ptp_set_t2(ctx_, 1000);
    ut_ptp_set_t3_sequence_id(ctx_, seq);
    ut_ptp_set_t3_pending(ctx_, true, seq);
    ut_ptp_set_t3_deadline_ns(ctx_, 1);
    ut_ptp_run_t3_handler(ctx_);
  }
  void RunOneValidTxTimestamp(uint16_t seq) {
    ut_ptp_set_no_timesync(ctx_, false);
    ut_ptp_set_read_tx_ret(0);
    ut_ptp_set_read_tx_ns(2000); /* after t2: a valid t3 */
    ut_ptp_set_t2(ctx_, 1000);
    ut_ptp_set_t3_sequence_id(ctx_, seq);
    ut_ptp_set_t3_pending(ctx_, true, seq);
    ut_ptp_run_t3_handler(ctx_);
  }
};

TEST_F(PtpT3NoTxTimestampTest, TimeoutsInARowReportOnceAtTheLimit) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  ASSERT_GT(limit, 1u);

  for (uint32_t i = 1; i < limit; i++) {
    RunOneTimeout(i);
    EXPECT_EQ(ut_ptp_t3_timeout_in_a_row(ctx_), i);
    EXPECT_FALSE(ut_ptp_t3_no_tx_ts_reported(ctx_));
  }
  RunOneTimeout(limit);
  EXPECT_EQ(ut_ptp_t3_timeout_in_a_row(ctx_), limit);
  EXPECT_TRUE(ut_ptp_t3_no_tx_ts_reported(ctx_));

  RunOneTimeout(limit + 1); /* stays reported, no second report */
  EXPECT_EQ(ut_ptp_t3_timeout_in_a_row(ctx_), limit + 1);
  EXPECT_TRUE(ut_ptp_t3_no_tx_ts_reported(ctx_));
}

TEST_F(PtpT3NoTxTimestampTest, ValidTxTimestampResetsTheCount) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  RunOneValidTxTimestamp(1);
  for (uint32_t i = 2; i <= limit + 1; i++) RunOneTimeout(i);
  ASSERT_TRUE(ut_ptp_t3_no_tx_ts_reported(ctx_));
  ASSERT_FALSE(ut_ptp_no_timesync(ctx_));

  RunOneValidTxTimestamp(100);

  EXPECT_EQ(ut_ptp_t3(ctx_), 2000u);
  EXPECT_EQ(ut_ptp_t3_timeout_in_a_row(ctx_), 0u);
  EXPECT_FALSE(ut_ptp_t3_no_tx_ts_reported(ctx_));
}

/* A PF that latches no TX timestamp (an E830 PF on NetUIO in a Windows VM) never syncs,
 * so at the limit it takes TSC t2/t3 from the PHC time at the switch. */
class PtpT3SoftwareFallbackTest : public PtpT3NoTxTimestampTest {};

TEST_F(PtpT3SoftwareFallbackTest, BeforeTheLimitThePortKeepsHardwareTimestamps) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  for (uint32_t i = 1; i < limit; i++) RunOneTimeout(i);
  EXPECT_FALSE(ut_ptp_no_timesync(ctx_));
  EXPECT_FALSE(ut_ptp_calibrate_t2_t3(ctx_));
}

TEST_F(PtpT3SoftwareFallbackTest, AtTheLimitThePortSwitchesToSoftwareTimestamps) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  for (uint32_t i = 1; i < limit; i++) RunOneTimeout(i);
  const uint64_t phc_ns = 1796750000000000000ull;
  ut_ptp_set_raw_time(phc_ns);
  RunOneTimeout(limit);

  EXPECT_TRUE(ut_ptp_no_timesync(ctx_));
  EXPECT_TRUE(ut_ptp_calibrate_t2_t3(ctx_));
  EXPECT_EQ(ut_ptp_t3(ctx_), 0u); /* this cycle is dropped */
  /* the time of the port continues from the PHC time, within 1 s */
  int64_t jump = (int64_t)(ut_ptp_now(ctx_) - phc_ns);
  EXPECT_GE(jump, 0);
  EXPECT_LT(jump, 1000000000);
}

/* A failed PHC read gives 0, which would set the time of the port to the TSC time. */
TEST_F(PtpT3SoftwareFallbackTest, AFailedPhcReadAtTheLimitWaitsForTheNextTimeout) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  for (uint32_t i = 1; i < limit; i++) RunOneTimeout(i);
  const uint64_t phc_ns = 1796750000000000000ull;
  ut_ptp_set_raw_time(phc_ns);
  ut_ptp_set_read_time_ret(-1);
  ut_ptp_log_start();
  RunOneTimeout(limit);
  ut_ptp_log_stop();
  EXPECT_FALSE(ut_ptp_no_timesync(ctx_));
  EXPECT_EQ(strstr(ut_ptp_log_text(), "software timestamps now"), nullptr)
      << ut_ptp_log_text();

  ut_ptp_set_read_time_ret(0);
  ut_ptp_log_start();
  RunOneTimeout(limit + 1);
  ut_ptp_log_stop();
  ASSERT_TRUE(ut_ptp_no_timesync(ctx_));
  EXPECT_NE(strstr(ut_ptp_log_text(), "software timestamps now"), nullptr)
      << ut_ptp_log_text();
  int64_t jump = (int64_t)(ut_ptp_now(ctx_) - phc_ns);
  EXPECT_GE(jump, 0);
  EXPECT_LT(jump, 1000000000);
}

TEST_F(PtpT3SoftwareFallbackTest, APortThatLatchedATxTimestampKeepsHardwareTimestamps) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  RunOneValidTxTimestamp(1);
  for (uint32_t i = 2; i <= 2 * limit; i++) {
    RunOneTimeout(i);
    EXPECT_FALSE(ut_ptp_no_timesync(ctx_)) << "timeout " << i;
  }
}

/* A port that never latched a TX timestamp has no averages: the test sets them by hand
 * to see that the switch clears them for the TSC timestamps. */
TEST_F(PtpT3SoftwareFallbackTest, TheSwitchClearsAveragesSetByHand) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  for (uint32_t i = 1; i < limit; i++) RunOneTimeout(i);
  ut_ptp_set_expect_t2_t1_delta_avg(ctx_, 500);
  ut_ptp_set_expect_t4_t3_delta_avg(ctx_, 600);
  ut_ptp_set_delta_result_cnt(ctx_, 10);
  RunOneTimeout(limit);

  ASSERT_TRUE(ut_ptp_no_timesync(ctx_));
  EXPECT_EQ(ut_ptp_expect_t2_t1_delta_avg(ctx_), 0);
  EXPECT_EQ(ut_ptp_expect_t4_t3_delta_avg(ctx_), 0);
  EXPECT_EQ(ut_ptp_delta_result_cnt(ctx_), 0u);
}

/* The NIC compares the TSN launch time with the PHC, so the PHC must stay synced. */
TEST_F(PtpT3SoftwareFallbackTest, ATsnPortKeepsHardwareTimestamps) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  ut_ptp_set_tsn_pacing(ctx_);
  ut_ptp_log_start();
  for (uint32_t i = 1; i <= limit; i++) RunOneTimeout(i);
  ut_ptp_log_stop();

  EXPECT_FALSE(ut_ptp_no_timesync(ctx_));
  EXPECT_NE(strstr(ut_ptp_log_text(), "tsn"), nullptr) << ut_ptp_log_text();
}

/* Port R launches by the PHC that the PTP of port P syncs, as both are on one device. */
TEST_F(PtpT3SoftwareFallbackTest, ATscPortOfATsnInstanceKeepsHardwareTimestamps) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  ut_ptp_set_tsn_pacing_on_r(ctx_);
  for (uint32_t i = 1; i <= 2 * limit; i++) RunOneTimeout(i);

  EXPECT_FALSE(ut_ptp_no_timesync(ctx_));
}

TEST_F(PtpT3SoftwareFallbackTest, TheSwitchHappensOnce) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  for (uint32_t i = 1; i <= limit; i++) RunOneTimeout(i);
  int64_t delta = ut_ptp_no_timesync_delta(ctx_);
  ut_ptp_set_raw_time(5); /* a later PHC value must not move the offset */
  ut_ptp_set_t3_sequence_id(ctx_, limit + 1);
  ut_ptp_set_t3_pending(ctx_, true, limit + 1);
  ut_ptp_set_t3_deadline_ns(ctx_, 1);
  ut_ptp_run_t3_handler(ctx_); /* software t3 now: after t2, so it completes */
  EXPECT_TRUE(ut_ptp_no_timesync(ctx_));
  EXPECT_EQ(ut_ptp_no_timesync_delta(ctx_), delta);
  EXPECT_EQ(ut_ptp_t3_timeout_in_a_row(ctx_), 0u);
}

/* A t2 after each software t3 makes the handler time out again on a switched port. */
TEST_F(PtpT3SoftwareFallbackTest, ATimeoutAfterTheSwitchDoesNotSwitchAgain) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  for (uint32_t i = 1; i <= limit; i++) RunOneTimeout(i);
  ASSERT_TRUE(ut_ptp_no_timesync(ctx_));
  int64_t delta = ut_ptp_no_timesync_delta(ctx_);
  ut_ptp_set_raw_time(5);
  ut_ptp_set_delta_result_cnt(ctx_, 10);
  ut_ptp_set_t2(ctx_, UINT64_MAX);
  ut_ptp_set_t3_sequence_id(ctx_, limit + 1);
  ut_ptp_set_t3_pending(ctx_, true, limit + 1);
  ut_ptp_set_t3_deadline_ns(ctx_, 1);
  ut_ptp_run_t3_handler(ctx_);

  ASSERT_EQ(ut_ptp_t3_timeout_in_a_row(ctx_), limit + 1);
  EXPECT_EQ(ut_ptp_no_timesync_delta(ctx_), delta);
  EXPECT_EQ(ut_ptp_delta_result_cnt(ctx_), 10u);
}

/* With software timestamps, t3 is the TSC time of the TX burst. An alarm that
 * reads it later makes t3 late by the delay of the alarm thread. */
TEST_F(PtpT3Test, NoTimesyncTakesT3AtTheTxBurst) {
  ut_ptp_set_tx_pool(ctx_);
  uint64_t before = ut_ptp_now(ctx_);
  ut_ptp_run_delay_req_task(ctx_);
  uint64_t after = ut_ptp_now(ctx_);

  EXPECT_EQ(ut_ptp_tx_bursts(), 1);
  EXPECT_FALSE(ut_ptp_t3_pending(ctx_));
  EXPECT_GE(ut_ptp_t3(ctx_), before);
  EXPECT_LE(ut_ptp_t3(ctx_), after);
}

/* With software timestamps, a follow_up sends the delay_req at once, with no alarm. */
TEST_F(PtpT3Test, NoTimesyncFollowUpSendsTheDelayReqAtOnce) {
  const uint8_t seq = 7;
  uint8_t follow_up[44] = {0};
  follow_up[0] = 8; /* follow_up */
  follow_up[1] = 2; /* PTP version */
  follow_up[31] = seq;
  for (int i = 34; i < 44; i++) follow_up[i] = 1; /* precise origin timestamp */
  ut_ptp_set_tx_pool(ctx_);
  ut_ptp_set_master_initialized(ctx_, true);
  ut_ptp_set_t2_sequence_id(ctx_, seq);

  ASSERT_EQ(ut_ptp_parse(ctx_, follow_up, sizeof(follow_up)), 0);

  EXPECT_EQ(ut_ptp_tx_bursts(), 1);
  EXPECT_NE(ut_ptp_t3(ctx_), 0u);
}

TEST_F(PtpT3SoftwareFallbackTest, ThePortSwitchesAtTheLimitAndNotBefore) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  for (uint32_t i = 1; i < limit; i++) {
    RunOneTimeout(i);
    ASSERT_FALSE(ut_ptp_no_timesync(ctx_)) << "timeout " << i;
  }
  RunOneTimeout(limit);
  EXPECT_TRUE(ut_ptp_no_timesync(ctx_));
}

TEST_F(PtpT3SoftwareFallbackTest, APortThatLatchedKeepsHardwareTimestampsFor100Timeouts) {
  RunOneValidTxTimestamp(1);
  for (uint32_t i = 2; i <= 101; i++) {
    RunOneTimeout(i);
    ASSERT_FALSE(ut_ptp_no_timesync(ctx_)) << "timeout " << i;
  }
  EXPECT_EQ(ut_ptp_t3_timeout_in_a_row(ctx_), 100u);
  EXPECT_FALSE(ut_ptp_calibrate_t2_t3(ctx_));
}

TEST_F(PtpT3SoftwareFallbackTest, ALatchedPortReportsOnceAndKeepsHardwareTimestamps) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  RunOneValidTxTimestamp(1);
  ut_ptp_log_start();
  for (uint32_t i = 2; i <= 3 * limit; i++) RunOneTimeout(i);
  ut_ptp_log_stop();

  EXPECT_EQ(ut_ptp_log_errs(), 1) << ut_ptp_log_text();
  EXPECT_NE(strstr(ut_ptp_log_text(), "keeps hardware timestamps"), nullptr)
      << ut_ptp_log_text();
}

TEST_F(PtpT3SoftwareFallbackTest, ATsnPortReportsOnce) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  ut_ptp_set_tsn_pacing(ctx_);
  ut_ptp_log_start();
  for (uint32_t i = 1; i <= 3 * limit; i++) {
    RunOneTimeout(i);
    ASSERT_FALSE(ut_ptp_no_timesync(ctx_)) << "timeout " << i;
  }
  ut_ptp_log_stop();

  EXPECT_EQ(ut_ptp_log_errs(), 1) << ut_ptp_log_text();
}

TEST_F(PtpT3SoftwareFallbackTest, ATsnPortThatLatchedKeepsHardwareTimestamps) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  ut_ptp_set_tsn_pacing(ctx_);
  RunOneValidTxTimestamp(1);
  for (uint32_t i = 2; i <= 2 * limit; i++) RunOneTimeout(i);
  EXPECT_FALSE(ut_ptp_no_timesync(ctx_));
}

/* Nothing adjusts the PHC after the switch, so the NIC RX timestamps run free. */
TEST_F(PtpT3SoftwareFallbackTest, TheSwitchLogsThatRxHardwareTimestampsRunFree) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  ut_ptp_log_start();
  for (uint32_t i = 1; i <= limit; i++) RunOneTimeout(i);
  ut_ptp_log_stop();
  EXPECT_NE(strstr(ut_ptp_log_text(), "rx hardware timestamps of the port run free"),
            nullptr)
      << ut_ptp_log_text();
}

/* After the switch the servo runs in the TSC time, which a free PHC stamp is not in. */
TEST_F(PtpT3SoftwareFallbackTest, AfterTheSwitchRxHardwareTimestampsAreNotCorrected) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  ut_ptp_set_timesync_feature(ctx_);
  for (uint32_t i = 1; i <= limit; i++) RunOneTimeout(i);
  ASSERT_TRUE(ut_ptp_no_timesync(ctx_));
  /* 2^30 ns after the last sync at a coefficient of 1 + 2^-20: a correction of 2^10 ns */
  constexpr uint64_t kLastSyncNs = 1ull << 40;
  constexpr uint64_t kStampNs = kLastSyncNs + (1ull << 30);
  ut_ptp_set_last_sync_ts(ctx_, kLastSyncNs);
  ut_ptp_set_coefficient(ctx_, 1.0 + 1.0 / 1048576.0);

  EXPECT_EQ(ut_ptp_mbuf_time_stamp(ctx_, kStampNs), kStampNs);
}

TEST_F(PtpT3SoftwareFallbackTest, TheSwitchLogsThatPtpTakesSoftwareTimestamps) {
  uint32_t limit = ut_ptp_t3_no_tx_ts_limit();
  ut_ptp_log_start();
  for (uint32_t i = 1; i <= limit; i++) RunOneTimeout(i);
  ut_ptp_log_stop();
  EXPECT_NE(strstr(ut_ptp_log_text(), "takes software timestamps"), nullptr)
      << ut_ptp_log_text();
}

/* A VF has no timesync from init: t3 comes from the TSC at the burst, with no alarm. */
TEST_F(PtpT3Test, ASoftwarePortNeverWaitsForATxTimestamp) {
  ut_ptp_set_tx_pool(ctx_);
  for (int i = 0; i < 3; i++) {
    ut_ptp_set_t3(ctx_, 0);
    ut_ptp_run_delay_req_task(ctx_);
    EXPECT_FALSE(ut_ptp_t3_pending(ctx_));
    EXPECT_NE(ut_ptp_t3(ctx_), 0u);
  }
  EXPECT_EQ(ut_ptp_tx_bursts(), 3);
  EXPECT_EQ(ut_ptp_stat_t3_timeout(ctx_), 0);
  EXPECT_TRUE(ut_ptp_no_timesync(ctx_));
}
