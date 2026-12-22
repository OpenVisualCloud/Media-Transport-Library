/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins tv_pacing_train() in st_tx_video_pacing.c: the RL training at session create
 * fills the queue with a whole ring of pads and keeps it full, and the session then
 * paces packet 0 of the first frames as if that queue were idle. Training traffic still
 * queued at return makes them leave late, behind it.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxRl*Train*Test.*'
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <tuple>

#include "session/st20_tx_harness.h"
#include "session/stderr_capture.h"

namespace {
/* shaper time of one pad: the 1080p59.94 GPM_SL trs, ~3707 ns, a pad interval of ~440
 * short */
constexpr long double kPadNs = 3699;
/* the 1080p59.94 BPM trs, ~3892 ns, a pad interval of ~500 short */
constexpr long double kBpmPadNs = 3884;
}  // namespace

class St20TxRlTrainingTest : public ::testing::TestWithParam<uint16_t> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_P(St20TxRlTrainingTest, TrainingTrafficDrainsBeforeTheSessionStarts) {
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, GetParam(), kPadNs, false));
  ASSERT_GT(ut_txv_pad_interval(ctx_), 32); /* the training measured the queue */

  EXPECT_EQ(0u, ut_txv_train_queued_ns(ctx_));
  /* as long as the ring needs, rounded up to the next us */
  EXPECT_GE(ut_txv_slept_ns(ctx_), GetParam() * kPadNs);
  EXPECT_LE(ut_txv_slept_ns(ctx_), GetParam() * kPadNs + 1000);
}

/* the pre-arm queues NORMAL pads only, but BPM trains on a frame's pads, a quarter of
 * them EXTRA and 6 bytes longer: the plan needs the NORMAL pad's drain, not the mean */
TEST_P(St20TxRlTrainingTest, PreArmDrainIsTheNormalPads) {
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, GetParam(), kBpmPadNs, true));
  ASSERT_GT(ut_txv_pad_interval(ctx_), 32);

  /* 1 ps a pad, 0.13 ns over a 128-pad warm-up; the mock times a frame to the ns */
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs, 0.001L);
}

/* a double resolves a ~1.79e18 ns TAI instant to 256 ns, no divisor of a BPM frame */
TEST_P(St20TxRlTrainingTest, TaiScalePtpTimeKeepsTheDrainExact) {
  ut_txv_set_mock_ptp_time(ctx_, 1790000000123456789ull);
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, GetParam(), kBpmPadNs, true));
  ASSERT_GT(ut_txv_pad_interval(ctx_), 32);

  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs, 0.001L);
}

INSTANTIATE_TEST_SUITE_P(NbTxDesc, St20TxRlTrainingTest, ::testing::Values(512, 2048));

/* 4320p59.94 needs ~5.2 GB/s, whose square is past 2^64; an E810 VF queue set to it
 * drains 8.6% short, so the retrain must program a faster queue */
TEST_F(St20TxRlTrainingTest, RetrainAbove4GBpsSpeedsTheQueueUp) {
  ASSERT_EQ(0, ut_txv_train_rl_gpm_sl(ctx_, ST20_FMT_YUV_422_10BIT, 7680, 4320,
                                      ST_FPS_P59_94, 1.094L));

  EXPECT_GT(ut_txv_pad_interval(ctx_), 32);
  EXPECT_LT(ut_txv_rl_drain(ctx_, 0), ut_txv_pacing_trs(ctx_));
}

/* an E810 VF measured 4320p59.94 8.6% short at a 41.7 and a 45.9 Gb/s shaper alike, as
 * one pad a burst call is CPU bound: training must measure the shaper, not the CPU */
TEST_F(St20TxRlTrainingTest, TrainingOutpacesASlowBurstCall) {
  ut_txv_set_train_burst_trs(ctx_, 1.094L);

  ASSERT_EQ(0, ut_txv_train_rl_gpm_sl(ctx_, ST20_FMT_YUV_422_10BIT, 7680, 4320,
                                      ST_FPS_P59_94, 0.997L));

  EXPECT_GT(ut_txv_pad_interval(ctx_), 32);
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), ut_txv_pacing_trs(ctx_) * 0.997L, 0.001L);
}

