/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Edge cases of the ST 2110-20 RX session levels the oracle does not reach: the end of
 * format detection and what the rest of its burst does, the session visit with packets
 * on its queues, a header split packet with a second sample row, a burst on a session
 * that is not attached, and the pkt lcore that owns the slots of a fast session.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "session/st20_harness.h"

namespace {

constexpr uint16_t kDetectLen = 1260; /* row_length of the detector's packets */

/* four markers on line 1079 at 59.94 fps, which end detection as 1080p, and one packet
 * of the next frame behind them in the same burst */
std::vector<ut20_pkt> DetectThenOnePacket() {
  std::vector<ut20_pkt> pkts;
  uint32_t seq = 0;
  for (int f = 0; f < 4; f++) {
    for (int line : {0, 1079}) {
      ut20_pkt p = {};
      p.seq = seq++;
      p.ts = 1000 + f * 1501;
      p.row_number = line;
      p.row_length = kDetectLen;
      p.marker = line == 1079;
      pkts.push_back(p);
    }
  }
  ut20_pkt p = {};
  p.seq = seq;
  p.ts = 1000 + 4 * 1501;
  p.row_length = kDetectLen;
  pkts.push_back(p);
  return pkts;
}

struct DetectEnd {
  const char* name;
  void (*setup)(ut20_test_ctx* ctx);
  const char* burst; /* the burst variant after the fourth marker */
  int marker_ret;    /* 1: the marker packet counts as received, 0: as an error */
  uint64_t received; /* the packet behind the markers counts as received */
  int uframe_events; /* the packet behind the markers reached the uframe callback */
};

const DetectEnd kDetectEnds[] = {
    {"replied_user_frame",
     [](ut20_test_ctx* c) {
       ut20_ctx_enable_uframe(c, -1);
       ut20_ctx_set_notify_detected(c, 0, 7, 4096);
     },
     "st20", 1, 1, 1},
    {"notify_refuses",
     [](ut20_test_ctx* c) { ut20_ctx_set_notify_detected(c, -1, 0, 0); }, "detect_err", 0,
     0, 0},
    {"linesize_too_small", [](ut20_test_ctx* c) { ut20_ctx_set_ops_linesize(c, 100); },
     "detect", 0, 1, 0},
    {"frames_too_small", [](ut20_test_ctx* c) { ut20_ctx_set_ext_frames(c, 1); },
     "detect_err", 0, 0, 0},
};

class St20RxDetectEndTest : public ::testing::TestWithParam<DetectEnd> {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ut20_ctx_attach_st20(ctx_, true, 1920, 1080, ST_FPS_P59_94), 0);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }
};

/* The fourth marker applies the detected format: the app's reply is taken over, a
 * refusal or a failed frame allocation fails the session, a bad linesize keeps it
 * detecting. Whichever burst variant that leaves handles the rest of the same burst. */
TEST_P(St20RxDetectEndTest, RestOfTheBurstGoesToTheVariantDetectionLeft) {
  const DetectEnd& c = GetParam();
  c.setup(ctx_);
  std::vector<ut20_pkt> pkts = DetectThenOnePacket();
  ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), 128);

  EXPECT_STREQ(ut20_handle_burst(ctx_), c.burst);
  struct st20_rx_user_stats us;
  ut20_user_stats(ctx_, &us);
  const struct st_rx_port_stats& port = us.common.port[MTL_SESSION_PORT_P];
  EXPECT_EQ(us.common.stat_pkts_received, 7u + c.marker_ret + c.received);
  EXPECT_EQ(port.err_packets, 1u - c.marker_ret);
  EXPECT_EQ(port.packets, 8u + c.marker_ret);
  EXPECT_EQ(ut20_uframe_event_count(ctx_), c.uframe_events);
  if (c.uframe_events) {
    EXPECT_EQ(ut20_slice_lines(ctx_), 7u);
    EXPECT_EQ(ut20_uframe_size(ctx_), 4096u);
  }
}

INSTANTIATE_TEST_SUITE_P(Cases, St20RxDetectEndTest, ::testing::ValuesIn(kDetectEnds),
                         [](const ::testing::TestParamInfo<DetectEnd>& info) {
                           return std::string(info.param.name);
                         });

/* create refuses a uframe_size without a uframe_pg_callback, and so does detection: the
 * pkt after it would call through the NULL callback. */
