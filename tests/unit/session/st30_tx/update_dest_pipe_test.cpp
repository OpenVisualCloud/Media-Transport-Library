/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st30_tx_update_destination() on the production audio session and its transmitter,
 * 1 ms pkts in 10-pkt frames on two ports: the destinations of a call change together,
 * each port to the MAC of its own, the ARP lookup runs without the session lock, and the
 * other port keeps its RTP sequence.
 */

#include <gtest/gtest.h>

#include <array>
#include <cstring>

#include "common/ut_tx_ring.h"
#include "session/st30_tx_harness.h"

namespace {

constexpr int kP = 0;
constexpr int kR = 1;
constexpr uint64_t kStepNs = 1000;
constexpr uint64_t kPktNs = 1000000;
constexpr uint64_t kFrameNs = 10 * kPktNs;
constexpr uint64_t kStartNs = 50 * kPktNs;
constexpr uint64_t kRunNs = 100 * kPktNs;
constexpr uint64_t kRunPkts = kRunNs / kPktNs;
constexpr uint8_t kGroup[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{239, 1, 1, 1},
                                                                   {239, 1, 1, 2}};
constexpr uint8_t kNewGroup[MTL_IP_ADDR_LEN] = {239, 9, 9, 9};
constexpr uint32_t kGroupPU32 = 0xEF010101;
using Mac = std::array<uint8_t, 6>;
constexpr Mac kGroupMacP = {0x01, 0x00, 0x5e, 0x01, 0x01, 0x01};
constexpr Mac kNewGroupMac = {0x01, 0x00, 0x5e, 0x09, 0x09, 0x09};
/* not on the /24 of the port, which has no gateway */
constexpr uint8_t kNoRoute[MTL_IP_ADDR_LEN] = {10, 0, 0, 1};
/* on the /24 of the port; its ARP reply takes kArpNs, or never comes */
constexpr uint8_t kUnicast[MTL_IP_ADDR_LEN] = {192, 168, 0, 2};
constexpr uint64_t kArpNs = 3 * kFrameNs;

class St30TxUpdateDestPipeBase : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
    ctx_ = ut_txa30_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void Start(enum ut_txa30_pipe_pacing pacing) {
    ut_txa30_pipe_case c = {};
    c.ptime = ST30_PTIME_1MS;
    c.pacing = pacing;
    c.num_port = 2;
    c.ring_mode = UT_TXR_FREE_ON_CLEANUP;
    c.free_thresh = 32;
    c.nb_tx_desc[kP] = c.nb_tx_desc[kR] = 512;
    ASSERT_EQ(ut_txa30_pipe_setup(ctx_, &c), 0);
    ut_txa30_pipe_run(ctx_, kStartNs, kStepNs);
  }
  void TearDown() override {
    EXPECT_EQ(ut_txa30_pipe_teardown(ctx_), 0);
    ut_txa30_destroy(ctx_);
  }
  /* each port to its group, or to new_r for R */
  int Update(const uint8_t* new_r = nullptr) {
    struct st_tx_dest_info dst = {};
    memcpy(dst.dip_addr[kP], kGroup[kP], MTL_IP_ADDR_LEN);
    memcpy(dst.dip_addr[kR], new_r ? new_r : kGroup[kR], MTL_IP_ADDR_LEN);
    return ut_txa30_pipe_update_dest(ctx_, &dst);
  }
  void Run() {
    ut_txa30_pipe_mark(ctx_);
    ut_txa30_pipe_run(ctx_, kRunNs, kStepNs);
  }
  ut_txa30_ctx* ctx_ = nullptr;
};

class St30TxUpdateDestPipeTest
    : public St30TxUpdateDestPipeBase,
      public ::testing::WithParamInterface<ut_txa30_pipe_pacing> {
 protected:
  void SetUp() override {
    St30TxUpdateDestPipeBase::SetUp();
    Start(GetParam());
  }
};

