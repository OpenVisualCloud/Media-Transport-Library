/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * A video stream whose RTP timestamps step back far is taken back, and the streams and
 * stray pkts that only look like one are not.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St20RxStepBackTest.*'
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <tuple>
#include <utility>
#include <vector>

#include "session/st20_harness.h"

namespace {

constexpr int kLine = 40;          /* bytes of one line, and of one packet */
constexpr uint32_t kPeriod = 3003; /* of the harness's frame_time_sampling */

class St20RxStepBackTest : public ::testing::Test {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  void Create(int num_port, int pkts_per_frame) {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create_geom(num_port, pkts_per_frame);
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }

  void FeedFrame(uint32_t ts, uint32_t first_seq, int pkts) {
    std::vector<ut20_pkt> v;
    for (int i = 0; i < pkts; i++) v.push_back(Pkt(MTL_SESSION_PORT_P, ts, first_seq, i));
    ut20_feed_burst(ctx_, v.data(), (int)v.size(), (int)v.size());
  }
  /* a frame on both ports, pkt by pkt: P0 R0 P1 R1 ..., R0 P0 ... if r_first; each
   * port has its own ts */
  void FeedPorts(uint32_t ts_p, uint32_t ts_r, uint32_t first_seq, int pkts,
                 bool r_first = false) {
    std::vector<ut20_pkt> v;
    for (int i = 0; i < pkts; i++) {
      ut20_pkt p = Pkt(MTL_SESSION_PORT_P, ts_p, first_seq, i);
      ut20_pkt r = Pkt(MTL_SESSION_PORT_R, ts_r, first_seq, i);
      v.push_back(r_first ? r : p);
      v.push_back(r_first ? p : r);
    }
    ut20_feed_burst(ctx_, v.data(), (int)v.size(), (int)v.size());
  }
  void FeedPkt(enum mtl_session_port port, uint32_t ts, uint32_t first_seq, int idx) {
    ut20_pkt p = Pkt(port, ts, first_seq, idx);
    ut20_feed_burst(ctx_, &p, 1, 1);
  }
  static ut20_pkt Pkt(enum mtl_session_port port, uint32_t ts, uint32_t first_seq,
                      int idx) {
    ut20_pkt p = {};
    p.port = port;
    p.seq = first_seq + idx;
    p.ts = ts;
    p.row_number = (uint16_t)idx;
    p.row_length = kLine;
    return p;
  }
  /* Frames of both ports, R's lag frames later, whose timestamps step back at frame step;
   * out(port, f) loses what arrives at frame time f. Returns the delivered frames. */
  std::vector<uint32_t> FeedPaths(
      uint32_t frames, uint32_t lag, uint32_t step,
      const std::function<bool(int, uint32_t)>& out = [](int, uint32_t) {
        return false;
      }) {
    auto ts = [step](uint32_t f) { return (f < step ? 100000000 : 1000) + f * kPeriod; };
    ut20_ctx_enable_delivery_log(ctx_);
    for (uint32_t f = 0; f < frames; f++) {
      if (!out(0, f)) FeedFrame(ts(f), f * 2, 2);
      if (f < lag || out(1, f)) continue;
      for (int i = 0; i < 2; i++)
        FeedPkt(MTL_SESSION_PORT_R, ts(f - lag), (f - lag) * 2, i);
    }
    std::vector<uint32_t> got = DeliveredTimestamps();
    for (uint32_t& t : got) t = (t - (t < 100000000 ? 1000 : 100000000)) / kPeriod;
    return got;
  }
  static std::vector<uint32_t> Frames(
      const std::vector<std::pair<uint32_t, uint32_t>>& ranges) {
    std::vector<uint32_t> v;
    for (const auto& [from, to] : ranges)
      for (uint32_t f = from; f < to; f++) v.push_back(f);
    return v;
  }
  std::vector<uint32_t> DeliveredTimestamps() {
    std::vector<uint32_t> v;
    for (int i = 0; i < ut20_delivery_count(ctx_); i++)
      v.push_back(ut20_delivery_get(ctx_, i)->rtp_timestamp);
    return v;
  }
};

/* A sender whose RTP clock steps back (restart, PTP grandmaster change) is taken back
 * once its stream went 1.5 frames on with no pkt for the slots: its first two frames are
 * dropped, the third opens a slot. */
TEST_F(St20RxStepBackTest, StepBackPastTheBoundIsTakenAtItsThirdFrame) {
  Create(1, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000000 + f * kPeriod, seq, 2);
  for (uint32_t f = 0; f < 4; f++, seq += 2) FeedFrame(1000 + f * kPeriod, seq, 2);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 4u);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
  const std::vector<uint32_t> want = {1000000, 1000000 + kPeriod, 1000000 + 2 * kPeriod,
                                      1000 + 2 * kPeriod, 1000 + 3 * kPeriod};
  EXPECT_EQ(DeliveredTimestamps(), want);
}