TEST(St20RxDetectReplyTest, AUframeSizeWithoutItsCallbackFailsDetection) {
  ASSERT_EQ(ut20_init(), 0);
  ut20_test_ctx* ctx = ut20_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  ASSERT_EQ(ut20_ctx_attach_st20(ctx, true, 1920, 1080, ST_FPS_P59_94), 0);
  ut20_ctx_set_notify_detected(ctx, 0, 0, 4096);
  std::vector<ut20_pkt> pkts = DetectThenOnePacket();

  ut20_feed_burst(ctx, pkts.data(), (int)pkts.size() - 1, 128);
  EXPECT_STREQ(ut20_handle_burst(ctx), "detect_err");
  EXPECT_EQ(ut20_uframe_size(ctx), 0u);

  if (!HasFailure()) {
    ut20_feed_burst(ctx, &pkts.back(), 1, 1);
    struct st20_rx_user_stats us;
    ut20_user_stats(ctx, &us);
    EXPECT_EQ(us.common.stat_pkts_received, 7u) << "the pkt after detection drops";
  }
  ut20_ctx_destroy(ctx);
}

/* The timing parser needs the number of packets of a frame. Detection must find it, also
 * when packets of the first frames are lost, or the session gets no frame for good. */
class St20RxDetectLossTest : public ::testing::Test {
 protected:
  static constexpr int kPkts = 6; /* of a frame */
  ut20_test_ctx* ctx_ = nullptr;
  uint32_t seq_ = 0;
  int frame_ = 0;

  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ut20_ctx_attach_st20_frame(ctx_, ST20_RX_FLAG_TIMING_PARSER_META, 1920,
                                         1080, ST_FPS_P59_94),
              0);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }

  void Frame(std::vector<int> lost = {}) {
    for (int i = 0; i < kPkts; i++, seq_++) {
      ut20_pkt p = {};
      p.seq = seq_;
      p.ts = 1000 + frame_ * 1501;
      p.row_number = i == kPkts - 1 ? 1079 : i;
      p.row_length = kDetectLen;
      p.marker = i == kPkts - 1;
      if (std::count(lost.begin(), lost.end(), i)) continue;
      ut20_feed_burst(ctx_, &p, 1, 1);
    }
    frame_++;
  }
};

TEST_F(St20RxDetectLossTest, LostPacketsDoNotDelayIt) {
  Frame();
  Frame({2});
  Frame();
  Frame({1, 3});
  EXPECT_STREQ(ut20_handle_burst(ctx_), "st20");
  EXPECT_EQ(ut20_detected_pkts_per_frame(ctx_), kPkts);
}

TEST_F(St20RxDetectLossTest, TheSameLossInEachFrameGivesTheRightNumber) {
  for (int i = 0; i < 4; i++) Frame({2});
  EXPECT_STREQ(ut20_handle_burst(ctx_), "st20");
  EXPECT_EQ(ut20_detected_pkts_per_frame(ctx_), kPkts);
}

TEST_F(St20RxDetectLossTest, ALostMarkerTakesFourMoreFrames) {
  Frame();
  Frame({kPkts - 1});
  for (int i = 0; i < 3; i++) Frame();
  EXPECT_STREQ(ut20_handle_burst(ctx_), "detect");
  for (int i = 0; i < 4; i++) Frame();
  EXPECT_STREQ(ut20_handle_burst(ctx_), "st20");
  EXPECT_EQ(ut20_detected_pkts_per_frame(ctx_), kPkts);
}

/* a sender that starts again in the middle: the numbers do not fit, so count again */
TEST_F(St20RxDetectLossTest, OtherPacketNumbersTakeFourMoreFrames) {
  Frame();
  Frame();
  seq_ += 5000;
  Frame();
  Frame();
  EXPECT_STREQ(ut20_handle_burst(ctx_), "detect");
  for (int i = 0; i < 4; i++) Frame();
  EXPECT_STREQ(ut20_handle_burst(ctx_), "st20");
  EXPECT_EQ(ut20_detected_pkts_per_frame(ctx_), kPkts);
}

constexpr int kH = 4;          /* packets (lines) of a frame */
constexpr int kLine = 40;      /* bytes of one line */
constexpr uint16_t kBurst = 4; /* the visit's rx burst: one frame */

ut20_pkt Pkt(uint32_t frame, int idx) {
  ut20_pkt p = {};
  p.port = MTL_SESSION_PORT_P;
  p.seq = frame * kH + idx;
  p.ts = 1000 + frame * 3003;
  p.row_number = idx;
  p.row_length = kLine;
  return p;
}

