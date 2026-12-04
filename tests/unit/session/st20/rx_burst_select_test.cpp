/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Burst function selection of the ST 2110-20 RX path: a frame session with no optional
 * feature takes its bursts on the plain st20 burst, every optional feature keeps the
 * st20 burst, and auto-detect selects again when it hands over to the st20 handler.
 */

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "session/st20_harness.h"

namespace {

constexpr int kLine = 40; /* bytes of one line, and of one packet */
constexpr int kH = 8;     /* packets (lines) of a frame */

ut20_pkt Pkt(uint32_t frame, int idx) {
  ut20_pkt p = {};
  p.port = MTL_SESSION_PORT_P;
  p.seq = frame * kH + idx;
  p.ts = 1000 + frame * 3003;
  p.row_number = idx;
  p.row_length = kLine;
  p.fill = (uint8_t)idx;
  return p;
}

std::vector<ut20_pkt> Frames(int nb_frames) {
  std::vector<ut20_pkt> v;
  for (int f = 0; f < nb_frames; f++)
    for (int i = 0; i < kH; i++) v.push_back(Pkt(f, i));
  return v;
}

class St20RxBurstSelectTest : public ::testing::Test {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create_geom(1, kH);
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }

  void Feed(int nb_frames) {
    std::vector<ut20_pkt> pkts = Frames(nb_frames);
    ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), 32);
  }
};

TEST_F(St20RxBurstSelectTest, PlainFrameSessionTakesThePlainSt20Burst) {
  Feed(2);
  EXPECT_STREQ(ut20_handle_burst(ctx_), "plain_st20");
  EXPECT_EQ(ut20_frames_received(ctx_), 2);
}

struct Feature {
  const char* name;
  void (*enable)(ut20_test_ctx* ctx);
};

/* each optional feature rv_select_handle_burst() tests; a new one adds a row */
const Feature kFeatures[] = {
    {"simulated_loss", [](ut20_test_ctx* c) { ut20_ctx_enable_sim_loss(c, 0.0f, 1, 1); }},
    {"rtcp_rx", [](ut20_test_ctx* c) { ut20_ctx_enable_rtcp_rx(c, MTL_SESSION_PORT_P); }},
    {"timing_parser", [](ut20_test_ctx* c) { ut20_ctx_enable_timing_parser(c, false); }},
    {"slice", [](ut20_test_ctx* c) { ut20_ctx_enable_slice(c, 2); }},
    {"user_frame", [](ut20_test_ctx* c) { ut20_ctx_enable_uframe(c, -1); }},
    {"dma", [](ut20_test_ctx* c) { ut20_ctx_enable_dma(c); }},
    {"pkt_lcore_ring", [](ut20_test_ctx* c) { ut20_ctx_enable_pkt_ring(c, 128); }},
};

class St20RxBurstSelectFeatureTest : public St20RxBurstSelectTest,
                                     public ::testing::WithParamInterface<Feature> {};

TEST_P(St20RxBurstSelectFeatureTest, OptionalFeatureKeepsTheSt20Burst) {
  GetParam().enable(ctx_);
  Feed(1);
  EXPECT_STREQ(ut20_handle_burst(ctx_), "st20") << GetParam().name;
}

INSTANTIATE_TEST_SUITE_P(Features, St20RxBurstSelectFeatureTest,
                         ::testing::ValuesIn(kFeatures),
                         [](const ::testing::TestParamInfo<Feature>& info) {
                           return std::string(info.param.name);
                         });

/* The oracle does not see the timing parser through bursts: every packet of a burst
 * the tasklet has not marked as large must reach it. */
TEST_F(St20RxBurstSelectTest, TimingParserMeasuresEveryPacketOfABurst) {
  ASSERT_EQ(ut20_ctx_enable_timing_parser(ctx_, false), 0);
  Feed(1);
  ASSERT_EQ(ut20_frames_received(ctx_), 1);
  EXPECT_EQ(ut20_last_tp_pkts_cnt(ctx_), (uint32_t)kH);
}

constexpr uint16_t kDetectLen = 1260; /* row_length of the detector's packets */

/* 59.94 fps as the detector sees it: a marker on last_line every 1501 ticks, four
 * times, which ends detection at the fourth marker: 1080p for line 1079, a failure for
 * a last line of no known height. */
std::vector<ut20_pkt> DetectMarkers(int last_line) {
  std::vector<ut20_pkt> pkts;
  uint32_t seq = 0;
  for (int f = 0; f < 4; f++) {
    for (int line : {0, last_line}) {
      ut20_pkt p = {};
      p.seq = seq++;
      p.ts = 1000 + f * 1501;
      p.row_number = line;
      p.row_length = kDetectLen;
      p.marker = line == last_line;
      pkts.push_back(p);
    }
  }
  return pkts;
}

/* 1080p detection, then one packet the st20 handler drops as wrong length and the
 * detector would count. */
