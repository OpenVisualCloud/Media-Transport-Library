/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st30_tx_update_destination() with st_tx_dest_info.mute on the production audio session
 * and its transmitter, 1 ms pkts in 10-pkt frames on two ports. No pkt of a muted port
 * reaches its NIC ring, while the frames and the other port keep their time and RTP
 * sequence; a call without it sends again, to the destination of that call only.
 */

#include <gtest/gtest.h>

#include <cstring>

#include "common/ut_tx_ring.h"
#include "pipeline/st30p_tx_harness.h"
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
/* the pkts the builder has ahead, which a port drops when it sends again */
constexpr uint64_t kFifoPkts = (uint64_t)ST30_TX_FIFO_DEFAULT_TIME_MS * 1000000 / kPktNs;
constexpr int kRunFrames = kRunNs / kFrameNs;
constexpr int64_t kOnTimeNs = 2 * kStepNs;
constexpr uint8_t kGroup[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{239, 1, 1, 1},
                                                                   {239, 1, 1, 2}};
constexpr uint8_t kNewGroup[MTL_IP_ADDR_LEN] = {239, 9, 9, 9};
constexpr uint32_t kNewGroupU32 = 0xEF090909;
/* not on the /24 of the port, which has no gateway */
constexpr uint8_t kNoRoute[MTL_IP_ADDR_LEN] = {10, 0, 0, 1};
/* on the /24 of the port; its ARP reply takes kArpNs, or never comes */
constexpr uint8_t kUnicast[MTL_IP_ADDR_LEN] = {192, 168, 0, 2};
constexpr uint64_t kArpNs = 3 * kFrameNs;

class St30TxMutePipeBase : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
    ctx_ = ut_txa30_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    EXPECT_EQ(ut_txa30_pipe_teardown(ctx_), 0);
    ut_txa30_destroy(ctx_);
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
  /* each port to its group, or to new_r for R; a muted port has no address */
  int Update(bool mute_p, bool mute_r, const uint8_t* new_r = nullptr) {
    struct st_tx_dest_info dst = {};
    dst.mute[kP] = mute_p;
    dst.mute[kR] = mute_r;
    memcpy(dst.dip_addr[kP], kGroup[kP], MTL_IP_ADDR_LEN);
    memcpy(dst.dip_addr[kR], new_r ? new_r : kGroup[kR], MTL_IP_ADDR_LEN);
    return ut_txa30_pipe_update_dest(ctx_, &dst);
  }
  /* the frames done over kRunNs from now */
  int Run() {
    int before = ut_txa30_notify_frame_done_calls(ctx_);
    ut_txa30_pipe_mark(ctx_);
    ut_txa30_pipe_run(ctx_, kRunNs, kStepNs);
    return ut_txa30_notify_frame_done_calls(ctx_) - before;
  }
  ut_txa30_ctx* ctx_ = nullptr;
};

class St30TxMutePipeTest : public St30TxMutePipeBase,
                           public ::testing::WithParamInterface<ut_txa30_pipe_pacing> {
 protected:
  void SetUp() override {
    St30TxMutePipeBase::SetUp();
    Start(GetParam());
  }
};

TEST_P(St30TxMutePipeTest, MutedPortSendsNothing) {
  ASSERT_EQ(Update(false, true), 0);

  Run();

  EXPECT_EQ(ut_txa30_pipe_accepted(ctx_, kR), 0u);
}

/* the stats count the pkts a port sends, as on video */
TEST_P(St30TxMutePipeTest, MutedPortCountsNoPkt) {
  ASSERT_EQ(Update(false, true), 0);
  uint64_t before = ut_txa30_port_pkts(ctx_, kR);

  Run();

  EXPECT_EQ(ut_txa30_port_pkts(ctx_, kR) - before, 0u);
}

TEST_P(St30TxMutePipeTest, OtherPortKeepsSendingEachPkt) {
  ASSERT_EQ(Update(true, false), 0);

  Run();

  EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kR), kRunPkts - 1);
}

TEST_P(St30TxMutePipeTest, FramesKeepTheirCadenceWithOnePortMuted) {
  ASSERT_EQ(Update(true, false), 0);

  EXPECT_NEAR(Run(), kRunFrames, 1);
}

TEST_P(St30TxMutePipeTest, FramesKeepTheirCadenceWithEveryPortMuted) {
  ASSERT_EQ(Update(true, true), 0);

  EXPECT_NEAR(Run(), kRunFrames, 1);
}