std::vector<ut20_pkt> Frames(uint32_t first, int nb) {
  std::vector<ut20_pkt> v;
  for (uint32_t f = first; f < first + nb; f++)
    for (int i = 0; i < kH; i++) v.push_back(Pkt(f, i));
  return v;
}

class St20RxSessionVisitTest : public ::testing::TestWithParam<bool> {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create_geom(1, kH);
    ASSERT_NE(ctx_, nullptr);
    if (GetParam()) ut20_ctx_enable_dma(ctx_);
    ut20_ctx_enable_vsync(ctx_);
    ASSERT_EQ(ut20_ctx_enable_rxq(ctx_, kBurst), 0);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }
};

/* A visit polls dma, then takes one burst a port, frees it, submits the copies the
 * burst queued, and runs the visit features last: a frame its burst completes reaches
 * the app before the vsync. With dma the frame waits for its copies, which the next
 * visit reaps before it takes its own burst. */
TEST_P(St20RxSessionVisitTest, FramesBeforeFeaturesAndDmaAroundTheBursts) {
  const bool dma = GetParam();
  std::vector<ut20_pkt> pkts = Frames(0, 2);
  const unsigned int avail = ut20_pool_avail();
  ASSERT_EQ(ut20_rxq_push(ctx_, pkts.data(), (int)pkts.size()), 0);

  EXPECT_TRUE(ut20_session_visit(ctx_));
  EXPECT_STREQ(ut20_event_order(ctx_), dma ? "V" : "FV");
  EXPECT_EQ(ut20_pool_avail(), avail - kH - (dma ? kH : 0))
      << "the visit frees the burst it took, but for what dma holds";
  EXPECT_EQ(ut20_dma_copies(ctx_), dma ? (uint64_t)kH : 0u);

  EXPECT_TRUE(ut20_session_visit(ctx_));
  EXPECT_STREQ(ut20_event_order(ctx_), dma ? "VF" : "FVF");
  EXPECT_EQ(ut20_pool_avail(), avail - (dma ? kH : 0)) << "dma holds the second frame";

  EXPECT_FALSE(ut20_session_visit(ctx_));
  EXPECT_STREQ(ut20_event_order(ctx_), dma ? "VFF" : "FVF");
  EXPECT_EQ(ut20_pool_avail(), avail);

  struct st20_rx_user_stats us;
  ut20_user_stats(ctx_, &us);
  EXPECT_EQ(us.stat_burst_succ_cnt, 2u);
  EXPECT_EQ(us.stat_burst_pkts_sum, 2u * kH);
  EXPECT_EQ(us.stat_burst_pkts_max, (uint64_t)kH);
  EXPECT_EQ(us.common.stat_pkts_received, 2u * kH);
}

INSTANTIATE_TEST_SUITE_P(Dma, St20RxSessionVisitTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return std::string(info.param ? "dma" : "cpu");
                         });

constexpr uint16_t kBpm = 1260;              /* ST_VIDEO_BPM_SIZE */
constexpr uint16_t kPgPerPkt = kBpm / 5 * 2; /* row_offset step of one packet */

struct SecondRow {
  const char* name;
  uint16_t row2_length;
  bool accepted;
};

const SecondRow kSecondRows[] = {
    {"rows_fill_the_bpm", kBpm - 600, true},
    {"rows_short_of_the_bpm", 600, false},
};

class St20RxHdrSplitSecondRowTest : public ::testing::TestWithParam<SecondRow> {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ut20_ctx_enable_hdr_split(ctx_, 2, true), 0);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }
};

/* A header split packet's second sample row adds its length to the payload, which
 * the nic split off as one piece: the two rows together must be one BPM packet. */
TEST_P(St20RxHdrSplitSecondRowTest, SecondRowCountsTowardTheBpmPayload) {
  const SecondRow& c = GetParam();
  ut20_pkt p = {};
  p.port = MTL_SESSION_PORT_P;
  p.ts = 1000;
  p.row_length = kBpm;
  ASSERT_EQ(ut20_feed_hdr_split_pkt(ctx_, &p, 0), 0);

  p.seq = 1;
  p.row_offset = kPgPerPkt | 0x8000; /* ST20_SRD_OFFSET_CONTINUATION */
  p.row_length = 600;
  p.row2_length = c.row2_length;
  p.data_len = 600 + c.row2_length;
  p.marker = 0;
  int ret = ut20_feed_hdr_split_pkt(ctx_, &p, 1);

  struct st20_rx_user_stats us;
  ut20_user_stats(ctx_, &us);
  EXPECT_EQ(ret, c.accepted ? 0 : -EIO);
  EXPECT_EQ(us.common.stat_pkts_received, c.accepted ? 2u : 1u);
  EXPECT_EQ(us.stat_pkts_not_bpm, c.accepted ? 0u : 1u);
  EXPECT_EQ(ut20_frames_received(ctx_), c.accepted ? 1 : 0);
}

