/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Bugs of the ST 2110-20 RX session that main has too, pinned by their fixes, and the
 * main behaviour those fixes keep.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St20RxKnownBug*'
 */

#include <gtest/gtest.h>

#include <tuple>
#include <utility>
#include <vector>

#include "session/st20_harness.h"

namespace {

constexpr int kLine = 40; /* bytes of one line, and of one packet */

class St20RxKnownBugTest : public ::testing::Test {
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
  std::vector<uint32_t> DeliveredTimestamps() {
    std::vector<uint32_t> v;
    for (int i = 0; i < ut20_delivery_count(ctx_); i++)
      v.push_back(ut20_delivery_get(ctx_, i)->rtp_timestamp);
    return v;
  }
};

constexpr uint32_t kPeriod = 3003; /* of the harness's frame_time_sampling */

/* A sender whose RTP clock steps back (restart, PTP grandmaster change) is taken back,
 * not dropped as no_slot until its timestamps pass the old ones, up to 2^31 ticks. */
TEST_F(St20RxKnownBugTest, StreamWhoseTimestampsStepBackIsTakenBack) {
  Create(1, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000000 + f * 3003, seq, 2);
  ASSERT_EQ(ut20_frames_received(ctx_), 3);

  for (uint32_t f = 0; f < 30; f++, seq += 2) FeedFrame(1000 + f * 3003, seq, 2);
  EXPECT_GT(ut20_frames_received(ctx_), 3) << "no_slot=" << ut20_stat_no_slot(ctx_);
}

/* A step back by more than the bound is a restart once its stream went 1.5 frames on
 * with no pkt for the slots: its first two frames are dropped, the third opens a slot. */
TEST_F(St20RxKnownBugTest, StepBackPastTheBoundIsTakenAtItsThirdFrame) {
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

/* One pkt far in the past, amid a frame, is a stray: dropped, the frame is complete. */
TEST_F(St20RxKnownBugTest, StrayOldPktIsNoRestart) {
  Create(1, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000000 + f * kPeriod, seq, 2);
  FeedPkt(MTL_SESSION_PORT_P, 1000000 + 3 * kPeriod, seq, 0);
  FeedPkt(MTL_SESSION_PORT_P, 1000, 0, 0);
  FeedPkt(MTL_SESSION_PORT_P, 1000000 + 3 * kPeriod, seq, 1);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 1u);
  EXPECT_EQ(ut20_frames_received(ctx_), 4);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* A second source on the flow, far behind the first: its frames are dropped. */
TEST_F(St20RxKnownBugTest, SourceFarBehindAnotherIsDropped) {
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
TEST_F(St20RxKnownBugTest, InterleavedSourceFarBehindAnotherIsDropped) {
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
TEST_F(St20RxKnownBugTest, StepBackWithinTheBoundIsDroppedUntilItPassesTheOldFrame) {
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

/* A step back by one frame: that frame is behind the slot and dropped, the next one
 * is the delivered frame again and redundant, the one after is taken. */
TEST_F(St20RxKnownBugTest, StepBackByOneFrameDropsTheFramesItRepeats) {
  Create(1, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000000 + f * kPeriod, seq, 2);
  for (uint32_t f = 1; f < 5; f++, seq += 2) FeedFrame(1000000 + f * kPeriod, seq, 2);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 2u);
  EXPECT_EQ(ut20_stat_redundant(ctx_), 2u);
  EXPECT_EQ(ut20_frames_received(ctx_), 5);
}

/* Late R pkts of a frame past the slots are dropped, near or far, and those of a
 * delivered frame count as redundant; the stream goes on. */
TEST_F(St20RxKnownBugTest, LateRPktsOfOldFramesAreDropped) {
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
TEST_F(St20RxKnownBugTest, StrayOldPktsOnEachPortAreNoRestart) {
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

/* Only R steps back: P is still the stream, R's pkts are dropped and none of its
 * frames comes between P's. */
TEST_F(St20RxKnownBugTest, OnePortStepsBackTheOtherKeepsTheStream) {
  Create(2, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  uint32_t seq = 0;
  std::vector<uint32_t> want;
  for (uint32_t f = 0; f < 8; f++, seq += 2) {
    const uint32_t ts = 1000000 + f * kPeriod;
    FeedPorts(ts, f < 3 ? ts : 1000 + f * kPeriod, seq, 2);
    want.push_back(ts);
  }

  EXPECT_EQ(DeliveredTimestamps(), want);
  EXPECT_EQ(ut20_stat_no_slot(ctx_), 10u);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* The same with R's pkts ahead of P's. */
TEST_F(St20RxKnownBugTest, OnePortStepsBackAheadOfTheOtherKeepsTheStream) {
  Create(2, 2);
  ut20_ctx_enable_delivery_log(ctx_);
  uint32_t seq = 0;
  std::vector<uint32_t> want;
  for (uint32_t f = 0; f < 8; f++, seq += 2) {
    const uint32_t ts = 1000000 + f * kPeriod;
    FeedPorts(ts, f < 3 ? ts : 1000 + f * kPeriod, seq, 2, true);
    want.push_back(ts);
  }

  EXPECT_EQ(DeliveredTimestamps(), want);
  EXPECT_EQ(ut20_stat_no_slot(ctx_), 10u);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* The same with the frame ends of the two sources together, so that the end of a frame
 * of the one behind and the start of its next have no pkt of the other between. */
TEST_F(St20RxKnownBugTest, SourceFarBehindAnotherOnTheSameBlankingIsDropped) {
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
TEST_F(St20RxKnownBugTest, SourceFarBehindAnotherAcrossTwoOfItsFrameStartsIsDropped) {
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
TEST_F(St20RxKnownBugTest, PortFarBehindAcrossTwoFrameStartsOfTheOtherIsDropped) {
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
TEST_F(St20RxKnownBugTest, SourceFarBehindALiveStreamWaitingForDmaIsDropped) {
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
  FeedPkt(MTL_SESSION_PORT_P, f + 3 * kPeriod, 0, 0);
  FeedFrame(g + 2 * kPeriod, 4, 2);
  FeedFrame(g + 3 * kPeriod, 6, 2);

  for (uint32_t ts : DeliveredTimestamps()) EXPECT_GE(ts, g);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* Both ports step back: their first two frames are dropped, the third opens a slot. */
TEST_F(St20RxKnownBugTest, BothPortsStepBackIsTakenAtItsThirdFrame) {
  Create(2, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2)
    FeedPorts(1000000 + f * kPeriod, 1000000 + f * kPeriod, seq, 2);
  for (uint32_t f = 0; f < 5; f++, seq += 2)
    FeedPorts(1000 + f * kPeriod, 1000 + f * kPeriod, seq, 2);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 8u);
  EXPECT_EQ(ut20_frames_received(ctx_), 6);
  EXPECT_EQ(ut20_stat_frames_incomplete(ctx_), 0u);
}

/* A two-port session whose R sends nothing takes a step back of P. */
TEST_F(St20RxKnownBugTest, StepBackWithASilentPortIsTaken) {
  Create(2, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000000 + f * kPeriod, seq, 2);
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000 + f * kPeriod, seq, 2);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 4u);
  EXPECT_EQ(ut20_frames_received(ctx_), 4);
}

/* R fed the last frame and does not come back after the step back: P is taken. */
TEST_F(St20RxKnownBugTest, StepBackOfAPortWhoseTwinIsLostIsTaken) {
  Create(2, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2)
    FeedPorts(1000000 + f * kPeriod, 1000000 + f * kPeriod, seq, 2);
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000 + f * kPeriod, seq, 2);

  EXPECT_EQ(ut20_stat_no_slot(ctx_), 4u);
  EXPECT_EQ(ut20_frames_received(ctx_), 4);
}

/* The bound follows the detected fps, not the one of the create: ten 120 fps frames
 * back is far, a restart, though within three frames of the 23.98 fps of the create. */
TEST_F(St20RxKnownBugTest, DetectedFpsSetsTheStepBackBound) {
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

/* a reused slot starts last_pkt_idx[] afresh: the in-order packets of its new frame
 * are not reordered against the old frame's last index */
TEST_F(St20RxKnownBugTest, InOrderFramesOnAReusedSlotAreNotReordered) {
  Create(1, 4);
  FeedFrame(1000, 0, 4);
  FeedFrame(4003, 4, 4); /* the one slot of a single port session again */
  ASSERT_EQ(ut20_frames_received(ctx_), 2);
  EXPECT_EQ(ut20_stat_port_reordered(ctx_, MTL_SESSION_PORT_P), 0u);
}

/* nor does the old frame's last index hide a gap of an rtp level session */
TEST_F(St20RxKnownBugTest, RtpGapOnAReusedSlotCountsAsLost) {
  Create(1, 4);
  ut20_ctx_enable_rtp(ctx_);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 2; f++) /* two frames fill the two rtp slots */
    for (int i = 0; i < 4; i++)
      ut20_feed_rtp_pkt(ctx_, i, seq++, 1000 + f * 3003, MTL_SESSION_PORT_P);
  for (int i : {0, 1, 3}) /* the third reuses the first slot, packet 2 lost */
    ut20_feed_rtp_pkt(ctx_, i, seq + i, 1000 + 2 * 3003, MTL_SESSION_PORT_P);
  EXPECT_EQ(ut20_stat_port_lost(ctx_, MTL_SESSION_PORT_P), 1u);
}

/* A single port session counts no frame on the R port it does not have. */
TEST_F(St20RxKnownBugTest, SinglePortSessionHasNoPartialFramesOnR) {
  Create(1, 2);
  FeedFrame(1000, 0, 2);
  ASSERT_EQ(ut20_frames_received(ctx_), 1);
  EXPECT_EQ(ut20_stat_frames_partial(ctx_, MTL_SESSION_PORT_R), 0u);
}

/* A header split packet shorter than its header declares would complete the frame with
 * the stale bytes of the frame before it; it drops as wrong_len, as in st20. */
TEST_F(St20RxKnownBugTest, HeaderSplitPayloadShorterThanDeclaredIsDropped) {
  Create(1, 2);
  ASSERT_EQ(ut20_ctx_enable_hdr_split(ctx_, 2, true), 0);
  ut20_pkt p = {};
  p.port = MTL_SESSION_PORT_P;
  p.ts = 1000;
  p.row_length = 1260; /* ST_VIDEO_BPM_SIZE */
  ASSERT_EQ(ut20_feed_hdr_split_pkt(ctx_, &p, 0), 0);
  p.seq = 1;
  p.row_offset = 1260 / 5 * 2;
  p.marker = 1;
  p.data_len = 100; /* the nic split off 100 bytes */
  ut20_feed_hdr_split_pkt(ctx_, &p, 1);

  struct st20_rx_user_stats us;
  ut20_user_stats(ctx_, &us);
  EXPECT_EQ(us.stat_pkts_wrong_len_dropped, 1u);
  EXPECT_EQ(ut20_frames_received(ctx_), 0);
}

/* A detect reply with a uframe_size but no uframe_pg_callback fails detection, as
 * create refuses the same ops, so the packets after it reach no NULL callback. */
TEST_F(St20RxKnownBugTest, DetectReplyUframeSizeNeedsAUframeCallback) {
  Create(1, 2);
  ASSERT_EQ(ut20_ctx_attach_st20(ctx_, true, 1920, 1080, ST_FPS_P59_94), 0);
  ut20_ctx_set_notify_detected(ctx_, 0, 0, 4096);
  std::vector<ut20_pkt> pkts;
  for (int f = 0; f < 4; f++) {
    for (int line : {0, 1079}) {
      ut20_pkt p = {};
      p.seq = (uint32_t)pkts.size();
      p.ts = 1000 + f * 1501;
      p.row_number = (uint16_t)line;
      p.row_length = 1260;
      p.marker = line == 1079;
      pkts.push_back(p);
    }
  }
  ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), 128);
  EXPECT_STREQ(ut20_handle_burst(ctx_), "detect_err");
  EXPECT_EQ(ut20_uframe_size(ctx_), 0u);

  ut20_pkt next = {};
  next.seq = (uint32_t)pkts.size();
  next.ts = 1000 + 4 * 1501;
  next.row_length = 1260;
  ut20_feed_burst(ctx_, &next, 1, 1);
  struct st20_rx_user_stats us;
  ut20_user_stats(ctx_, &us);
  EXPECT_EQ(us.common.stat_pkts_received, 7u)
      << "neither the fourth marker nor the next pkt counts";
}

} /* namespace */
