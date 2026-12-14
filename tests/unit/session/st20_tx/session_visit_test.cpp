/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins what attach and a session visit of the TX video builder do around the bursts: the
 * burst variant attach selects for each format and level, the pacing way it takes or
 * refuses, the stamping rule pacing init leaves after an RL training failure, and the
 * RTCP visit step that answers receivers before the burst.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxSessionVisit*'
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <string>
#include <tuple>

#include "session/st20_tx_harness.h"

namespace {

class St20TxSessionVisitTest : public ::testing::Test {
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

struct AttachCase {
  const char* name;
  ut_txv_attach_kind kind;
  ut_txv_burst_kind burst;
};

class St20TxSessionVisitAttachTest : public St20TxSessionVisitTest,
                                     public ::testing::WithParamInterface<AttachCase> {};

/* a session runs the burst of its format from its first visit on: attach selects it
 * before it asks for a TX queue, which the harness refuses */
TEST_P(St20TxSessionVisitAttachTest, AttachSelectsTheBurstOfItsFormat) {
  ut_txv_attach_out out;
  ASSERT_EQ(0, ut_txv_attach_select(ctx_, GetParam().kind, &out));
  EXPECT_LT(out.ret, 0);
  EXPECT_TRUE(out.txq_requested);
  EXPECT_EQ(GetParam().burst, out.burst);
}

INSTANTIATE_TEST_SUITE_P(
    Formats, St20TxSessionVisitAttachTest,
    ::testing::Values(
        AttachCase{"St20Frame", UT_TXV_ATTACH_ST20_FRAME, UT_TXV_BURST_ST20},
        AttachCase{"St20Slice", UT_TXV_ATTACH_ST20_SLICE, UT_TXV_BURST_ST20},
        AttachCase{"St20Rtp", UT_TXV_ATTACH_ST20_RTP, UT_TXV_BURST_RTP},
        AttachCase{"St22Frame", UT_TXV_ATTACH_ST22_FRAME, UT_TXV_BURST_ST22},
        AttachCase{"St22Rtp", UT_TXV_ATTACH_ST22_RTP, UT_TXV_BURST_RTP}),
    [](const ::testing::TestParamInfo<AttachCase>& info) {
      return std::string(info.param.name);
    });

/* with TSN pacing, a port that requested no TX queue paces TSC, so a session there fails
 * attach before it asks for a queue, rather than pace TSC */
TEST_F(St20TxSessionVisitTest, TsnPortWithNoTxQueueRequestedFailsAttach) {
  ut_txv_attach_out out;
  ut_txv_set_attach_pacing(ctx_, UT_TXV_PACING_TSN, 0, 0, UT_TXV_PACING_TSC);
  ASSERT_EQ(0, ut_txv_attach_select(ctx_, UT_TXV_ATTACH_ST20_FRAME, &out));
  EXPECT_EQ(-EINVAL, out.ret);
  EXPECT_FALSE(out.txq_requested);
}

TEST_F(St20TxSessionVisitTest, TsnPortWithTxQueueRequestedAsksForItsQueue) {
  ut_txv_attach_out out;
  ut_txv_set_attach_pacing(ctx_, UT_TXV_PACING_TSN, 1, 0, UT_TXV_PACING_TSN);
  ASSERT_EQ(0, ut_txv_attach_select(ctx_, UT_TXV_ATTACH_ST20_FRAME, &out));
  EXPECT_TRUE(out.txq_requested);
}

TEST_F(St20TxSessionVisitTest, TsnPortWithDeprecatedTxSessionsMaxAsksForItsQueue) {
  ut_txv_attach_out out;
  ut_txv_set_attach_pacing(ctx_, UT_TXV_PACING_TSN, 0, 1, UT_TXV_PACING_TSN);
  ASSERT_EQ(0, ut_txv_attach_select(ctx_, UT_TXV_ATTACH_ST20_FRAME, &out));
  EXPECT_TRUE(out.txq_requested);
}

/* attach widens tx_hang_detect_ms before it scales it to ns: past 4294 ms a 32-bit
 * product wraps, 5000 ms to 0.7 s */
TEST_F(St20TxSessionVisitTest, HangDetectPast4294MsDoesNotWrap) {
  EXPECT_EQ(ut_txv_attach_hang_thresh(ctx_, 5000), 5000000000ULL);
}

/* Explicit RL cannot pace variable-size ST22 frames: attach must fail with -EINVAL
 * before taking a queue instead of silently switching the session to TSC. */
TEST_F(St20TxSessionVisitTest, ExplicitRlSt22FrameFailsAttachInsteadOfSilentTsc) {
  ut_txv_attach_out out;
  ut_txv_set_attach_pacing(ctx_, UT_TXV_PACING_RL, 1, 0, UT_TXV_PACING_RL);
  ASSERT_EQ(0, ut_txv_attach_select(ctx_, UT_TXV_ATTACH_ST22_FRAME, &out));
  EXPECT_EQ(-EINVAL, out.ret);
  EXPECT_FALSE(out.txq_requested);
}

/* rl the port chose for auto paces st22 frames with tsc */
TEST_F(St20TxSessionVisitTest, AutoRlSt22FramePacesTscAndAsksForItsQueue) {
  ut_txv_attach_out out;
  ut_txv_set_attach_pacing(ctx_, UT_TXV_PACING_AUTO, 1, 0, UT_TXV_PACING_RL);
  ASSERT_EQ(0, ut_txv_attach_select(ctx_, UT_TXV_ATTACH_ST22_FRAME, &out));
  EXPECT_TRUE(out.txq_requested);
  EXPECT_EQ(UT_TXV_PACING_TSC, ut_txv_session_pacing_way(ctx_, 0));
}

/* A 2022-7 session whose P and R ports have mismatched pacing ways must fail attach
 * instead of silently dropping both legs to TSC. */
TEST_F(St20TxSessionVisitTest, RedundantMismatchedPacingFailsAttach) {
  ut_txv_attach_out out;
  ut_txv_set_user_pacing_way(ctx_, UT_TXV_PACING_TSN);
  ASSERT_EQ(0, ut_txv_attach_select_redundant(ctx_, UT_TXV_PACING_TSN, UT_TXV_PACING_TSC,
                                              &out));
  EXPECT_EQ(-EINVAL, out.ret);
  EXPECT_FALSE(out.txq_requested);
}

/* with auto, the legs' ways may differ: attach goes on and unifies them later */
TEST_F(St20TxSessionVisitTest, RedundantMismatchedPacingUnderAutoAsksForItsQueues) {
  ut_txv_attach_out out;
  ut_txv_set_user_pacing_way(ctx_, UT_TXV_PACING_AUTO);
  ASSERT_EQ(
      0, ut_txv_attach_select_redundant(ctx_, UT_TXV_PACING_RL, UT_TXV_PACING_TSC, &out));
  EXPECT_TRUE(out.txq_requested);
}

/* explicit rl with both legs on rl ports: attach goes on */
TEST_F(St20TxSessionVisitTest, RedundantExplicitRlOnRlLegsAsksForItsQueues) {
  ut_txv_attach_out out;
  ut_txv_set_user_pacing_way(ctx_, UT_TXV_PACING_RL);
  ASSERT_EQ(
      0, ut_txv_attach_select_redundant(ctx_, UT_TXV_PACING_RL, UT_TXV_PACING_RL, &out));
  EXPECT_TRUE(out.txq_requested);
}

using ExplicitWayCase = std::tuple<ut_txv_pacing_way, ut_txv_attach_kind>;

class St20TxSessionVisitExplicitWayTest
    : public St20TxSessionVisitTest,
      public ::testing::WithParamInterface<ExplicitWayCase> {};

std::string ExplicitWayName(const ::testing::TestParamInfo<ExplicitWayCase>& info) {
  static const char* const ways[] = {"Auto", "Rl", "Tsc",      "Tsn",
                                     "Ptp",  "Be", "TscNarrow"};
  static const char* const kinds[] = {"St20Frame", "St20Slice", "St20Rtp", "St22Frame",
                                      "St22Rtp"};
  return std::string(ways[std::get<0>(info.param)]) + kinds[std::get<1>(info.param)];
}

/* an explicit way on a port that paces it: each session kind takes that way and asks
 * for its queue, but an st22 frame session, whose pkts vary in size, refuses rl */
TEST_P(St20TxSessionVisitExplicitWayTest, SessionTakesTheWayItsPortPaces) {
  const ut_txv_pacing_way way = std::get<0>(GetParam());
  const ut_txv_attach_kind kind = std::get<1>(GetParam());
  ut_txv_attach_out out;

  ut_txv_set_attach_pacing(ctx_, way, 1, 0, way);
  ASSERT_EQ(0, ut_txv_attach_select(ctx_, kind, &out));
  if (kind == UT_TXV_ATTACH_ST22_FRAME && way == UT_TXV_PACING_RL) {
    EXPECT_EQ(-EINVAL, out.ret);
    EXPECT_FALSE(out.txq_requested);
  } else {
    EXPECT_TRUE(out.txq_requested);
    EXPECT_EQ(way, ut_txv_session_pacing_way(ctx_, 0));
  }
}

INSTANTIATE_TEST_SUITE_P(
    Ways, St20TxSessionVisitExplicitWayTest,
    ::testing::Combine(::testing::Values(UT_TXV_PACING_RL, UT_TXV_PACING_TSC,
                                         UT_TXV_PACING_TSN, UT_TXV_PACING_PTP,
                                         UT_TXV_PACING_BE, UT_TXV_PACING_TSC_NARROW),
                       ::testing::Values(UT_TXV_ATTACH_ST20_FRAME,
                                         UT_TXV_ATTACH_ST20_SLICE, UT_TXV_ATTACH_ST20_RTP,
                                         UT_TXV_ATTACH_ST22_FRAME,
                                         UT_TXV_ATTACH_ST22_RTP)),
    ExplicitWayName);

/* a leg whose RL training fails falls back to TSC, and then both legs do: their
 * transmitters read every pkt's stamps, so the builder must stamp mid-frame pkts too */
TEST_F(St20TxSessionVisitTest, RlTrainingFailureOnOneLegStampsEveryPkt) {
  const float trained[2] = {164, 0}; /* R has no pre-train result, it trains */
  ut_txv_stamps stamps;
  ut_txv_set_ptp_wait_ret(-ETIMEDOUT);
  ASSERT_EQ(0, ut_txv_init_rl_pacing(ctx_, 2, 0, false, trained, false));
  ut_txv_set_ptp_wait_ret(0);
  EXPECT_TRUE(ut_txv_stamp_all(ctx_));
  ASSERT_EQ(3, ut_txv_run_frame_stamps(ctx_, nullptr, 2, 1, 3, 0, &stamps));
  for (int port = 0; port < 2; port++) {
    EXPECT_NE(UT_TXV_NO_STAMP, stamps.tsc[port][1]) << "port " << port;
    EXPECT_NE(UT_TXV_NO_STAMP, stamps.ptp[port][1]) << "port " << port;
  }
}

struct RtcpCase {
  const char* name;
  ut_txv_rtcp_pkt pkt;
  bool rtcp;
  int polls;
  uint32_t nack_received;
  uint32_t retransmit_fail;
};

class St20TxSessionVisitRtcpTest : public St20TxSessionVisitTest,
                                   public ::testing::WithParamInterface<RtcpCase> {};

/* a receiver's NACK is answered at the visit before the burst builds more pkts; a pkt too
 * short or with ip options carries no NACK the parser could read; a session without RTCP
 * leaves its queue alone. Every pkt read from the queue goes back to its pool. */
TEST_P(St20TxSessionVisitRtcpTest, VisitAnswersRtcpBeforeTheBurst) {
  ut_txv_rtcp_visit_out out;
  ASSERT_EQ(0, ut_txv_run_rtcp_visit(ctx_, GetParam().pkt, GetParam().rtcp, &out));
  EXPECT_EQ(GetParam().polls, out.polls);
  if (out.polls) {
    EXPECT_EQ(0, out.next_calls_at_poll) << "rtcp runs before the burst";
  }
  EXPECT_EQ(1, out.next_calls);
  EXPECT_EQ(GetParam().nack_received, out.nack_received);
  /* the rtcp tx has sent nothing, so the NACK finds nothing to resend */
  EXPECT_EQ(GetParam().retransmit_fail, out.retransmit_fail);
  EXPECT_EQ(0u, out.drop_invalid);
  EXPECT_TRUE(out.rx_pkts_freed);
}

INSTANTIATE_TEST_SUITE_P(
    Pkts, St20TxSessionVisitRtcpTest,
    ::testing::Values(RtcpCase{"Nack", UT_TXV_RTCP_NACK, true, 1, 1, 1},
                      RtcpCase{"Runt", UT_TXV_RTCP_RUNT, true, 1, 0, 0},
                      RtcpCase{"IpOptions", UT_TXV_RTCP_IP_OPTIONS, true, 1, 0, 0},
                      RtcpCase{"EmptyQueue", UT_TXV_RTCP_NONE, true, 1, 0, 0},
                      RtcpCase{"RtcpOff", UT_TXV_RTCP_NACK, false, 0, 0, 0}),
    [](const ::testing::TestParamInfo<RtcpCase>& info) {
      return std::string(info.param.name);
    });

}  // namespace
