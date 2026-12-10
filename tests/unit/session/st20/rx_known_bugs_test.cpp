/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Bugs of the ST 2110-20 RX session that main has too. Each test states the right
 * behaviour and is a known bug until it is fixed; run them with
 * UT_RUN_KNOWN_BUGS=1 ./build_unit/tests/unit/UnitTest --gtest_filter='St20RxKnownBug*'
 */

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "common/ut_known_bug.h"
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
    for (int i = 0; i < pkts; i++) {
      ut20_pkt p = {};
      p.port = MTL_SESSION_PORT_P;
      p.seq = first_seq + i;
      p.ts = ts;
      p.row_number = (uint16_t)i;
      p.row_length = kLine;
      v.push_back(p);
    }
    ut20_feed_burst(ctx_, v.data(), (int)v.size(), (int)v.size());
  }
};

/* Bug: rv_slots_in_past() drops a packet whose timestamp is behind every slot unless
 * redundant_error_cnt[] passed ST_SESSION_REDUNDANT_ERROR_THRESHOLD, but that count
 * grows only on packets of a frame already delivered, and rv_pkt_find_slot() clears
 * it on every other packet, these drops included. A sender whose RTP clock steps back
 * (restart, PTP grandmaster change) is then dropped as no_slot until its timestamps
 * pass the old ones again, up to 2^31 ticks (6.6 h at 90 kHz). The audio session counts
 * these drops and takes the stream back after the threshold. */
TEST_F(St20RxKnownBugTest, StreamWhoseTimestampsStepBackIsTakenBack) {
  UT_KNOWN_BUG("a stream whose timestamps step back is dropped as no slot");
  Create(1, 2);
  uint32_t seq = 0;
  for (uint32_t f = 0; f < 3; f++, seq += 2) FeedFrame(1000000 + f * 3003, seq, 2);
  ASSERT_EQ(ut20_frames_received(ctx_), 3);

  for (uint32_t f = 0; f < 30; f++, seq += 2) FeedFrame(1000 + f * 3003, seq, 2);
  EXPECT_GT(ut20_frames_received(ctx_), 3) << "no_slot=" << ut20_stat_no_slot(ctx_);
}

/* Bug: a slot keeps last_pkt_idx[] from the frame it held before (rv_slot_reset()
 * does not clear it), so on a reused slot each packet below the old frame's last index
 * counts as reordered although the stream is in order. */
TEST_F(St20RxKnownBugTest, InOrderFramesOnAReusedSlotAreNotReordered) {
  UT_KNOWN_BUG("a reused slot keeps last_pkt_idx[]: in-order pkts count as reordered");
  Create(1, 4);
  FeedFrame(1000, 0, 4);
  FeedFrame(4003, 4, 4); /* the one slot of a single port session again */
  ASSERT_EQ(ut20_frames_received(ctx_), 2);
  EXPECT_EQ(ut20_stat_port_reordered(ctx_, MTL_SESSION_PORT_P), 0u);
}

/* Bug: the same stale last_pkt_idx[] hides the losses of an rtp level session: a gap
 * counts as lost only above the old frame's last index. */
TEST_F(St20RxKnownBugTest, RtpGapOnAReusedSlotCountsAsLost) {
  UT_KNOWN_BUG("a reused rtp slot keeps last_pkt_idx[]: a gap below it is not lost");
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

/* Bug: rv_st20_frame_deliver() credits port R of every frame whatever num_port is, so a
 * single port session reports each frame as partial on the R port it does not have. */
TEST_F(St20RxKnownBugTest, SinglePortSessionHasNoPartialFramesOnR) {
  UT_KNOWN_BUG("a one-port session counts every frame partial on R");
  Create(1, 2);
  FeedFrame(1000, 0, 2);
  ASSERT_EQ(ut20_frames_received(ctx_), 1);
  EXPECT_EQ(ut20_stat_frames_partial(ctx_, MTL_SESSION_PORT_R), 0u);
}

/* Bug: the header split handler counts the row_length the header declares, not what
 * the nic split off, so a short packet completes the frame with the stale bytes of
 * the frame before it. The st20 handler drops such a packet as wrong_len. */
TEST_F(St20RxKnownBugTest, HeaderSplitPayloadShorterThanDeclaredIsDropped) {
  UT_KNOWN_BUG("header split counts the declared row length, not the split payload");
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

/* Bug: rv_detect_apply() takes the uframe_size of the app's detect reply without
 * the uframe_pg_callback that rv_ops_check() requires with one at create, and every
 * packet after detection then calls through the NULL callback. The test stops at
 * detection, as the next packet would crash. */
TEST_F(St20RxKnownBugTest, DetectReplyUframeSizeNeedsAUframeCallback) {
  UT_KNOWN_BUG("a detect reply's uframe_size is taken without a uframe_pg_callback");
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
  const std::string burst = ut20_handle_burst(ctx_);
  ASSERT_NE(burst, "detect");
  EXPECT_TRUE(ut20_uframe_size(ctx_) == 0 || burst == "detect_err") << burst;
}

} /* namespace */