/* the PTP servo still steps when mt_ptp_wait_stable() returns: the training times the
 * queue on the TSC */
TEST_F(St20TxRlTrainingTest, PtpStepsDuringTheMeasureKeepTheTrainedDrain) {
  ut_txv_set_train_ptp_step(ctx_, -31970LL * 1000 * 1000 * 1000);

  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs, true));
  EXPECT_GT(ut_txv_pad_interval(ctx_), 32);
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs, 0.001L);
  EXPECT_LT(ut_txv_slept_ns(ctx_), 2 * 512 * kBpmPadNs);
}

/* the VRX model runs on the RTP clock, PTP time (ST 2110-21 6.6.2): a pad that drains in
 * kBpmPadNs of TSC time takes 100 ppm more of PTP time */
TEST_F(St20TxRlTrainingTest, PtpFasterThanTheTscTrainsThePtpDrain) {
  ut_txv_set_train_ptp_ppm(ctx_, 100);

  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs, true));
  EXPECT_GT(ut_txv_pad_interval(ctx_), 32);
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs * 1.0001L, 0.01L);
}

/* an offset of up to 500 ppm is the rate of the PTP clock, more is a PTP step */
TEST_F(St20TxRlTrainingTest, Ptp499PpmFasterThanTheTscTrainsThePtpDrain) {
  ut_txv_set_train_ptp_ppm(ctx_, 499);

  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs, true));
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs * 1.000499L, 0.01L);
}

TEST_F(St20TxRlTrainingTest, Ptp501PpmFasterThanTheTscTrainsTheTscDrainAndKeepsNone) {
  ut_txv_set_train_ptp_ppm(ctx_, 501);
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs, true));
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs, 0.01L);
  ut_txv_set_train_ptp_ppm(ctx_, 0);

  /* a faster queue trains another drain */
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs - 5, true));
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs - 5, 0.01L);
}

/* the PTP time steps in half of the 71 frames of the first measure, ~1.2 s, and in none
 * of the second, which gives the rate in PTP time */
TEST_F(St20TxRlTrainingTest, PtpStepsInTheFirstMeasureTrainThePtpDrainOfTheSecond) {
  ut_txv_set_train_ptp_step(ctx_, -31970LL * 1000 * 1000 * 1000);
  ut_txv_set_train_ptp_step_for(ctx_, 600ull * 1000 * 1000);
  ut_txv_set_train_ptp_ppm(ctx_, 100);

  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs, true));
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs * 1.0001L, 0.01L);
}

/* a rate on the TSC is no PTP rate: a later session at that rate trains its own */
TEST_F(St20TxRlTrainingTest, TscFallbackRateIsNotKeptForTheNextTraining) {
  ut_txv_set_train_ptp_step(ctx_, -31970LL * 1000 * 1000 * 1000);
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs, true));
  ut_txv_set_train_ptp_step(ctx_, 0);

  /* a faster queue trains another drain */
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs - 5, true));
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs - 5, 0.001L);
}

/* a queue slower than the rate retrains on a TSC rate: its corrected rate is not kept */
TEST_F(St20TxRlTrainingTest, TscFallbackRetrainRateIsNotKept) {
  uint64_t bps = 0;
  ut_txv_set_train_ptp_step(ctx_, -31970LL * 1000 * 1000 * 1000);

  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
  EXPECT_EQ(-EINVAL, ut_txv_trained_bps(ctx_, &bps));
}

