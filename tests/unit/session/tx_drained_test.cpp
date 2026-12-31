/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The free of a TX session waits until tv_drained(), tx_audio_session_drained() or
 * tx_ancillary_session_drained() says that no pkt is left. Here the production builder
 * and transmitter run over modeled NIC rings, and the function is asked after each visit
 * of them. When it says yes, each leg must have all pkts of the frames taken. So a pkt
 * that a tasklet keeps in a place that the function does not know fails the test.
 * St20TxTrsFuzz asks the same of the video transmitter for all pacing ways. Audio with
 * RL pacing and RTP level sessions are not covered.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*TxFreeDrained*'
 */

#include <gtest/gtest.h>

#include <string>
#include <tuple>

#include "session/st20_tx_harness.h"
#include "session/st30_tx_harness.h"
#include "session/st40_tx_harness.h"

namespace {

constexpr uint64_t kMs = 1000000;
constexpr uint64_t kStepNs = 10000;
constexpr int kFrames = 4;

/* slow: the leg whose NIC takes pkts slower than they come, and so refuses some, or -1 */
struct Legs {
  const char* name;
  int num_port;
  int slow;
};

const auto kLegs =
    ::testing::Values(Legs{"P", 1, -1}, Legs{"SlowP", 1, 0}, Legs{"PR", 2, -1},
                      Legs{"SlowPR", 2, 0}, Legs{"PSlowR", 2, 1});

void ExpectDrained(const ut_tx_drain_watch& w) {
  EXPECT_GT(w.drained, 0U) << "the free would never end";
  EXPECT_EQ(0U, w.pkts_left) << "of " << w.drained << ", the free would lose pkts";
  EXPECT_EQ(0U, w.before_launch) << "of " << w.drained;
}

class VideoTxFreeDrainedTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    EXPECT_EQ(ut_txv_pipe_teardown(ctx_), 0);
    ut_txv_destroy(ctx_);
  }
  void Start(int num_port, bool tsn, bool ptp = false, int slow = -1) {
    ut_txv_pipe_case c = {};
    c.width = 640;
    c.height = 360;
    c.frames_cnt = 3;
    c.num_port = num_port;
    c.free_thresh = 32;
    c.tsn = tsn;
    c.ptp = ptp;
    for (int i = 0; i < num_port; i++) c.nb_tx_desc[i] = 512;
    ASSERT_EQ(ut_txv_pipe_setup(ctx_, &c), 0);
    if (slow >= 0) ut_txv_pipe_set_wire_ns(ctx_, slow, 40000);
    ut_txv_pipe_watch_drained(ctx_);
  }
  void SendFrames(int frames) {
    uint64_t pkt0 = 0;
    for (int i = 0; i < frames; i++) {
      ut_txv_pipe_set_app_busy(ctx_, false);
      ut_txv_pipe_run_to_next_frame(ctx_, kStepNs, &pkt0);
      ut_txv_pipe_set_app_busy(ctx_, true);
      ut_txv_pipe_run(ctx_, 100 * kMs, kStepNs);
    }
  }
  /* the app gives one frame that starts ahead_ns from now */
  void SendFrameAhead(uint64_t ahead_ns) {
    uint64_t pkt0 = 0;
    ut_txv_set_user_pacing(ctx_, true);
    ut_txv_pipe_set_app_start_ago(ctx_, -ahead_ns);
    ut_txv_pipe_run_to_next_frame(ctx_, kStepNs, &pkt0);
    ut_txv_pipe_set_app_busy(ctx_, true);
  }
  ut_tx_drain_watch Watch() {
    return ut_txv_pipe_drain_watch(ctx_);
  }

  ut_txv_ctx* ctx_ = nullptr;
};

class VideoWaysTxFreeDrainedTest
    : public VideoTxFreeDrainedTest,
      public ::testing::WithParamInterface<std::tuple<Legs, const char*>> {};

TEST_P(VideoWaysTxFreeDrainedTest, EveryLegHasAllPkts) {
  const auto [legs, way] = GetParam();
  Start(legs.num_port, way == std::string("Tsn"), way == std::string("Ptp"), legs.slow);
  SendFrames(kFrames);
  ExpectDrained(Watch());
  EXPECT_EQ(legs.slow >= 0, ut_txv_pipe_first_burst_fail(ctx_) != 0);
}

INSTANTIATE_TEST_SUITE_P(, VideoWaysTxFreeDrainedTest,
                         ::testing::Combine(kLegs,
                                            ::testing::Values("Tsc", "Ptp", "Tsn")),
                         [](const auto& info) {
                           return std::string(std::get<0>(info.param).name) +
                                  std::get<1>(info.param);
                         });