std::vector<ut20_pkt> DetectThenWrongLength() {
  std::vector<ut20_pkt> pkts = DetectMarkers(1079);
  ut20_pkt p = {};
  p.seq = (uint32_t)pkts.size();
  p.ts = 1000 + 4 * 1501;
  p.row_length = kDetectLen;
  p.data_len = 100;
  pkts.push_back(p);
  return pkts;
}

/* The packets behind the fourth marker reach the st20 handler, in the same burst or
 * the next one. */
class St20RxBurstSelectDetectTest : public ::testing::TestWithParam<int> {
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

TEST_P(St20RxBurstSelectDetectTest, DetectedSessionTakesThePlainSt20Burst) {
  std::vector<ut20_pkt> pkts = DetectThenWrongLength();

  EXPECT_STREQ(ut20_handle_burst(ctx_), "detect");
  ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), GetParam());
  EXPECT_STREQ(ut20_handle_burst(ctx_), "plain_st20");
  EXPECT_EQ(ut20_stat_wrong_len(ctx_), 1u);
  EXPECT_EQ(ut20_stat_received(ctx_), 8u);

  struct st20_rx_user_stats us;
  ut20_user_stats(ctx_, &us);
  const struct st_rx_port_stats& port = us.common.port[MTL_SESSION_PORT_P];
  EXPECT_EQ(port.packets, 8u);
  EXPECT_EQ(port.err_packets, 1u);
  EXPECT_EQ(port.bytes, 8u * (ut20_video_hdr_len() + kDetectLen));
}

/* A failed detection hands the rest of the burst to the detect error burst, which
 * counts the packets per port but not as received. */
TEST_P(St20RxBurstSelectDetectTest, FailedDetectionTakesTheDetectErrorBurst) {
  std::vector<ut20_pkt> pkts = DetectMarkers(1000);
  for (int i = 0; i < 3; i++) {
    ut20_pkt p = {};
    p.seq = (uint32_t)pkts.size();
    p.ts = 1000 + 4 * 1501;
    p.row_number = (uint16_t)i;
    p.row_length = kDetectLen;
    pkts.push_back(p);
  }

  ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), GetParam());
  EXPECT_STREQ(ut20_handle_burst(ctx_), "detect_err");
  EXPECT_EQ(ut20_stat_received(ctx_), 8u);

  struct st20_rx_user_stats us;
  ut20_user_stats(ctx_, &us);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].packets, 11u);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].err_packets, 0u);
}

INSTANTIATE_TEST_SUITE_P(Burst, St20RxBurstSelectDetectTest, ::testing::Values(1, 128));

/* Through rv_attach(), as st20_rx_create() sets a session up: a plain session selects
 * the plain st20 burst, simulated loss keeps the st20 burst, and so does the timing
 * parser once the detector hands over; rtp and header split take their own. */
class St20RxBurstSelectAttachTest : public ::testing::Test {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  void Attach(uint32_t flags) {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ut20_ctx_attach_st20_frame(ctx_, flags, 1920, 1080, ST_FPS_P59_94), 0);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }
};

TEST_F(St20RxBurstSelectAttachTest, PlainSessionTakesThePlainSt20Burst) {
  ASSERT_NO_FATAL_FAILURE(Attach(0));
  EXPECT_STREQ(ut20_handle_burst(ctx_), "plain_st20");
}

TEST_F(St20RxBurstSelectAttachTest, SimulatedLossKeepsTheSt20Burst) {
  ASSERT_NO_FATAL_FAILURE(Attach(ST20_RX_FLAG_SIMULATE_PKT_LOSS));
  EXPECT_STREQ(ut20_handle_burst(ctx_), "st20");
}

TEST_F(St20RxBurstSelectAttachTest, RtpSessionTakesTheRtpBurst) {
  ASSERT_EQ(ut20_init(), 0);
  ctx_ = ut20_ctx_create(1);
  ASSERT_NE(ctx_, nullptr);
  ASSERT_EQ(ut20_ctx_attach_st20(ctx_, false, 1920, 1080, ST_FPS_P59_94), 0);
  EXPECT_STREQ(ut20_handle_burst(ctx_), "rtp");
}

TEST_F(St20RxBurstSelectAttachTest, HeaderSplitTakesTheHeaderSplitBurst) {
  ASSERT_NO_FATAL_FAILURE(Attach(0));
  EXPECT_STREQ(ut20_reselect_hdr_split(ctx_), "hdr_split");
}

TEST_F(St20RxBurstSelectAttachTest, TimingParserKeepsTheSt20BurstAfterDetect) {
  ASSERT_NO_FATAL_FAILURE(Attach(ST20_RX_FLAG_TIMING_PARSER_META));
  std::vector<ut20_pkt> pkts = DetectThenWrongLength();
  ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), 128);
  ASSERT_EQ(ut20_stat_wrong_len(ctx_), 1u) << "detection did not finish";
  EXPECT_STREQ(ut20_handle_burst(ctx_), "st20");
}

}  // namespace