/* with nothing kept, one retrain bounds a queue that takes no new rate */
TEST_F(St20TxRlTrainingTest, TscFallbackRetrainsOnceOnAQueueThatKeepsItsRate) {
  ut_txv_set_train_ptp_step(ctx_, -31970LL * 1000 * 1000 * 1000);
  ut_txv_set_train_rate_fixed(ctx_, true);

  EXPECT_EQ(-EINVAL, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
}

/* the retrain rate assumes a queue at the session rate: a second round, on the retrained
 * queue, changes no rate and keeps no record before it fails */
TEST_F(St20TxRlTrainingTest, TscFallbackSecondRoundOutOfRangeChangesNoRate) {
  uint64_t bps = 0;
  ut_txv_set_train_ptp_step(ctx_, -31970LL * 1000 * 1000 * 1000);
  ut_txv_set_train_rate_no_speedup(ctx_, true);

  EXPECT_EQ(-EINVAL, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
  EXPECT_EQ(ut_txv_train_rate_sets(ctx_), 1);
  EXPECT_EQ(-EINVAL, ut_txv_trained_bps(ctx_, &bps));
}

/* the pad record of the rate on another queue rate has no bps: a failed retrain with no
 * bps record must keep it */
TEST_F(St20TxRlTrainingTest, TscFallbackFailedRetrainKeepsAPadRecordOfTheRate) {
  float pad_interval = 0;
  ut_txv_set_ptp_wait_ret(-ETIMEDOUT); /* lays the session out, no training */
  ASSERT_EQ(-ETIMEDOUT, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
  ut_txv_set_ptp_wait_ret(0);
  const uint64_t rl_bps = ut_txv_session_rl_bps(ctx_);
  const uint64_t other_queue_bps = ut_txv_queue_request_bps(ctx_) + 1;
  ASSERT_EQ(0, ut_txv_pad_result_add(ctx_, rl_bps, other_queue_bps, 5000, 1200, 4, 500));
  ut_txv_set_train_ptp_step(ctx_, -31970LL * 1000 * 1000 * 1000);
  ut_txv_set_train_rate_no_speedup(ctx_, true);

  ASSERT_EQ(-EINVAL, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
  EXPECT_EQ(0, ut_txv_pad_result_search(ctx_, rl_bps, other_queue_bps, 5000, 1200, 4,
                                        &pad_interval));
}

/* a servo phase step of 200 us, 169 ppm of the 1.18 s of frames, in one frame of the
 * middle: the trim drops that frame, as it is no frequency offset */
TEST_F(St20TxRlTrainingTest, OnePtpPhaseStepKeepsTheDrainOfNoStep) {
  ut_txv_ctx* no_step = ut_txv_create();
  ASSERT_NE(no_step, nullptr);
  ASSERT_EQ(0, ut_txv_train_rl_gpm_sl(no_step, ST20_FMT_YUV_422_10BIT, 3840, 2160,
                                      ST_FPS_P59_94, 0.997L));
  const long double want = ut_txv_rl_drain(no_step, 0);
  ut_txv_destroy(no_step);
  ut_txv_set_train_ptp_step_once(ctx_, 200ll * 1000, 600ull * 1000 * 1000);

  ASSERT_EQ(0, ut_txv_train_rl_gpm_sl(ctx_, ST20_FMT_YUV_422_10BIT, 3840, 2160,
                                      ST_FPS_P59_94, 0.997L));
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), want, want * 1e-6L);
}

/* a queue 100 times slower than its rate: the drain wait stays near the ring time at the
 * queue rate, not the 190 ms the measured rate gives */
TEST_F(St20TxRlTrainingTest, SlowQueueDrainWaitIsBoundedByTheQueueRate) {
  const long double slow_pad_ns = 100 * kPadNs;

  ut_txv_train_rl_pacing(ctx_, 512, slow_pad_ns, false);

  EXPECT_LT(ut_txv_slept_ns(ctx_), 512 * slow_pad_ns / 10);
}

/* a measure of no time gives an infinite rate: a failed training, no retrain */
TEST_F(St20TxRlTrainingTest, InfiniteMeasuredRateFailsTheTraining) {
  EXPECT_EQ(-EIO, ut_txv_train_rl_pacing(ctx_, 512, 0, false));
  EXPECT_LE(ut_txv_slept_ns(ctx_), 2 * 512 * kPadNs);
}

TEST_F(St20TxRlTrainingTest, FailedTrainingSaysTheSessionFallsBackToTsc) {
  const int wait_ret = -ETIMEDOUT;
  ut_txv_set_ptp_wait_ret(wait_ret);
  int ret = -1;

  const std::string log = ut_session::capture_stderr(
      [&] { ret = ut_txv_init_rl_pacing(ctx_, 1, 0, false, nullptr, false); });

  ASSERT_EQ(0, ret);
  EXPECT_EQ(0u, ut_txv_pacing_warm_pkts(ctx_)); /* RL warms up, TSC does not */
  const std::string want =
      "rl training fail " + std::to_string(wait_ret) + ", fallback to tsc pacing";
  EXPECT_NE(std::string::npos, log.find(want)) << log;
}

/* Explicit RL (not AUTO) must not silently fall back to TSC when RL training fails. */
TEST_F(St20TxRlTrainingTest, ExplicitRlFailedTrainingDoesNotFallbackToTsc) {
  ut_txv_set_user_pacing_way(ctx_, UT_TXV_PACING_RL);
  ut_txv_set_ptp_wait_ret(-ETIMEDOUT);

  int ret = ut_txv_init_rl_pacing(ctx_, 1, 0, false, nullptr, false);
  ut_txv_set_ptp_wait_ret(0);

  EXPECT_TRUE(ret < 0 || ut_txv_session_pacing_way(ctx_, 0) != UT_TXV_PACING_TSC);
}

/* A queue that does not follow the retrain within the process, as an E810 VF under ice
 * 2.4.5: training measures it far past the rate, programs it 30 times slower, measures it
 * unchanged and falls back to TSC. */
class St20TxRlTrainingFallbackTest : public St20TxRlTrainingTest {
 protected:
  void FallBack() {
    ut_txv_set_train_rate_deferred(ctx_, true);
    ut_txv_set_train_init_pacing(ctx_, true);
    ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kPadNs / 30, false));
    ASSERT_EQ(0u, ut_txv_pacing_warm_pkts(ctx_)); /* TSC */
  }
};