TEST_P(St30TxMutePipeTest, PortSendsAgainAfterACallWithoutMute) {
  ASSERT_EQ(Update(true, true), 0);
  Run();
  ASSERT_EQ(Update(false, false), 0);

  Run();

  EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kP), kRunPkts - kFifoPkts - 1);
  EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kR), kRunPkts - kFifoPkts - 1);
}

TEST_P(St30TxMutePipeTest, PortWhoseNewDestinationFailsStaysMuted) {
  ASSERT_EQ(Update(false, true), 0);
  ASSERT_LT(Update(false, false, kNoRoute), 0);

  Run();

  EXPECT_EQ(ut_txa30_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St30TxMutePipeTest, MuteOfOnePortHoldsWhenTheNewDestinationOfTheOtherFails) {
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kNoRoute, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;
  ASSERT_LT(ut_txa30_pipe_update_dest(ctx_, &dst), 0);

  Run();

  EXPECT_EQ(ut_txa30_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St30TxMutePipeTest, MuteHoldsWhileArpWaitsForTheDestinationOfTheOther) {
  ut_txa30_pipe_arp_wait(ctx_, kUnicast, kArpNs, kStepNs, false);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kUnicast, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;
  ut_txa30_pipe_mark(ctx_);

  ASSERT_LT(ut_txa30_pipe_update_dest(ctx_, &dst), 0);

  EXPECT_EQ(ut_txa30_pipe_accepted(ctx_, kR), 0u);
}

/* a call that mutes R and waits for ARP keeps R muted over one that unmutes it meanwhile
 */
TEST_P(St30TxMutePipeTest, MuteOfACallHoldsOverACallDuringItsArpWait) {
  struct st_tx_dest_info meanwhile = {};
  memcpy(meanwhile.dip_addr, kGroup, sizeof(kGroup));
  ut_txa30_pipe_arp_wait(ctx_, kUnicast, kFrameNs, kStepNs, true);
  ut_txa30_pipe_arp_wait_then(ctx_, &meanwhile);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kUnicast, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;
  ASSERT_EQ(ut_txa30_pipe_update_dest(ctx_, &dst), 0);

  Run();

  EXPECT_EQ(ut_txa30_pipe_accepted(ctx_, kR), 0u);
}

/* IS-05: disable the sender, stage a new destination, enable it */
TEST_P(St30TxMutePipeTest, PortUnmutedToANewDestinationSendsNothingToTheOld) {
  ASSERT_EQ(Update(true, true), 0);
  Run();
  ASSERT_EQ(Update(true, true, kNewGroup), 0);
  Run();
  ASSERT_EQ(Update(false, false, kNewGroup), 0);
  ut_txa30_pipe_expect_dip(ctx_, kNewGroupU32);

  Run();

  EXPECT_EQ(ut_txa30_pipe_to_other_dip(ctx_, kR), 0u);
  EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kR), kRunPkts - kFifoPkts - 1);
}

INSTANTIATE_TEST_SUITE_P(Pacing, St30TxMutePipeTest,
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

/* TSC pacing: each pkt reaches the NIC ring at its time, so the ring shows the pacing */
class St30TxMuteTimeTest : public St30TxMutePipeBase {
 protected:
  void SetUp() override {
    St30TxMutePipeBase::SetUp();
    Start(UT_TXA30_PIPE_TSC_SHARED);
  }
  void ExpectOnTime(int leg) {
    EXPECT_GT(ut_txa30_pipe_min_gap_ns(ctx_, leg), kPktNs / 2);
    EXPECT_LT(ut_txa30_pipe_max_late_ns(ctx_, leg), kOnTimeNs);
  }
  /* the RTP sequence breaks of port P over a run after the update */
  int SeqBreaksOfPAfter(bool mute_r, const uint8_t* new_r = nullptr) {
    int before = ut_txa30_pipe_seq_breaks(ctx_, kP);
    EXPECT_EQ(Update(false, mute_r, new_r), 0);
    Run();
    EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kP), kRunPkts - 1);
    return ut_txa30_pipe_seq_breaks(ctx_, kP) - before;
  }
};

TEST_F(St30TxMuteTimeTest, OtherPortKeepsItsTime) {
  ASSERT_EQ(Update(true, false), 0);

  Run();

  ExpectOnTime(kR);
}

TEST_F(St30TxMuteTimeTest, PortSendsAgainOnTimeWithoutABurst) {
  ASSERT_EQ(Update(true, true), 0);
  Run();
  ASSERT_EQ(Update(false, false), 0);

  Run();

  ExpectOnTime(kP);
  ExpectOnTime(kR);
}

