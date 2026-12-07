/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * RTP offset and RTP timestamp delta of the ST 2110-21 RX timing parser at the 32-bit
 * RTP wrap, which the 90 kHz clock reaches every 13.26 h: the parser truncates the
 * epoch's tick to 32 bits like the RTP timestamp, so a frame whose RTP timestamp and
 * epoch tick sit on opposite sides of a wrap must still read its real offset.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St20RxTpRtpWrapTest.*'
 */

#include <gtest/gtest.h>

#include "session/st20/st20_rx_test_base.h"

namespace {
constexpr uint64_t kFrameNs = 20000000; /* 50 fps */
constexpr uint64_t kTicksPerFrame = 1800;
/* After an RTP time 67 ticks (744.4 us) into the epoch, inside the 746.7 us TROFFSET
 * of the harness's 2-line frame. */
constexpr uint64_t kFirstPktNs = 745000;
constexpr uint64_t kEpochBeforeWrap = 40563580; /* its tick is 32 before 17 * 2^32 */
constexpr uint64_t kEpochOnWrap = 1ull << 29;   /* its tick is 225 * 2^32 */
}  // namespace

class St20RxTpRtpWrapTest : public St20RxBaseTest {
 protected:
  int num_port() const override {
    return 1;
  }

  void SetUp() override {
    St20RxBaseTest::SetUp();
    if (HasFatalFailure()) return;
    ut20_ctx_enable_hw_timestamp(ctx_, MTL_SESSION_PORT_P);
    ASSERT_EQ(ut20_ctx_set_fps(ctx_, ST_FPS_P50), 0);
    ASSERT_EQ(ut20_ctx_enable_timing_parser(ctx_, /*interlaced=*/false), 0);
  }

  void FeedFrame(uint64_t epoch, int64_t rtp_offset) {
    uint32_t rtp = (uint32_t)(epoch * kTicksPerFrame + rtp_offset);
    uint64_t arrival_ns = epoch * kFrameNs + kFirstPktNs;
    for (int i = 0; i < pkts_per_frame(); i++)
      ut20_feed_frame_pkt_hw_ts(ctx_, i, rtp, MTL_SESSION_PORT_P, arrival_ns);
  }
};

TEST_F(St20RxTpRtpWrapTest, EpochBeforeTheWrapWithRtpAfterItStaysNarrow) {
  FeedFrame(kEpochBeforeWrap, 67);
  ASSERT_EQ(frames_received(), 1);

  EXPECT_EQ(ut20_last_tp_compliant(ctx_), ST_RX_TP_COMPLIANT_NARROW)
      << "cause: " << ut20_last_tp_failed_cause(ctx_);
  EXPECT_EQ(ut20_last_tp_rtp_offset(ctx_), 67);
}

/* -1 is the lowest RTP offset the parser passes. */
TEST_F(St20RxTpRtpWrapTest, EpochOnTheWrapWithRtpBeforeItStaysNarrow) {
  FeedFrame(kEpochOnWrap, -1);
  ASSERT_EQ(frames_received(), 1);

  EXPECT_EQ(ut20_last_tp_compliant(ctx_), ST_RX_TP_COMPLIANT_NARROW)
      << "cause: " << ut20_last_tp_failed_cause(ctx_);
  EXPECT_EQ(ut20_last_tp_rtp_offset(ctx_), -1);
}

/* The frame before kEpochBeforeWrap has both its tick and its RTP time before the wrap,
 * so the RTP timestamp delta between the two frames spans it. */
TEST_F(St20RxTpRtpWrapTest, RtpTimestampDeltaAcrossTheWrapIsOneFrame) {
  FeedFrame(kEpochBeforeWrap - 1, 67);
  FeedFrame(kEpochBeforeWrap, 67);
  ASSERT_EQ(frames_received(), 2);

  EXPECT_EQ(ut20_last_tp_compliant(ctx_), ST_RX_TP_COMPLIANT_NARROW)
      << "cause: " << ut20_last_tp_failed_cause(ctx_);
  EXPECT_EQ(ut20_last_tp_rtp_ts_delta(ctx_), (int32_t)kTicksPerFrame);
}
