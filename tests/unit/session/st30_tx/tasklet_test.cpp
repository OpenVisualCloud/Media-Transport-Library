/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The ST30 TX session around its packet builders: its ports, its counters and the names
 * it logs.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St30TxTaskletTest.*'
 */

#include <gtest/gtest.h>

#include <string>

#include "common/ut_tx_ring.h"
#include "session/st30_tx_harness.h"
#include "session/stderr_capture.h"

namespace {

class St30TxTaskletTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
    ctx_ = ut_txa30_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txa30_destroy(ctx_);
  }
  /* 10 ms of a two-port session of 1 ms pkts over NIC rings that drain at once */
  void RunPipe(ut_txa30_pipe_pacing pacing) {
    ut_txa30_pipe_case c = {};
    c.ptime = ST30_PTIME_1MS;
    c.pacing = pacing;
    c.num_port = 2;
    c.ring_mode = UT_TXR_FREE_ON_CLEANUP;
    c.free_thresh = 32;
    c.nb_tx_desc[0] = c.nb_tx_desc[1] = 512;
    ASSERT_EQ(ut_txa30_pipe_setup(ctx_, &c), 0);
    ut_txa30_pipe_run(ctx_, 10000000, 1000);
    ASSERT_EQ(ut_txa30_pipe_first_burst_fail(ctx_), 0u);
  }
  ut_txa30_ctx* ctx_ = nullptr;
};

/* On one socket a refused destination, as with a firewall rule, stops each session. A
 * queue of a NIC is scarce, so a port of another kind keeps to the manager's. */
TEST_F(St30TxTaskletTest, AKernelSocketPortIsNotShared) {
  const enum mtl_pmd_type kinds[] = {MTL_PMD_DPDK_USER, MTL_PMD_KERNEL_SOCKET,
                                     MTL_PMD_NATIVE_AF_XDP};
  for (enum mtl_pmd_type p : kinds)
    for (enum mtl_pmd_type r : kinds) {
      SCOPED_TRACE(std::to_string(p) + " " + std::to_string(r));
      const enum mtl_pmd_type pmd[2] = {p, r};
      bool shares[2] = {};
      ASSERT_EQ(ut_txa30_attach_shares(ctx_, pmd, shares), 0);
      EXPECT_EQ(shares[0], p != MTL_PMD_KERNEL_SOCKET);
      EXPECT_EQ(shares[1], r != MTL_PMD_KERNEL_SOCKET);
    }
}

TEST_F(St30TxTaskletTest, ADestinationWithoutAPortKeepsTheDefaultOfTheCreate) {
  ASSERT_EQ(ut_txa30_attach_ports(ctx_, false), 0);
  uint16_t created = ut_txa30_dst_port(ctx_);

  ASSERT_EQ(ut_txa30_update_dst_no_port(ctx_), 0);
  EXPECT_EQ(ut_txa30_dst_port(ctx_), created);
  EXPECT_EQ(ut_txa30_src_port(ctx_), created);
}

TEST_F(St30TxTaskletTest, EachPortCountsTheFrameLevelPktsItBuilds) {
  ASSERT_NO_FATAL_FAILURE(RunPipe(UT_TXA30_PIPE_TSC_SHARED));

  for (int leg = 0; leg < 2; leg++) {
    EXPECT_GE(ut_txa30_stat_packets(ctx_, leg), 9u);
    EXPECT_EQ(ut_txa30_stat_build(ctx_, leg), ut_txa30_stat_packets(ctx_, leg));
  }
  EXPECT_EQ(ut_txa30_pipe_teardown(ctx_), 0);
}

TEST_F(St30TxTaskletTest, EachPortCountsTheRtpLevelPktsItBuilds) {
  ASSERT_EQ(ut_txa30_rtp_setup(ctx_, 2), 0);
  ASSERT_EQ(ut_txa30_rtp_put_and_visit(ctx_), 0);

  for (int leg = 0; leg < 2; leg++) {
    EXPECT_EQ(ut_txa30_stat_packets(ctx_, leg), 1u);
    EXPECT_EQ(ut_txa30_stat_build(ctx_, leg), 1u);
  }
  ut_txa30_rtp_teardown(ctx_);
}

/* the pads of the harness have no bytes */
TEST_F(St30TxTaskletTest, AnRlPktCountsOnce) {
  constexpr uint64_t kPktBytes = 54 + 48 * 2 * 3;
  ASSERT_NO_FATAL_FAILURE(RunPipe(UT_TXA30_PIPE_RL));

  for (int leg = 0; leg < 2; leg++) {
    ASSERT_GT(ut_txa30_rl_pads(ctx_, leg), 0u);
    EXPECT_EQ(ut_txa30_stat_packets(ctx_, leg),
              ut_txa30_stat_build(ctx_, leg) + ut_txa30_rl_pads(ctx_, leg));
    EXPECT_EQ(ut_txa30_stat_bytes(ctx_, leg), ut_txa30_stat_build(ctx_, leg) * kPktBytes);
  }
  EXPECT_EQ(ut_txa30_pipe_teardown(ctx_), 0);
}

TEST_F(St30TxTaskletTest, AFullRtpLevelRingShowsTheRtpCode) {
  ASSERT_EQ(ut_txa30_rtp_setup(ctx_, 1), 0);
  ut_txa30_set_trans_ring_thresh(ctx_, 1);
  ASSERT_EQ(ut_txa30_rtp_put_and_visit(ctx_), 0);
  ASSERT_EQ(ut_txa30_rtp_put_and_visit(ctx_), 0);

  EXPECT_EQ(ut_txa30_stat_build_ret_code(ctx_), ut_txa30_err_rtp_ring_full());
  ut_txa30_rtp_teardown(ctx_);
}

TEST_F(St30TxTaskletTest, ASessionWithoutANameIsATxOne) {
  ASSERT_EQ(ut_txa30_attach_ports(ctx_, false), 0);

  EXPECT_STREQ(ut_txa30_ops_name(ctx_), "TX_AUDIO_M0S0");
}

TEST_F(St30TxTaskletTest, ABadFrameSizeIsLoggedAsTheFrameSize) {
  std::string log = ut_session::capture_stderr(
      [this] { EXPECT_EQ(ut_txa30_attach_frame_size(ctx_, 300), -EIO); });

  EXPECT_NE(log.find("framebuff_size 300 not multiple pkt_len 288"), std::string::npos);
}

/* the R pool holds one mbuf, so the second pkt goes out on no port */
TEST_F(St30TxTaskletTest, AnRtpPktDroppedForNoRedundantMbufCountsNowhere) {
  ASSERT_EQ(ut_txa30_rtp_setup(ctx_, 2), 0);
  ASSERT_EQ(ut_txa30_rtp_put_and_visit(ctx_), 0);
  uint64_t bytes = ut_txa30_stat_bytes(ctx_, 0);
  ASSERT_EQ(ut_txa30_rtp_put_and_visit(ctx_), 0);

  for (int leg = 0; leg < 2; leg++) {
    EXPECT_EQ(ut_txa30_stat_build(ctx_, leg), 1u);
    EXPECT_EQ(ut_txa30_stat_packets(ctx_, leg), 1u);
    EXPECT_EQ(ut_txa30_stat_bytes(ctx_, leg), bytes);
  }
  ut_txa30_rtp_teardown(ctx_);
}

}  // namespace