/* the PF applies the retrain rate later, to the TSC session or the next process */
TEST_F(St20TxRlTrainingFallbackTest, TscFallbackTakesTheQueueOffItsShaper) {
  ASSERT_NO_FATAL_FAILURE(FallBack());

  EXPECT_EQ(0u, ut_txv_rl_queue_bps(ctx_, 0));
}

TEST_F(St20TxRlTrainingFallbackTest, NextSessionOfTheRateAsksForItsOwnRate) {
  ASSERT_NO_FATAL_FAILURE(FallBack());

  EXPECT_EQ(ut_txv_session_rl_bps(ctx_), ut_txv_queue_request_bps(ctx_));
}

/* a pre-trained pad_interval is the mean of the training pads of one mix: a session of
 * another mix at the same rate trains its own */
class St20TxRlPreTrainTest : public St20TxRlTrainingTest {
 protected:
  /* trains a BPM frame-level session, a quarter of its pads EXTRA */
  void TrainBpmFrames() {
    ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs, true));
    trained_ = ut_txv_pad_interval(ctx_);
    slept_ns_ = ut_txv_slept_ns(ctx_);
  }
  float trained_ = 0;
  uint64_t slept_ns_ = 0;
};

TEST_F(St20TxRlPreTrainTest, SamePadMixReusesThePreTrainedInterval) {
  TrainBpmFrames();

  /* a faster queue would train another pad_interval */
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs - 5, true));

  EXPECT_EQ(ut_txv_pad_interval(ctx_), trained_);
  EXPECT_EQ(ut_txv_slept_ns(ctx_), slept_ns_);
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs, 0.001L);
}