TEST_F(St30TxMuteTimeTest, MuteOfOnePortKeepsTheRtpSequenceOfTheOther) {
  Run();

  EXPECT_EQ(SeqBreaksOfPAfter(true), 0);
}

TEST_F(St30TxMuteTimeTest, UnmuteOfOnePortKeepsTheRtpSequenceOfTheOther) {
  ASSERT_EQ(Update(false, true), 0);
  Run();

  EXPECT_EQ(SeqBreaksOfPAfter(false), 0);
}

TEST_F(St30TxMuteTimeTest, AddressOfAMutedPortIsNotRead) {
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kGroup[kP], MTL_IP_ADDR_LEN);
  memcpy(dst.dip_addr[kR], kNoRoute, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;

  EXPECT_EQ(ut_txa30_pipe_update_dest(ctx_, &dst), 0);
  memset(dst.dip_addr[kR], 0, MTL_IP_ADDR_LEN);
  EXPECT_EQ(ut_txa30_pipe_update_dest(ctx_, &dst), 0);
}

TEST_F(St30TxMuteTimeTest, OneCallMutesAPortAndRetargetsTheOther) {
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kNewGroup, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;
  ASSERT_EQ(ut_txa30_pipe_update_dest(ctx_, &dst), 0);

  Run();

  EXPECT_EQ(ut_txa30_pipe_last_dip(ctx_, kP), kNewGroupU32);
  EXPECT_EQ(ut_txa30_pipe_accepted(ctx_, kR), 0u);
}

TEST_F(St30TxMuteTimeTest, PortSendsAgainToTheDestinationOfThatCall) {
  ASSERT_EQ(Update(false, true), 0);
  Run();
  ASSERT_EQ(Update(false, false, kNewGroup), 0);

  Run();

  EXPECT_EQ(ut_txa30_pipe_last_dip(ctx_, kR), kNewGroupU32);
}

/* TSC pacing on a queue of the session, whose pkts wait in the session while the NIC
 * ring of their port is hung */
class St30TxMuteHeldTest : public St30TxMutePipeBase {
 protected:
  void SetUp() override {
    St30TxMutePipeBase::SetUp();
    Start(UT_TXA30_PIPE_TSC_DEDICATED);
  }
};

/* the hung ring of R fills (512 descs), then its fifo (512 pkts), and the builder holds
 * the next pkt of R: a call that mutes R and one right after that sends it to a new
 * destination drop that pkt too */
TEST_F(St30TxMuteHeldTest, PortUnmutedToANewDestinationSendsNoPktBuiltBefore) {
  constexpr uint64_t kHeldNs = (512 + 512 + 2 * kFifoPkts) * kPktNs;
  ut_txa30_pipe_set_link(ctx_, kR, false);
  ut_txa30_pipe_run(ctx_, kHeldNs, 10 * kStepNs);
  ut_txa30_pipe_mark(ctx_);
  ut_txa30_pipe_run(ctx_, kFrameNs, kStepNs);
  ASSERT_EQ(ut_txa30_pipe_accepted(ctx_, kP), 0u);
  ASSERT_EQ(Update(false, true), 0);
  ASSERT_EQ(Update(false, false, kNewGroup), 0);
  ut_txa30_pipe_set_link(ctx_, kR, true);
  ut_txa30_pipe_expect_dip(ctx_, kNewGroupU32);

  Run();

  EXPECT_EQ(ut_txa30_pipe_to_other_dip(ctx_, kR), 0u);
  EXPECT_GT(ut_txa30_pipe_accepted(ctx_, kR), 0u);
}

/* st30p_tx_update_destination() hands the mute to its transport session */
TEST_F(St30TxMuteTimeTest, MuteThroughThePipelineSilencesThePort) {
  ASSERT_EQ(ut30p_tx_init(), 0);
  ut30p_tx_ctx* pipe = ut30p_tx_ctx_create(2);
  ASSERT_NE(pipe, nullptr);
  ut30p_tx_set_transport(pipe, ut_txa30_pipe_handle(ctx_));
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kGroup[kP], MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;

  EXPECT_EQ(ut_txa30_pipe_update_dest_st30p(ctx_, ut30p_tx_handle(pipe), &dst), 0);
  Run();

  EXPECT_EQ(ut_txa30_pipe_accepted(ctx_, kR), 0u);
  ut30p_tx_ctx_destroy(pipe);
}

}  // namespace