/* the destinations of a call change together: one that fails at R leaves P as it was */
TEST_P(St30TxUpdateDestPipeTest, UpdateThatFailsAtRLeavesTheDestinationOfP) {
  ASSERT_EQ(Update(), 0);
  Run();
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kNewGroup, MTL_IP_ADDR_LEN);
  memcpy(dst.dip_addr[kR], kNoRoute, MTL_IP_ADDR_LEN);
  ASSERT_LT(ut_txa30_pipe_update_dest(ctx_, &dst), 0);
  ut_txa30_pipe_expect_dip(ctx_, kGroupPU32);

  Run();

  EXPECT_EQ(ut_txa30_pipe_to_other_dip(ctx_, kP), 0u);
  EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kP), kRunPkts - 1);
}

/* each port sends to the MAC of its own destination */
TEST_P(St30TxUpdateDestPipeTest, UpdateSendsEachPortToTheMacOfItsDestination) {
  ASSERT_EQ(Update(), 0);
  Run();
  ASSERT_EQ(Update(kNewGroup), 0);

  Run();

  Mac mac_p, mac_r;
  ut_txa30_pipe_last_dmac(ctx_, kP, mac_p.data());
  ut_txa30_pipe_last_dmac(ctx_, kR, mac_r.data());
  EXPECT_EQ(mac_p, kGroupMacP);
  EXPECT_EQ(mac_r, kNewGroupMac);
}

/* the tasklet skips a session whose lock is held: none while ARP waits */
TEST_P(St30TxUpdateDestPipeTest, ArpWaitForANewDestinationHoldsNoSessionLock) {
  ut_txa30_pipe_arp_wait(ctx_, kUnicast, kArpNs, kStepNs, false);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kUnicast, MTL_IP_ADDR_LEN);
  memcpy(dst.dip_addr[kR], kGroup[kR], MTL_IP_ADDR_LEN);

  ASSERT_LT(ut_txa30_pipe_update_dest(ctx_, &dst), 0);

  ASSERT_EQ(ut_txa30_pipe_arp_waits(ctx_, false), 1);
  EXPECT_EQ(ut_txa30_pipe_arp_waits(ctx_, true), 0);
}

INSTANTIATE_TEST_SUITE_P(Pacing, St30TxUpdateDestPipeTest,
                         ::testing::Values(UT_TXA30_PIPE_TSC_SHARED,
                                           UT_TXA30_PIPE_TSC_DEDICATED, UT_TXA30_PIPE_RL),
                         [](const ::testing::TestParamInfo<ut_txa30_pipe_pacing>& info) {
                           switch (info.param) {
                             case UT_TXA30_PIPE_TSC_SHARED:
                               return "TscShared";
                             case UT_TXA30_PIPE_TSC_DEDICATED:
                               return "TscDedicated";
                             default:
                               return "Rl";
                           }
                         });

/* TSC pacing: each pkt reaches the NIC ring at its time and in sequence */
class St30TxUpdateDestSeqTest : public St30TxUpdateDestPipeBase {
 protected:
  void SetUp() override {
    St30TxUpdateDestPipeBase::SetUp();
    Start(UT_TXA30_PIPE_TSC_SHARED);
  }
};

TEST_F(St30TxUpdateDestSeqTest, SeqIsContinuousWithoutAnUpdate) {
  Run();
  Run();

  EXPECT_EQ(ut_txa30_pipe_seq_breaks(ctx_, kP), 0);
  EXPECT_EQ(ut_txa30_pipe_seq_breaks(ctx_, kR), 0);
}

TEST_F(St30TxUpdateDestSeqTest, NewDestinationOfOnePortKeepsTheRtpSequenceOfTheOther) {
  Run();
  int before = ut_txa30_pipe_seq_breaks(ctx_, kP);
  ASSERT_EQ(Update(kNewGroup), 0);

  Run();

  EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kP), kRunPkts - 1);
  EXPECT_EQ(ut_txa30_pipe_seq_breaks(ctx_, kP) - before, 0);
}

/* RTP level: the app pkts of one timestamp keep the RTP timestamp of the first */
TEST_F(St30TxUpdateDestSeqTest, NewDestinationOfOnePortKeepsTheRtpTimestamp) {
  constexpr uint32_t kAppTimestamp = 0x1234;
  Run();
  uint32_t first = ut_txa30_pipe_rtp_timestamp(ctx_, kAppTimestamp);
  ASSERT_EQ(Update(kNewGroup), 0);

  EXPECT_EQ(ut_txa30_pipe_rtp_timestamp(ctx_, kAppTimestamp), first);
}

}  // namespace