/* RTP level trains on NORMAL pads only, at the same rate */
TEST_F(St20TxRlPreTrainTest, PreTrainedIntervalOfAnotherPadMixIsNotReused) {
  TrainBpmFrames();
  ut_txv_set_rtp_level(ctx_, true);

  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, kBpmPadNs, true));

  EXPECT_GT(ut_txv_slept_ns(ctx_), slept_ns_);
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), kBpmPadNs, 0.001L);
}

/* the rate was retrained for the first mix already: the session falls back to TSC */
TEST_F(St20TxRlPreTrainTest, AnotherPadMixOnARetrainedRateGivesUpTheRl) {
  TrainBpmFrames();
  ASSERT_EQ(0, ut_txv_add_trained_bps(ctx_, 1));
  ut_txv_set_rtp_level(ctx_, true);

  /* a queue slower than the rate */
  EXPECT_EQ(-EINVAL, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
}

/* the retrain another session made and trained on stays the rate's past that fallback */
TEST_F(St20TxRlPreTrainTest, FallbackOnAnotherSessionsRetrainKeepsIt) {
  ut_txv_set_rtp_level(ctx_, true);
  /* a queue slower than the rate: retrained */
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
  const uint64_t retrained_bps = ut_txv_rl_queue_bps(ctx_, 0);
  ASSERT_GT(retrained_bps, ut_txv_session_rl_bps(ctx_));
  ut_txv_set_rtp_level(ctx_, false);
  ut_txv_set_train_init_pacing(ctx_, true);

  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
  ASSERT_EQ(0u, ut_txv_pacing_warm_pkts(ctx_)); /* TSC */

  EXPECT_EQ(retrained_bps, ut_txv_queue_request_bps(ctx_));
}

/* A retrain of the rate for another mix programs later sessions of the first mix on
 * faster queues too, which drain faster than it trained: they train their own. */
TEST_F(St20TxRlPreTrainTest, PreTrainedIntervalIsKeyedByTheQueueRate) {
  TrainBpmFrames();
  const uint64_t trained_bps = ut_txv_rl_queue_bps(ctx_, 0);
  ut_txv_set_rtp_level(ctx_, true);
  /* a queue slower than the rate: retrained */
  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, 3900, true));
  const uint64_t retrained_bps = ut_txv_rl_queue_bps(ctx_, 0);
  ASSERT_GT(retrained_bps, trained_bps);
  ut_txv_set_rtp_level(ctx_, false);
  const uint64_t slept_ns = ut_txv_slept_ns(ctx_);
  const long double pad_ns = kBpmPadNs * trained_bps / retrained_bps;

  ASSERT_EQ(0, ut_txv_train_rl_pacing(ctx_, 512, pad_ns, true));

  EXPECT_EQ(ut_txv_rl_queue_bps(ctx_, 0), retrained_bps);
  EXPECT_GT(ut_txv_slept_ns(ctx_), slept_ns);
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), pad_ns, 0.001L);
}

TEST_F(St20TxRlPreTrainTest, PreTrainedIntervalMatchesTheRatesAndTheWholeMix) {
  float pad_interval = 0;
  ASSERT_EQ(0, ut_txv_pad_result_add(ctx_, 1000, 1005, 5000, 1200, 4, 512.5f));

  EXPECT_EQ(0, ut_txv_pad_result_search(ctx_, 1000, 1005, 5000, 1200, 4, &pad_interval));
  EXPECT_EQ(pad_interval, 512.5f);
  EXPECT_EQ(-EINVAL,
            ut_txv_pad_result_search(ctx_, 1001, 1005, 5000, 1200, 4, &pad_interval));
  EXPECT_EQ(-EINVAL,
            ut_txv_pad_result_search(ctx_, 1000, 1000, 5000, 1200, 4, &pad_interval));
  EXPECT_EQ(-EINVAL,
            ut_txv_pad_result_search(ctx_, 1000, 1005, 5001, 1200, 4, &pad_interval));
  EXPECT_EQ(-EINVAL,
            ut_txv_pad_result_search(ctx_, 1000, 1005, 5000, 1201, 4, &pad_interval));
  EXPECT_EQ(-EINVAL,
            ut_txv_pad_result_search(ctx_, 1000, 1005, 5000, 1200, 5, &pad_interval));
}