INSTANTIATE_TEST_SUITE_P(Rows, St20RxHdrSplitSecondRowTest,
                         ::testing::ValuesIn(kSecondRows),
                         [](const ::testing::TestParamInfo<SecondRow>& info) {
                           return std::string(info.param.name);
                         });

/* A burst that reaches a session between create and attach, or after detach, is
 * refused whole and leaves every stat as it was. */
TEST(St20RxBurstTest, DetachedSessionRefusesTheBurstAndCountsNothing) {
  ASSERT_EQ(ut20_init(), 0);
  ut20_test_ctx* ctx = ut20_ctx_create_geom(1, kH);
  ASSERT_NE(ctx, nullptr);
  ut20_ctx_set_attached(ctx, false);
  std::vector<ut20_pkt> pkts = Frames(0, 1);

  EXPECT_EQ(ut20_feed_burst(ctx, pkts.data(), (int)pkts.size(), kH), -EIO);
  struct st20_rx_user_stats us, zero;
  ut20_user_stats(ctx, &us);
  memset(&zero, 0, sizeof(zero));
  EXPECT_EQ(memcmp(&us, &zero, sizeof(us)), 0);
  EXPECT_EQ(ut20_frames_received(ctx), 0);
  ut20_ctx_destroy(ctx);
}

/* With a pkt lcore, the lcore owns the slots: it sets the frame's sequence base and adds
 * its bytes to its own frame size. A burst the full ring refused is handled at once by
 * the tasklet, which may only add to a frame whose base the lcore set, and adds to the
 * tasklet's frame size; the frame is full on the sum of both. */
TEST(St20RxPktLcoreTest, LcoreOwnsTheSlotAndTheRingFullFallbackAddsToItsFrame) {
  ASSERT_EQ(ut20_init(), 0);
  ut20_test_ctx* ctx = ut20_ctx_create_geom(1, 8);
  ASSERT_NE(ctx, nullptr);
  ut20_ctx_enable_delivery_log(ctx);
  ASSERT_EQ(ut20_ctx_enable_pkt_ring(ctx, 4), 0); /* holds 3 */
  std::vector<ut20_pkt> pkts;
  for (int i = 0; i < 8; i++) {
    ut20_pkt p = {};
    p.port = MTL_SESSION_PORT_P;
    p.seq = (uint32_t)i;
    p.ts = 1000;
    p.row_number = (uint16_t)i;
    p.row_length = kLine;
    p.fill = (uint8_t)(i * 16);
    pkts.push_back(p);
  }

  ut20_feed_burst(ctx, &pkts[0], 3, 3); /* to the ring */
  ASSERT_EQ(ut20_pkt_lcore_run(ctx), 0);
  EXPECT_EQ(ut20_slot_recv_size(ctx, 0, true), 3u * kLine);
  ut20_feed_burst(ctx, &pkts[3], 3, 3); /* to the ring, now full */
  ut20_feed_burst(ctx, &pkts[6], 2, 2); /* refused: the tasklet handles it */

  struct st20_rx_user_stats us;
  ut20_user_stats(ctx, &us);
  EXPECT_EQ(us.stat_pkts_enqueue_fallback, 2u);
  EXPECT_EQ(us.stat_pkts_idx_dropped, 0u);
  EXPECT_EQ(us.common.stat_pkts_received, 5u);
  EXPECT_EQ(ut20_slot_recv_size(ctx, 0, false), 2u * kLine);
  EXPECT_EQ(ut20_delivery_count(ctx), 0);

  ASSERT_EQ(ut20_pkt_lcore_run(ctx), 0);
  ASSERT_EQ(ut20_delivery_count(ctx), 1);
  const ut20_delivery* d = ut20_delivery_get(ctx, 0);
  EXPECT_EQ(d->status, ST_FRAME_STATUS_COMPLETE);
  EXPECT_EQ(d->frame_recv_size, 8u * kLine);
  for (int i = 0; i < 8; i++)
    EXPECT_EQ(d->bytes[(ptrdiff_t)(i * kLine)], (uint8_t)(i * 16)) << "line " << i;
  ut20_ctx_destroy(ctx);
}

} /* namespace */