/* the NIC holds the pkts of a TSN port to their launch time */
TEST_F(VideoTxFreeDrainedTest, TsnWaitsForTheLaunchOfAFrame700MsAhead) {
  Start(1, true);
  SendFrameAhead(700 * kMs);
  ut_txv_pipe_run(ctx_, 690 * kMs, kStepNs);
  EXPECT_EQ(0U, Watch().drained);
  ut_txv_pipe_run(ctx_, 60 * kMs, kStepNs);
  ExpectDrained(Watch());
}

TEST_F(VideoTxFreeDrainedTest, TsnWaitsForTheLegWhoseClockIsBehind) {
  Start(2, true);
  ut_txv_set_ptp_offset(ctx_, 1, -static_cast<int64_t>(50 * kMs));
  SendFrameAhead(100 * kMs);
  ut_txv_pipe_run(ctx_, 250 * kMs, kStepNs);
  ExpectDrained(Watch());
}

TEST_F(VideoTxFreeDrainedTest, TsnFollowsAPtpClockThatStepsBack) {
  Start(1, true);
  SendFrameAhead(100 * kMs);
  ut_txv_pipe_run(ctx_, 50 * kMs, kStepNs);
  ut_txv_set_ptp_offset(ctx_, 0, -static_cast<int64_t>(300 * kMs));
  ut_txv_pipe_run(ctx_, 450 * kMs, kStepNs);
  ExpectDrained(Watch());
}

class AudioTxFreeDrainedTest : public ::testing::TestWithParam<std::tuple<Legs, bool>> {};

TEST_P(AudioTxFreeDrainedTest, EveryLegHasAllPkts) {
  const auto [legs, shared] = GetParam();
  ASSERT_EQ(ut_txa30_init(), 0);
  ut_txa30_ctx* ctx = ut_txa30_create();
  ASSERT_NE(ctx, nullptr);
  ut_txa30_pipe_case c = {};
  c.ptime = ST30_PTIME_1MS;
  c.pacing = shared ? UT_TXA30_PIPE_TSC_SHARED : UT_TXA30_PIPE_TSC_DEDICATED;
  c.num_port = legs.num_port;
  c.free_thresh = 32;
  c.nb_tx_desc[0] = c.nb_tx_desc[1] = 64;
  ASSERT_EQ(ut_txa30_pipe_setup(ctx, &c), 0);
  if (legs.slow >= 0) ut_txa30_pipe_set_wire_ns(ctx, legs.slow, 3 * kMs);
  ut_txa30_pipe_watch_drained(ctx, 8);
  ut_txa30_pipe_run(ctx, 700 * kMs, kStepNs);
  ExpectDrained(ut_txa30_pipe_drain_watch(ctx));
  EXPECT_EQ(legs.slow >= 0, ut_txa30_pipe_first_burst_fail(ctx) != 0);
  EXPECT_EQ(ut_txa30_pipe_teardown(ctx), 0);
  ut_txa30_destroy(ctx);
}

const auto kLegName = [](const auto& info) {
  return std::string(std::get<0>(info.param).name) +
         (std::get<1>(info.param) ? "Shared" : "");
};

INSTANTIATE_TEST_SUITE_P(, AudioTxFreeDrainedTest,
                         ::testing::Combine(kLegs, ::testing::Bool()), kLegName);

class AncillaryTxFreeDrainedTest
    : public ::testing::TestWithParam<std::tuple<Legs, bool>> {};

TEST_P(AncillaryTxFreeDrainedTest, EveryLegHasAllPkts) {
  const auto [legs, shared] = GetParam();
  ASSERT_EQ(ut_txa_init(), 0);
  ut_txa_ctx* ctx = ut_txa_create();
  ASSERT_NE(ctx, nullptr);
  ut_txa_pipe_case c = {};
  c.num_port = legs.num_port;
  c.shared = shared;
  c.free_thresh = 32;
  c.nb_tx_desc[0] = c.nb_tx_desc[1] = 64;
  ASSERT_EQ(ut_txa_pipe_setup(ctx, &c), 0);
  if (legs.slow >= 0) ut_txa_pipe_set_wire_ns(ctx, legs.slow, 30 * kMs);
  ut_txa_pipe_watch_drained(ctx, 70);
  ut_txa_pipe_run(ctx, 7000 * kMs, 10 * kStepNs);
  ExpectDrained(ut_txa_pipe_drain_watch(ctx));
  EXPECT_EQ(legs.slow >= 0, ut_txa_pipe_first_burst_fail(ctx) != 0);
  EXPECT_EQ(ut_txa_pipe_teardown(ctx), 0);
  ut_txa_destroy(ctx);
}

INSTANTIATE_TEST_SUITE_P(, AncillaryTxFreeDrainedTest,
                         ::testing::Combine(kLegs, ::testing::Bool()), kLegName);

}  // namespace