/* GPM_SL: a line whose bytes do not split evenly into pkts ends in a shorter LINE_TAIL
 * pkt, which the shaper drains by its bytes; training on NORMAL pads only overstates a
 * frame's time, so the trained pad_interval leaves the frame short of its active time */
namespace {

struct LineTailCase {
  const char* name;
  enum st20_fmt fmt;
  uint32_t width;
  uint32_t height;
  uint32_t line_tail_pkts;
};

class St20TxRlTrainLineTailTest : public ::testing::TestWithParam<LineTailCase> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

/* the queue drains a NORMAL pad 0.3% faster than trs, which the pads fill */
TEST_P(St20TxRlTrainLineTailTest, FrameFillsItsActiveTime) {
  const LineTailCase& c = GetParam();
  ASSERT_EQ(0,
            ut_txv_train_rl_gpm_sl(ctx_, c.fmt, c.width, c.height, ST_FPS_P25, 0.997L));
  ASSERT_EQ(ut_txv_line_tail_pkts(ctx_), c.line_tail_pkts);
  ASSERT_GT(ut_txv_pad_interval(ctx_), 32);
  const long double trs = ut_txv_pacing_trs(ctx_);
  const int total = ut_txv_pipe_total_pkts(ctx_);
  const long double active = trs * total;
  const long double frame = ut_txv_gpm_sl_frame_ns(ctx_);
  /* RL starts a frame vrx pkts early: ST 2110-21's narrow VRX, max(8, pkts / (27000 *
   * frame time)) at these 25 fps, less the 4 pkts tv_init_pacing() keeps */
  const long double vrx = std::floor(std::max(8.0L, total / (27000 / 25.0L))) - 4;

  /* a frame ending more than a pkt early pushes VRX up a pkt by its end; one ending
   * more than vrx trs late underflows VRX */
  EXPECT_GE(frame, active - trs) << "ends " << (active - frame) / trs << " trs early";
  EXPECT_LE(frame, active + vrx * trs)
      << "ends " << (frame - active) / trs << " trs late, vrx " << vrx;
  /* the pre-arm queues NORMAL pads: the plan keeps the NORMAL pad's drain */
  EXPECT_NEAR(ut_txv_rl_drain(ctx_, 0), trs * 0.997L, 0.001L);
}

/* the nine st20p transport formats at the four common rasters; the tail count pins
 * which of them end each line in a shorter pkt */
INSTANTIATE_TEST_SUITE_P(
    GpmSl, St20TxRlTrainLineTailTest,
    ::testing::Values(
        LineTailCase{"Yuv422_8bit720p", ST20_FMT_YUV_422_8BIT, 1280, 720, 0},
        LineTailCase{"Yuv422_8bit1080p", ST20_FMT_YUV_422_8BIT, 1920, 1080, 0},
        LineTailCase{"Yuv422_8bit2160p", ST20_FMT_YUV_422_8BIT, 3840, 2160, 0},
        LineTailCase{"Yuv422_8bit4320p", ST20_FMT_YUV_422_8BIT, 7680, 4320, 4320},
        LineTailCase{"Yuv422_10bit720p", ST20_FMT_YUV_422_10BIT, 1280, 720, 720},
        LineTailCase{"Yuv422_10bit1080p", ST20_FMT_YUV_422_10BIT, 1920, 1080, 0},
        LineTailCase{"Yuv422_10bit2160p", ST20_FMT_YUV_422_10BIT, 3840, 2160, 2160},
        LineTailCase{"Yuv422_10bit4320p", ST20_FMT_YUV_422_10BIT, 7680, 4320, 4320},
        LineTailCase{"Yuv422_12bit720p", ST20_FMT_YUV_422_12BIT, 1280, 720, 720},
        LineTailCase{"Yuv422_12bit1080p", ST20_FMT_YUV_422_12BIT, 1920, 1080, 0},
        LineTailCase{"Yuv422_12bit2160p", ST20_FMT_YUV_422_12BIT, 3840, 2160, 2160},
        LineTailCase{"Yuv422_12bit4320p", ST20_FMT_YUV_422_12BIT, 7680, 4320, 4320},
        LineTailCase{"Yuv444_10bit720p", ST20_FMT_YUV_444_10BIT, 1280, 720, 0},
        LineTailCase{"Yuv444_10bit1080p", ST20_FMT_YUV_444_10BIT, 1920, 1080, 0},
        LineTailCase{"Yuv444_10bit2160p", ST20_FMT_YUV_444_10BIT, 3840, 2160, 2160},
        LineTailCase{"Yuv444_10bit4320p", ST20_FMT_YUV_444_10BIT, 7680, 4320, 4320},
        LineTailCase{"Yuv444_12bit720p", ST20_FMT_YUV_444_12BIT, 1280, 720, 0},
        LineTailCase{"Yuv444_12bit1080p", ST20_FMT_YUV_444_12BIT, 1920, 1080, 1080},
        LineTailCase{"Yuv444_12bit2160p", ST20_FMT_YUV_444_12BIT, 3840, 2160, 2160},
        LineTailCase{"Yuv444_12bit4320p", ST20_FMT_YUV_444_12BIT, 7680, 4320, 4320},
        LineTailCase{"Rgb10bit720p", ST20_FMT_RGB_10BIT, 1280, 720, 0},
        LineTailCase{"Rgb10bit1080p", ST20_FMT_RGB_10BIT, 1920, 1080, 0},
        LineTailCase{"Rgb10bit2160p", ST20_FMT_RGB_10BIT, 3840, 2160, 2160},
        LineTailCase{"Rgb10bit4320p", ST20_FMT_RGB_10BIT, 7680, 4320, 4320},
        LineTailCase{"Rgb12bit720p", ST20_FMT_RGB_12BIT, 1280, 720, 0},
        LineTailCase{"Rgb12bit1080p", ST20_FMT_RGB_12BIT, 1920, 1080, 1080},
        LineTailCase{"Rgb12bit2160p", ST20_FMT_RGB_12BIT, 3840, 2160, 2160},
        LineTailCase{"Rgb12bit4320p", ST20_FMT_RGB_12BIT, 7680, 4320, 4320},
        LineTailCase{"Rgb8bit720p", ST20_FMT_RGB_8BIT, 1280, 720, 720},
        LineTailCase{"Rgb8bit1080p", ST20_FMT_RGB_8BIT, 1920, 1080, 0},
        LineTailCase{"Rgb8bit2160p", ST20_FMT_RGB_8BIT, 3840, 2160, 2160},
        LineTailCase{"Rgb8bit4320p", ST20_FMT_RGB_8BIT, 7680, 4320, 4320},
        LineTailCase{"Yuv420_8bit720p", ST20_FMT_YUV_420_8BIT, 1280, 720, 0},
        LineTailCase{"Yuv420_8bit1080p", ST20_FMT_YUV_420_8BIT, 1920, 1080, 0},
        LineTailCase{"Yuv420_8bit2160p", ST20_FMT_YUV_420_8BIT, 3840, 2160, 0},
        LineTailCase{"Yuv420_8bit4320p", ST20_FMT_YUV_420_8BIT, 7680, 4320, 4320}),
    [](const ::testing::TestParamInfo<LineTailCase>& info) { return info.param.name; });
}  // namespace