/* Far old pkts amid a frame that are no stream are strays: dropped, the frame is
 * complete. */
TEST_F(St20RxStepBackTest, StrayOldPktsAreNoRestart) {
  Create(1, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000000 + f * kPeriod, seq, 2);
  FeedPkt(MTL_SESSION_PORT_P, 1000000 + 3 * kPeriod, seq, 0);
  for (uint32_t ts : {1000u, 1000 + 5 * kPeriod, 500u})
    FeedPkt(MTL_SESSION_PORT_P, ts, 0, 0);
  FeedPkt(MTL_SESSION_PORT_P, 1000000 + 3 * kPeriod, seq, 1);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 3u);
  EXPECT_EQ(ut20_frames_received(ctx_), 4);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* A second source on the flow, far behind the first: its frames are dropped. */
TEST_F(St20RxStepBackTest, SourceFarBehindAnotherIsDropped) {
  Create(1, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  uint32_t seq = 0;
  std::vector<uint32_t> want;
  for (uint32_t f = 0; f < 6; f++, seq += 2) {
    FeedFrame(1000000 + f * kPeriod, seq, 2);
    FeedFrame(1000 + f * kPeriod, seq, 2);
    want.push_back(1000000 + f * kPeriod);
  }

  EXPECT_EQ(DeliveredTimestamps(), want);
  EXPECT_EQ(ut20_stat_no_slot(ctx_), 12u);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* The same with the pkts of the two sources interleaved, as they come. */
TEST_F(St20RxStepBackTest, InterleavedSourceFarBehindAnotherIsDropped) {
  Create(1, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  uint32_t seq = 0;
  std::vector<uint32_t> want;
  for (uint32_t f = 1; f < 8; f++, seq += 2) {
    const uint32_t good = 1000000 + f * kPeriod, far = 1000 + f * kPeriod;
    FeedPkt(MTL_SESSION_PORT_P, good, seq, 0);
    FeedPkt(MTL_SESSION_PORT_P, far - kPeriod, seq - 2, 1);
    FeedPkt(MTL_SESSION_PORT_P, good, seq, 1);
    FeedPkt(MTL_SESSION_PORT_P, far, seq, 0);
    want.push_back(good);
  }

  EXPECT_EQ(DeliveredTimestamps(), want);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* A step back within the bound may be late pkts: dropped until the stream passes the
 * frame it stepped back from, then taken. */
TEST_F(St20RxStepBackTest, StepBackWithinTheBoundIsDroppedUntilItPassesTheOldFrame) {
  Create(1, 2);
  const uint32_t last = 1000000 + 2 * kPeriod;
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000000 + f * kPeriod, seq, 2);
  /* 2.5 frames back: the first three frames are behind the last one */
  for (uint32_t f = 0; f < 5; f++, seq += 2)
    FeedFrame(last - 5 * kPeriod / 2 + f * kPeriod, seq, 2);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 6u);
  EXPECT_EQ(ut20_stat_redundant(ctx_), 0u);
  EXPECT_EQ(ut20_frames_received(ctx_), 5);
}

/* Late R pkts of a frame past the slots are dropped, near or far, and those of a
 * delivered frame count as redundant; the stream goes on. */
TEST_F(St20RxStepBackTest, LateRPktsOfOldFramesAreDropped) {
  Create(2, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 4; f++, seq += 2)
    FeedPorts(1000000 + f * kPeriod, 1000000 + f * kPeriod, seq, 2);
  const uint64_t redundant = ut20_stat_redundant(ctx_);

  for (int i = 0; i < 2; i++) FeedPkt(MTL_SESSION_PORT_R, 1000000 + kPeriod, 2, i);
  for (int i = 0; i < 2; i++) FeedPkt(MTL_SESSION_PORT_R, 1000000 - 30 * kPeriod, 0, i);
  EXPECT_EQ(ut20_stat_no_slot(ctx_), 4u);
  for (int i = 0; i < 2; i++) FeedPkt(MTL_SESSION_PORT_R, 1000000 + 3 * kPeriod, 6, i);
  EXPECT_EQ(ut20_stat_redundant(ctx_), redundant + 2);

  FeedPorts(1000000 + 4 * kPeriod, 1000000 + 4 * kPeriod, seq, 2);
  EXPECT_EQ(ut20_frames_received(ctx_), 5);
  EXPECT_EQ(ut20_stat_no_slot(ctx_), 4u);
}

/* A far old pkt on R and, frames later, one on P are strays, not a step back of both. */
TEST_F(St20RxStepBackTest, StrayOldPktsOnEachPortAreNoRestart) {
  Create(2, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2)
    FeedPorts(1000000 + f * kPeriod, 1000000 + f * kPeriod, seq, 2);
  FeedPkt(MTL_SESSION_PORT_R, 1000, 0, 0);
  FeedPorts(1000000 + 3 * kPeriod, 1000000 + 3 * kPeriod, seq, 2);
  seq += 2;
  FeedPkt(MTL_SESSION_PORT_P, 1000, 0, 0);
  FeedPorts(1000000 + 4 * kPeriod, 1000000 + 4 * kPeriod, seq, 2);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 2u);
  EXPECT_EQ(ut20_frames_received(ctx_), 5);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* Only R steps back, its pkts behind or ahead of P's: P is still the stream, R's pkts are
 * dropped and none of its frames comes between P's. */
TEST_F(St20RxStepBackTest, OnePortStepsBackTheOtherKeepsTheStream) {
  for (bool r_first : {false, true}) {
    SCOPED_TRACE(r_first);
    Create(2, 2);
    ut20_ctx_enable_delivery_log(ctx_);
    std::vector<uint32_t> want;
    for (uint32_t f = 0; f < 8; f++) {
      const uint32_t ts = 1000000 + f * kPeriod;
      FeedPorts(ts, f < 3 ? ts : 1000 + f * kPeriod, f * 2, 2, r_first);
      want.push_back(ts);
    }

    EXPECT_EQ(DeliveredTimestamps(), want);
    EXPECT_EQ(ut20_stat_no_slot(ctx_), 10u);
    EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
    ut20_ctx_destroy(ctx_);
    ctx_ = nullptr;
  }
}

/* Two sources on one port with their frame ends together, so that the end of a frame
 * of the one behind and the start of its next have no pkt of the other between. */
TEST_F(St20RxStepBackTest, SourceFarBehindAnotherOnTheSameBlankingIsDropped) {
  Create(1, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  uint32_t seq = 0;
  std::vector<uint32_t> want = {1000000};
  FeedFrame(1000000, seq, 2);
  seq += 2;
  for (uint32_t f = 1; f < 8; f++, seq += 2) {
    const uint32_t good = 1000000 + f * kPeriod, far = 1000 + f * kPeriod;
    FeedPkt(MTL_SESSION_PORT_P, far, seq, 0);
    FeedPkt(MTL_SESSION_PORT_P, good, seq, 0);
    FeedPkt(MTL_SESSION_PORT_P, good, seq, 1);
    FeedPkt(MTL_SESSION_PORT_P, far, seq, 1);
    want.push_back(good);
  }

  EXPECT_EQ(DeliveredTimestamps(), want);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* Two far frame starts between two of the live stream's, from jitter: still dropped,
 * as a pkt of the live stream came between. */
TEST_F(St20RxStepBackTest, SourceFarBehindAnotherAcrossTwoOfItsFrameStartsIsDropped) {
  Create(1, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  const uint32_t g = 1000000, f = 1000;
  const std::vector<std::pair<uint32_t, int>> order = {
      {g + kPeriod, 0},     {f, 1},
      {f + kPeriod, 0},     {g + kPeriod, 1},
      {f + kPeriod, 1},     {f + 2 * kPeriod, 0},
      {g + 2 * kPeriod, 0}, {g + 2 * kPeriod, 1}};
  for (const auto& [ts, idx] : order) FeedPkt(MTL_SESSION_PORT_P, ts, 0, idx);

  const std::vector<uint32_t> want = {g + kPeriod, g + 2 * kPeriod};
  EXPECT_EQ(DeliveredTimestamps(), want);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* The same on R of a two-port session, whose P goes on. */
TEST_F(St20RxStepBackTest, PortFarBehindAcrossTwoFrameStartsOfTheOtherIsDropped) {
  Create(2, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  const uint32_t g = 1000000, f = 1000;
  FeedPorts(g - kPeriod, g - kPeriod, 0, 2); /* both slots */
  FeedPorts(g, g, 0, 2);
  const std::vector<std::tuple<enum mtl_session_port, uint32_t, int>> order = {
      {MTL_SESSION_PORT_P, g + kPeriod, 0},     {MTL_SESSION_PORT_R, f, 1},
      {MTL_SESSION_PORT_R, f + kPeriod, 0},     {MTL_SESSION_PORT_P, g + kPeriod, 1},
      {MTL_SESSION_PORT_R, f + kPeriod, 1},     {MTL_SESSION_PORT_R, f + 2 * kPeriod, 0},
      {MTL_SESSION_PORT_P, g + 2 * kPeriod, 0}, {MTL_SESSION_PORT_P, g + 2 * kPeriod, 1}};
  for (const auto& [port, ts, idx] : order) FeedPkt(port, ts, 0, idx);
  std::vector<uint32_t> want = {g - kPeriod, g, g + kPeriod, g + 2 * kPeriod};
  for (uint32_t k = 2; k < 6; k++) {
    FeedPorts(g + (k + 1) * kPeriod, f + (k + 1) * kPeriod, 0, 2, true);
    want.push_back(g + (k + 1) * kPeriod);
  }

  EXPECT_EQ(DeliveredTimestamps(), want);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* A live stream whose new frame waits for the DMA of its last still keeps a far
 * source behind it out. */
TEST_F(St20RxStepBackTest, SourceFarBehindALiveStreamWaitingForDmaIsDropped) {
  Create(1, 2);
  ut20_ctx_enable_dma(ctx_);
  ut20_ctx_enable_delivery_log(ctx_);
  const uint32_t g = 1000000, f = 1000;
  FeedFrame(g, 0, 2);
  ut20_dma_set_stalled(ctx_, true);
  for (uint32_t k = 0; k < 3; k++) {
    FeedPkt(MTL_SESSION_PORT_P, f + k * kPeriod, 0, 0);
    FeedPkt(MTL_SESSION_PORT_P, g + kPeriod, 2, 0);
  }
  ASSERT_GT(ut20_dma_busy_drops(ctx_), 0);
  ut20_dma_set_stalled(ctx_, false);
  ut20_session_visit(ctx_); /* the tasklet reaps the copies */
  FeedPkt(MTL_SESSION_PORT_P, f + 2 * kPeriod, 0, 1);
  FeedFrame(g + 2 * kPeriod, 4, 2);
  FeedFrame(g + 3 * kPeriod, 6, 2);

  for (uint32_t ts : DeliveredTimestamps()) EXPECT_GE(ts, g);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* A step back of both ports, of P with R silent from the start, or lost at the step: the
 * first two frames are dropped, the third opens a slot. */
TEST_F(St20RxStepBackTest, StepBackOfTwoPortsIsTakenAtItsThirdFrame) {
  for (uint32_t r_until : {99, 0, 10}) {
    SCOPED_TRACE(r_until);
    Create(2, 2);
    auto r_out = [=](int port, uint32_t f) { return port && f >= r_until; };
    EXPECT_EQ(FeedPaths(15, 0, 10, r_out), Frames({{0, 10}, {12, 15}}));
    EXPECT_EQ(ut20_stat_no_slot(ctx_), r_until == 99 ? 8u : 4u);
    EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
    ut20_ctx_destroy(ctx_);
    ctx_ = nullptr;
  }
}

/* Only R steps back, then P is out for three frames: R is taken meanwhile, as nothing
 * tells this from a restart, but once P is back its stream is the only one again. */
TEST_F(St20RxStepBackTest, PortThatReturnsAfterTheOtherWasTakenGetsTheStreamBack) {
  constexpr uint32_t kOut = 6, kBack = 9, kFrames = 15;
  Create(2, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  std::vector<uint32_t> live_after;
  for (uint32_t f = 0; f < kFrames; f++) {
    const uint32_t live = 1000000 + f * kPeriod, old = f < 3 ? live : 1000 + f * kPeriod;
    if (f >= kOut && f < kBack) {
      for (int i = 0; i < 2; i++) FeedPkt(MTL_SESSION_PORT_R, old, f * 2, i);
    } else {
      FeedPorts(live, old, f * 2, 2);
    }
    if (f > kBack) live_after.push_back(live);
  }

  std::vector<uint32_t> got = DeliveredTimestamps();
  ASSERT_GE(got.size(), live_after.size());
  EXPECT_EQ(std::vector<uint32_t>(got.end() - live_after.size(), got.end()), live_after);
}

/* R's path is lag frames longer. Each frame is delivered once and in order when P stops,
 * as R's pkts are late ones, not a restarted sender. */
TEST_F(St20RxStepBackTest, LongerPathGivesNoFrameAgainWhenTheOtherStops) {
  Create(2, 2);
  EXPECT_EQ(FeedPaths(24, 8, 24, [](int port, uint32_t f) { return !port && f >= 12; }),
            Frames({{0, 12}, {12, 16}}));
}

/* Both restart: the frames of the old stream still on R's path are not taken for the new
 * one. The new one is taken after the last of them. */
TEST_F(St20RxStepBackTest, RestartWithPathsApartGivesNoFrameAgain) {
  Create(2, 2);
  EXPECT_EQ(FeedPaths(26, 5, 10), Frames({{0, 10}, {17, 26}}));
}

/* R is out at the restart, so that the rest of the old stream comes on it only after the
 * new one was taken. */
TEST_F(St20RxStepBackTest, OldFramesAfterTheRestartWasTakenAreDropped) {
  Create(2, 2);
  auto r_out = [](int port, uint32_t f) { return port && f >= 5 && f < 13; };
  EXPECT_EQ(FeedPaths(26, 8, 10, r_out), Frames({{0, 10}, {12, 26}}));
}

/* A cut of P after the restart: R fills it, and once P is back R's frames are late ones
 * that do not alternate with P's. */
TEST_F(St20RxStepBackTest, CutOfAPortAfterARestartGivesNoFrameAgain) {
  Create(2, 2);
  auto p_out = [](int port, uint32_t f) { return !port && f >= 19 && f < 27; };
  EXPECT_EQ(FeedPaths(32, 5, 10, p_out), Frames({{0, 10}, {17, 22}, {27, 32}}));
}

/* After a restart a frame that P lost still comes on R, a frame late, as before one.
 */
TEST_F(St20RxStepBackTest, LateFrameAfterARestartIsDelivered) {
  Create(2, 2);
  const std::vector<uint32_t> got =
      FeedPaths(24, 1, 10, [](int port, uint32_t f) { return !port && f == 20; });
  EXPECT_EQ(std::count(got.begin(), got.end(), 20u), 1);
}

/* The new stream is not dropped as the rest of the old one when it passes its end. */
TEST_F(St20RxStepBackTest, StreamThatPassesTheFrameItSteppedBackFromIsKept) {
  Create(1, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  std::vector<uint32_t> want;
  for (uint32_t f = 0; f < 20; f++) {
    const uint32_t ts = 1000000 + (f < 10 ? f : f - 7) * kPeriod;
    FeedFrame(ts, f * 2, 2);
    if (f < 10 || f > 11) want.push_back(ts);
  }

  EXPECT_EQ(DeliveredTimestamps(), want);
}

/* With two ports a step back within 500 ms may be the longer path: dropped until the
 * stream passes the old frames. */
TEST_F(St20RxStepBackTest, StepBackWithinThePathDifferenceLastsAsLongAsTheStep) {
  Create(2, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2)
    FeedPorts(1000000 + f * kPeriod, 1000000 + f * kPeriod, seq, 2);
  for (uint32_t f = 0; f < 13; f++, seq += 2) { /* 9.5 frames, 317 ms */
    const uint32_t ts = 1000000 + 2 * kPeriod - 19 * kPeriod / 2 + f * kPeriod;
    FeedPorts(ts, ts, seq, 2);
  }

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 36u);
  EXPECT_EQ(ut20_frames_received(ctx_), 7);
}

/* The bound follows the detected fps, not the one of the create: ten 120 fps frames
 * back is far, a restart, though within three frames of the 23.98 fps of the create. */
TEST_F(St20RxStepBackTest, DetectedFpsSetsTheStepBackBound) {
  Create(1, 2);
  ASSERT_EQ(ut20_ctx_attach_st20(ctx_, true, 1920, 1080, ST_FPS_P23_98), 0);
  constexpr uint32_t kP120 = 750;
  std::vector<ut20_pkt> pkts;
  for (uint32_t f = 0; f < 4; f++) {
    for (int line : {0, 1079}) {
      ut20_pkt p = {};
      p.seq = (uint32_t)pkts.size();
      p.ts = 100000 + f * kP120;
      p.row_number = (uint16_t)line;
      p.row_length = 1260;
      p.marker = line == 1079;
      pkts.push_back(p);
    }
  }
  ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), 128);
  ASSERT_STREQ(ut20_handle_burst(ctx_), "plain_st20");

  ut20_pkt p = {};
  p.seq = 8;
  p.ts = 100000 + 4 * kP120;
  p.row_length = 1260;
  ut20_feed_burst(ctx_, &p, 1, 1);
  for (uint32_t f : {0, 2}) { /* two frames of the step back */
    p.ts = 100000 - 6 * kP120 + f * kP120;
    ut20_feed_burst(ctx_, &p, 1, 1);
  }

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 1u);
}

} /* namespace */
