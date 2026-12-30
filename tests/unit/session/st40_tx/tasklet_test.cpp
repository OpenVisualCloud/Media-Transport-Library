/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The ST40 TX session around its packet builders: the mbufs it takes from the app, the
 * frames it ends early and the counters it reports.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St40TxTaskletTest.*'
 */

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "session/st40_tx_harness.h"
#include "session/stderr_capture.h"

namespace {

constexpr uint64_t kFrameNs = UINT64_C(1000) * 1000; /* the period of ut_txa_create() */
constexpr uint64_t kFirstEpoch = 10;
constexpr uint32_t kTicksPerFrame = ST10_VIDEO_SAMPLING_RATE_90K / 1000;

class St40TxTaskletTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa_init(), 0);
    ctx_ = ut_txa_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txa_destroy(ctx_);
  }
  void SetTime(uint64_t ns) {
    ut_txa_set_mock_ptp_time(ctx_, ns);
    ut_txa_set_mock_tsc_time(ctx_, ns);
  }
  /* a frame level session a quarter frame before kFirstEpoch */
  void StartFrames(int frames) {
    ut_txa_set_cur_epochs(ctx_, kFirstEpoch - 1);
    SetTime(kFirstEpoch * kFrameNs - kFrameNs / 4);
    ASSERT_EQ(ut_txa_prepare_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, 0, 1), 0);
    ut_txa_set_frame_count(ctx_, frames);
  }
  /* an app RTP pkt of one frame, then a visit at its time */
  void SendRtp() {
    uint8_t pkt[20] = {0x80, 113, 0, 0, 0, 0, 0, 1};
    ASSERT_EQ(ut_txa_put_app_rtp(ctx_, pkt, sizeof(pkt)), 0);
    SetTime(ut_txa_tsc_time_cursor(ctx_));
    ut_txa_step_frame_tasklet(ctx_);
  }
  /* the frame dones by status since the last call */
  void ExpectTold(int complete, int dropped) {
    int c, d;
    ut_txa_pipe_get_told(ctx_, &c, &d);
    EXPECT_EQ(c, complete);
    EXPECT_EQ(d, dropped);
  }
  ut_txa_ctx* ctx_ = nullptr;
};

TEST_F(St40TxTaskletTest, PutMbufOnADyingHandleFreesTheMbuf) {
  unsigned int leaked = 0;

  EXPECT_EQ(ut_txa_put_mbuf_dying(&leaked), -EIO);
  EXPECT_EQ(leaked, 0u);
}

TEST_F(St40TxTaskletTest, TheFrameAfterAnAbortedOneIsPaced) {
  ASSERT_NO_FATAL_FAILURE(StartFrames(2));
  ut_txa_set_anc_meta(ctx_, 256, 1); /* over the 255 words of an ANC pkt */
  ut_txa_step_frame_tasklet(ctx_);
  SetTime(kFirstEpoch * kFrameNs);
  ut_txa_step_frame_tasklet(ctx_);
  ExpectTold(0, 1);
  uint32_t aborted_rtp = ut_txa_notify_frame_done_rtp_timestamp(ctx_);

  ut_txa_set_anc_meta(ctx_, 0, 0);
  ut_txa_step_frame_tasklet(ctx_);
  EXPECT_EQ(ut_txa_queued_packets(ctx_), 0u) << "sent before its epoch";
  SetTime((kFirstEpoch + 1) * kFrameNs);
  ut_txa_step_frame_tasklet(ctx_);

  uint64_t tsc = 0;
  ASSERT_EQ(ut_txa_pop_packet_tsc(ctx_, &tsc), 0);
  EXPECT_EQ(tsc, (kFirstEpoch + 1) * kFrameNs);
  ExpectTold(1, 0);
  EXPECT_EQ(ut_txa_notify_frame_done_rtp_timestamp(ctx_), aborted_rtp + kTicksPerFrame);
}

TEST_F(St40TxTaskletTest, AFrameOverOnePktWithoutSplitIsHandedBackUnsent) {
  std::vector<uint8_t> udw(255, 0x5a);
  ASSERT_NO_FATAL_FAILURE(StartFrames(1));
  ut_txa_set_frame_payload(ctx_, udw.data(), static_cast<uint32_t>(udw.size()));
  ut_txa_set_anc_meta(ctx_, 255, 5); /* 1593 bytes of UDW, the pkt takes 1200 */
  ut_txa_step_frame_tasklet(ctx_);

  ExpectTold(0, 1);
  EXPECT_TRUE(ut_txa_session_waiting_frame(ctx_));
  SetTime(kFirstEpoch * kFrameNs);
  ut_txa_step_frame_tasklet(ctx_);
  EXPECT_EQ(ut_txa_queued_packets(ctx_), 0u);
  EXPECT_EQ(ut_txa_stat_port_frames(ctx_), 0u);
}