/* tv_pacing_train() sends a frame of pads, one for each pkt: a pad of another size than
 * its pkt moves the trained pad_interval off the frame's active time */
namespace {

struct Raster {
  uint32_t width;
  uint32_t height;
  bool interlaced = false;
};

using PadCase = std::tuple<enum st20_packing, enum st20_fmt, Raster>;

class St20TxRlTrainPadTest : public ::testing::TestWithParam<PadCase> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_P(St20TxRlTrainPadTest, EveryPadIsTheSizeOfItsPkt) {
  const Raster r = std::get<2>(GetParam());
  ASSERT_EQ(0, ut_txv_init_frame(ctx_, std::get<0>(GetParam()), std::get<1>(GetParam()),
                                 r.width, r.height, r.interlaced));
  EXPECT_EQ(ut_txv_mis_sized_pads(ctx_), 0)
      << "of " << ut_txv_pipe_total_pkts(ctx_) << " pkts";
}

std::string PadCaseName(const ::testing::TestParamInfo<PadCase>& info) {
  const enum st20_packing packing = std::get<0>(info.param);
  const Raster r = std::get<2>(info.param);
  return std::string(packing == ST20_PACKING_BPM   ? "Bpm"
                     : packing == ST20_PACKING_GPM ? "Gpm"
                                                   : "GpmSl") +
         "_" + st20_fmt_name(std::get<1>(info.param)) + "_" + std::to_string(r.width) +
         "x" + std::to_string(r.height) + (r.interlaced ? "i" : "");
}

/* BPM and GPM pack a frame as one run of bytes: a pkt crossing a line end carries a
 * second row header, and the last pkt holds the rest of the frame */
INSTANTIATE_TEST_SUITE_P(
    Formats, St20TxRlTrainPadTest,
    ::testing::Combine(
        ::testing::Values(ST20_PACKING_BPM, ST20_PACKING_GPM, ST20_PACKING_GPM_SL),
        ::testing::Values(ST20_FMT_YUV_422_8BIT, ST20_FMT_YUV_422_10BIT,
                          ST20_FMT_YUV_422_12BIT, ST20_FMT_YUV_444_10BIT,
                          ST20_FMT_YUV_444_12BIT, ST20_FMT_RGB_8BIT, ST20_FMT_RGB_10BIT,
                          ST20_FMT_RGB_12BIT, ST20_FMT_YUV_420_8BIT),
        ::testing::Values(Raster{1280, 720}, Raster{1920, 1080}, Raster{3840, 2160})),
    PadCaseName);

/* lines of whole pkts, 2520 bytes of 1260-byte BPM ones, 2640 of 1320-byte GPM ones:
 * no pkt crosses a line end and the frame ends in a full pkt */
INSTANTIATE_TEST_SUITE_P(
    WholePkts, St20TxRlTrainPadTest,
    ::testing::Values(
        PadCase{ST20_PACKING_BPM, ST20_FMT_YUV_422_10BIT, Raster{1008, 720}},
        PadCase{ST20_PACKING_GPM, ST20_FMT_YUV_422_10BIT, Raster{1056, 720}}),
    PadCaseName);

/* an interlaced session packs a field, and YUV 4:2:2 16-bit has an 8-byte pgroup, which
 * BPM's 1260-byte pkt does not take */
INSTANTIATE_TEST_SUITE_P(
    FieldsAnd16Bit, St20TxRlTrainPadTest,
    ::testing::Values(
        PadCase{ST20_PACKING_BPM, ST20_FMT_YUV_422_10BIT, Raster{1920, 1080, true}},
        PadCase{ST20_PACKING_GPM, ST20_FMT_YUV_422_10BIT, Raster{1920, 1080, true}},
        PadCase{ST20_PACKING_GPM_SL, ST20_FMT_YUV_422_10BIT, Raster{1920, 1080, true}},
        PadCase{ST20_PACKING_GPM, ST20_FMT_YUV_422_16BIT, Raster{1920, 1080}},
        PadCase{ST20_PACKING_GPM_SL, ST20_FMT_YUV_422_16BIT, Raster{1920, 1080}}),
    PadCaseName);
}  // namespace