/* seen at the visit after the frame, as for audio */
TEST_F(St40TxTaskletTest, OnlyAFrameThatEndsAfterItsPeriodExceedsItsTime) {
  ASSERT_NO_FATAL_FAILURE(StartFrames(2));
  ut_txa_step_frame_tasklet(ctx_);
  SetTime(kFirstEpoch * kFrameNs);
  ut_txa_step_frame_tasklet(ctx_);
  ut_txa_step_frame_tasklet(ctx_);
  ASSERT_EQ(ut_txa_get_next_frame_calls(ctx_), 2);
  EXPECT_EQ(ut_txa_stat_exceed_frame_time(ctx_), 0u);

  SetTime((kFirstEpoch + 2) * kFrameNs + 1);
  ut_txa_step_frame_tasklet(ctx_);
  ut_txa_step_frame_tasklet(ctx_);
  EXPECT_EQ(ut_txa_queued_packets(ctx_), 2u);
  EXPECT_EQ(ut_txa_stat_exceed_frame_time(ctx_), 1u);
}

/* On one socket a refused destination, as with a firewall rule, stops each session. A
 * queue of a NIC is scarce, so a port of another kind keeps to the manager's. */
TEST_F(St40TxTaskletTest, AKernelSocketPortIsNotShared) {
  const enum mtl_pmd_type kinds[] = {MTL_PMD_DPDK_USER, MTL_PMD_KERNEL_SOCKET,
                                     MTL_PMD_NATIVE_AF_XDP};
  for (enum mtl_pmd_type p : kinds)
    for (enum mtl_pmd_type r : kinds) {
      SCOPED_TRACE(std::to_string(p) + " " + std::to_string(r));
      const enum mtl_pmd_type pmd[2] = {p, r};
      bool shares[2] = {};
      ASSERT_EQ(ut_txa_attach_shares(ctx_, pmd, shares), 0);
      EXPECT_EQ(shares[0], p != MTL_PMD_KERNEL_SOCKET);
      EXPECT_EQ(shares[1], r != MTL_PMD_KERNEL_SOCKET);
    }
}

TEST_F(St40TxTaskletTest, ADestinationWithoutAPortKeepsTheDefaultOfTheCreate) {
  ASSERT_EQ(ut_txa_attach_ports(ctx_, false), 0);
  uint16_t created = ut_txa_dst_port(ctx_);

  ASSERT_EQ(ut_txa_update_dst_no_port(ctx_), 0);
  EXPECT_EQ(ut_txa_dst_port(ctx_), created);
  EXPECT_EQ(ut_txa_src_port(ctx_), created);
}

TEST_F(St40TxTaskletTest, ANewDestinationKeepsTheRandomSourcePort) {
  ASSERT_EQ(ut_txa_attach_ports(ctx_, true), 0);
  uint16_t created = ut_txa_src_port(ctx_);

  ASSERT_EQ(ut_txa_update_dst_no_port(ctx_), 0);
  EXPECT_EQ(ut_txa_src_port(ctx_), created);
}

TEST_F(St40TxTaskletTest, ARefusedRedundantRtpPktShowsItsOwnCode) {
  ASSERT_EQ(ut_txa_prepare_rtp_tasklet(ctx_), 0);
  ASSERT_EQ(ut_txa_add_rtp_r_leg(ctx_, 4), 0);
  ASSERT_NO_FATAL_FAILURE(SendRtp());
  ASSERT_NO_FATAL_FAILURE(SendRtp()); /* the R ring is full: inflight */
  ut_txa_step_frame_tasklet(ctx_);

  EXPECT_EQ(ut_txa_stat_build_ret_code(ctx_), ut_txa_err_rtp_inflight_r());
  ut_txa_remove_r_leg(ctx_);
}

TEST_F(St40TxTaskletTest, ABuildTimeoutIsLoggedAsAnAncillaryOne) {
  ASSERT_NO_FATAL_FAILURE(StartFrames(1));
  SetTime(kFirstEpoch * kFrameNs);
  ut_txa_step_frame_tasklet(ctx_);
  SetTime((kFirstEpoch + 1) * kFrameNs + 1);
  ut_txa_step_frame_tasklet(ctx_);
  ASSERT_EQ(ut_txa_stat_exceed_frame_time(ctx_), 1u);

  std::string log = ut_session::capture_stderr([this] { ut_txa_log_stat(ctx_); });
  EXPECT_NE(log.find("TX_ANC_SESSION(0): build timeout frames 1"), std::string::npos);
}

/* the R pool holds one mbuf, so the second pkt goes out on no port */
TEST_F(St40TxTaskletTest, AnRtpPktDroppedForNoRedundantMbufCountsNowhere) {
  ASSERT_EQ(ut_txa_prepare_rtp_tasklet(ctx_), 0);
  ASSERT_EQ(ut_txa_add_rtp_r_leg(ctx_, 1), 0);
  ASSERT_NO_FATAL_FAILURE(SendRtp());
  uint64_t bytes = ut_txa_stat_port_bytes(ctx_);
  ASSERT_NO_FATAL_FAILURE(SendRtp());

  EXPECT_EQ(ut_txa_queued_packets(ctx_), 1u);
  EXPECT_EQ(ut_txa_stat_port_build(ctx_), 1u);
  EXPECT_EQ(ut_txa_stat_port_packets(ctx_), 1u);
  EXPECT_EQ(ut_txa_stat_port_bytes(ctx_), bytes);
  ut_txa_remove_r_leg(ctx_);
}

}  // namespace
