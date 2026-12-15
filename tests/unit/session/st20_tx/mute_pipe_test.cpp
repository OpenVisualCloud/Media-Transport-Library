/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20_tx_update_destination() with st_tx_dest_info.mute on the production builder and
 * transmitter of a redundant 1080p59.94 session. The transmitter drops each pkt of a
 * muted port at its time, so the frames and the other port keep their time, and the NIC
 * ring of the port is flushed once, so it holds no frame. The flush runs without the
 * session lock, the other port sending, and no visit touches the flushed queue. A call
 * without it sends again from a frame start, to the destination of that call only.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxMute*'
 */

#include <gtest/gtest.h>

#include <cstring>
#include <ostream>
#include <string>

#include "common/ut_tx_ring.h"
#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st22p_tx_harness.h"
#include "session/st20_tx_harness.h"
#include "session/stderr_capture.h"

namespace {

constexpr int kP = 0;
constexpr int kR = 1;
constexpr uint16_t kNbDesc = 512;
constexpr uint16_t kNbDescDeep = 2048; /* MT_DEV_TX_DESC_DEEP */
constexpr uint64_t kStepNs = 1000;
constexpr uint64_t kFrameNs = 16683333;
/* mid-frame */
constexpr uint64_t kStartNs = 58000000;
constexpr uint64_t kRunNs = 6 * kFrameNs;
constexpr int kRunFrames = 6;
constexpr uint64_t kHangNs = 1000000000;
constexpr uint64_t kPollNs = 100000000;
constexpr uint64_t kFlagNs = 1000000;
/* a descriptor at 10 Gb/s; a pkt is a header and a payload one */
constexpr uint64_t kWireNs = 550;
constexpr int64_t kOnTimeNs = 2 * kStepNs + 2 * kWireNs;
constexpr uint8_t kGroup[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{239, 1, 1, 1},
                                                                   {239, 1, 1, 2}};
constexpr uint8_t kNewGroup[MTL_IP_ADDR_LEN] = {239, 9, 9, 9};
constexpr uint32_t kNewGroupU32 = 0xEF090909;
/* not on the /24 of the port, which has no gateway */
constexpr uint8_t kNoRoute[MTL_IP_ADDR_LEN] = {10, 0, 0, 1};
/* on the /24 of the port; its ARP reply takes kArpNs, or never comes */
constexpr uint8_t kUnicast[MTL_IP_ADDR_LEN] = {192, 168, 0, 2};
constexpr uint64_t kArpNs = 3 * kFrameNs;
/* from the ask of a frame: the ring of R still holds the end of the frame before */
constexpr uint64_t kTailNs = 2800000;
/* a flush the pipe runs through, longer than any on hardware */
constexpr uint64_t kFlushNs = 2 * kFrameNs;
/* before a frame start: the builder has yet to reach it as the flag of a link up comes,
 * and the drain of a deep ring the port waits for ends after it */
constexpr uint64_t kUpNs = 6000000;

struct MuteCase {
  const char* name;
  bool reclaim;
  bool igc;
  bool ptp;
};

void PrintTo(const MuteCase& c, std::ostream* os) {
  *os << c.name;
}

class St20TxMutePipeTest : public ::testing::TestWithParam<MuteCase> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
    ut_txv_pipe_case c = {};
    c.width = 1920;
    c.height = 1080;
    c.frames_cnt = 4;
    c.num_port = 2;
    c.ring_mode = UT_TXR_FREE_ON_CLEANUP;
    c.free_thresh = 32;
    c.wire_ns = kWireNs;
    c.nb_tx_desc[kP] = kNbDesc;
    c.nb_tx_desc[kR] = nb_desc_r_;
    c.in_order = true;
    c.reclaim = GetParam().reclaim;
    c.igc = GetParam().igc;
    c.ptp = GetParam().ptp;
    ASSERT_EQ(ut_txv_pipe_setup(ctx_, &c), 0);
    ASSERT_EQ(ut_txv_pipe_direct_chain(ctx_), GetParam().igc);
    ut_txv_zc_set_hang_ns(ctx_, kHangNs);
    ut_txv_pipe_run(ctx_, kStartNs, kStepNs);
  }
  void TearDown() override {
    EXPECT_EQ(ut_txv_pipe_teardown(ctx_), 0);
    ut_txv_destroy(ctx_);
  }
  /* each port to its group, or to new_r for R; a muted port has no address */
  int Update(bool mute_p, bool mute_r, const uint8_t* new_r = nullptr,
             enum ut_txv_dest_api api = UT_TXV_DEST_ST20, void* handle = nullptr) {
    struct st_tx_dest_info dst = {};
    dst.mute[kP] = mute_p;
    dst.mute[kR] = mute_r;
    memcpy(dst.dip_addr[kP], kGroup[kP], MTL_IP_ADDR_LEN);
    memcpy(dst.dip_addr[kR], new_r ? new_r : kGroup[kR], MTL_IP_ADDR_LEN);
    return ut_txv_pipe_update_dest_via(ctx_, api, handle, &dst);
  }
  /* the frames the app handed over in ns from now */
  int Run(uint64_t ns = kRunNs) {
    uint64_t before = ut_txv_pipe_frames_asked(ctx_);
    ut_txv_pipe_mark(ctx_);
    ut_txv_pipe_run(ctx_, ns, kStepNs);
    return static_cast<int>(ut_txv_pipe_frames_asked(ctx_) - before);
  }
  uint64_t Pkts(int frames) {
    return static_cast<uint64_t>(frames) * ut_txv_pipe_total_pkts(ctx_);
  }
  /* the link of R goes down for a frame past its poll, then up */
  void FlapR() {
    ut_txv_pipe_set_link(ctx_, kR, false);
    ut_txv_pipe_run(ctx_, kPollNs + kFrameNs, kStepNs);
    ut_txv_pipe_set_link(ctx_, kR, true);
  }
  /* steps until done(), at most max_ns: false if it never was */
  template <typename F>
  bool RunUntil(F done, uint64_t max_ns) {
    for (uint64_t ns = 0; !done(); ns += kStepNs) {
      if (ns >= max_ns) return false;
      ut_txv_pipe_run(ctx_, kStepNs, kStepNs);
    }
    return true;
  }
  ut_txv_ctx* ctx_ = nullptr;
  uint16_t nb_desc_r_ = kNbDesc;
};

/* R on a deep port: the drain of its ring after a link up outlasts the lead of the
 * builder */
class St20TxMuteDeepPipeTest : public St20TxMutePipeTest {
 protected:
  St20TxMuteDeepPipeTest() {
    nb_desc_r_ = kNbDescDeep;
  }
};

TEST_P(St20TxMutePipeTest, MutedPortSendsNothing) {
  ASSERT_EQ(Update(false, true), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St20TxMutePipeTest, OtherPortKeepsEachPktOnTime) {
  ASSERT_EQ(Update(true, false), 0);

  Run();

  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kR), Pkts(kRunFrames - 1));
  EXPECT_LT(ut_txv_pipe_max_late_ns(ctx_, kR), kOnTimeNs);
}

TEST_P(St20TxMutePipeTest, FramesKeepTheirCadenceWithOnePortMuted) {
  ASSERT_EQ(Update(true, false), 0);

  EXPECT_NEAR(Run(), kRunFrames, 1);
  EXPECT_EQ(ut_txv_pipe_first_frame_busy(ctx_), 0u);
}

TEST_P(St20TxMutePipeTest, FramesKeepTheirCadenceWithEveryPortMuted) {
  ASSERT_EQ(Update(true, true), 0);

  EXPECT_NEAR(Run(), kRunFrames, 1);
  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kP) + ut_txv_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St20TxMutePipeTest, NicRingOfAMutedPortHoldsNoFrame) {
  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_ring_holds_frames(ctx_, kR), 0);
}

/* a second mute finds no pkt of the session in the ring */
TEST_P(St20TxMutePipeTest, MuteOfAMutedPortFlushesItsRingOnce) {
  ASSERT_EQ(Update(false, true), 0);
  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_flushes(ctx_, kR), 1);
}

TEST_P(St20TxMutePipeTest, MuteOfAPortWithoutAQueueSkipsTheFlush) {
  ut_txv_pipe_hide(ctx_, kR, true, false);

  EXPECT_EQ(Update(false, true), 0);
  EXPECT_EQ(ut_txv_pipe_null_flushes(ctx_), 0);
}

TEST_P(St20TxMutePipeTest, MuteOfAPortWithoutAPadSkipsTheFlush) {
  ut_txv_pipe_hide(ctx_, kR, false, true);

  EXPECT_EQ(Update(false, true), 0);
  EXPECT_EQ(ut_txv_pipe_null_flushes(ctx_), 0);
}

TEST_P(St20TxMutePipeTest, PortSendsAgainFromAFrameStart) {
  ASSERT_EQ(Update(false, true), 0);
  Run();
  ASSERT_EQ(Update(false, false), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_first_idx(ctx_, kR), 0u);
  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kR), Pkts(kRunFrames - 2));
}

TEST_P(St20TxMutePipeTest, PortSendsAgainOnTime) {
  ASSERT_EQ(Update(true, true), 0);
  Run();
  ASSERT_EQ(Update(false, false), 0);

  Run();

  EXPECT_LT(ut_txv_pipe_max_late_ns(ctx_, kP), kOnTimeNs);
  EXPECT_LT(ut_txv_pipe_max_late_ns(ctx_, kR), kOnTimeNs);
  EXPECT_EQ(ut_txv_pipe_rtp_repeats(ctx_, kR), 0);
}

/* a call soon after the link up of R, the builder short of the next frame start, which is
 * before the drain of the ring of R: R sends from the frame after */
TEST_P(St20TxMuteDeepPipeTest, PortSendsAgainAfterTheDrainOfItsLinkUp) {
  uint64_t pkt0;
  ASSERT_EQ(Update(false, true), 0);
  ut_txv_pipe_set_flag_delay(ctx_, kFlagNs);
  ut_txv_pipe_set_link(ctx_, kR, false);
  ut_txv_pipe_run_to_next_frame(ctx_, kStepNs, &pkt0);
  ut_txv_pipe_run(ctx_, pkt0 + kFrameNs - kUpNs - ut_txv_pipe_now_ns(ctx_), kStepNs);
  ut_txv_pipe_set_link(ctx_, kR, true);
  ASSERT_TRUE(
      RunUntil([this] { return ut_txv_pipe_link_resume_tsc(ctx_, kR) != 0; }, kPollNs));
  uint64_t resume = ut_txv_pipe_link_resume_tsc(ctx_, kR);
  ASSERT_GT(resume, pkt0 + kFrameNs);
  ASSERT_EQ(Update(false, false), 0);
  ut_txv_pipe_mark(ctx_);

  ut_txv_pipe_run(ctx_, resume - ut_txv_pipe_now_ns(ctx_), kStepNs);

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
  Run(2 * kFrameNs);
  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kR), Pkts(1));
}

TEST_P(St20TxMutePipeTest, PortSendsAgainToTheDestinationOfThatCall) {
  ASSERT_EQ(Update(false, true), 0);
  Run();
  ASSERT_EQ(Update(false, false, kNewGroup), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_last_dip(ctx_, kR), kNewGroupU32);
}

/* IS-05 disable, stage, enable, while the session ring holds a frame start for the old */
TEST_P(St20TxMutePipeTest, PortUnmutedToANewDestinationSendsNothingToTheOld) {
  ASSERT_EQ(Update(true, true), 0);
  Run();
  ASSERT_EQ(Update(true, true, kNewGroup), 0);
  ASSERT_TRUE(ut_txv_pipe_run_to_queued_frame_start(ctx_, kR, kRunNs, kStepNs));
  ASSERT_EQ(Update(false, false, kNewGroup), 0);
  ut_txv_pipe_expect_dip(ctx_, kR, kNewGroupU32);

  Run();

  EXPECT_EQ(ut_txv_pipe_to_other_dip(ctx_, kR), 0u);
  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kR), Pkts(kRunFrames - 2));
}

TEST_P(St20TxMutePipeTest, OneCallMutesAPortAndRetargetsTheOther) {
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kNewGroup, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;
  ASSERT_EQ(ut_txv_pipe_update_dest(ctx_, &dst), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_last_dip(ctx_, kP), kNewGroupU32);
  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St20TxMutePipeTest, PortWhoseNewDestinationFailsStaysMuted) {
  ASSERT_EQ(Update(false, true), 0);
  ASSERT_LT(Update(false, false, kNoRoute), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St20TxMutePipeTest, AddressOfAMutedPortIsNotRead) {
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kGroup[kP], MTL_IP_ADDR_LEN);
  memcpy(dst.dip_addr[kR], kNoRoute, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;

  EXPECT_EQ(ut_txv_pipe_update_dest(ctx_, &dst), 0);
  memset(dst.dip_addr[kR], 0, MTL_IP_ADDR_LEN);
  EXPECT_EQ(ut_txv_pipe_update_dest(ctx_, &dst), 0);
}

/* a destination update of a port that sends goes on mid-frame, as before */
TEST_P(St20TxMutePipeTest, UpdateOfAPortThatSendsGoesOnMidFrame) {
  ASSERT_EQ(Update(false, false), 0);

  Run();

  EXPECT_NE(ut_txv_pipe_first_idx(ctx_, kP), 0u);
}

TEST_P(St20TxMutePipeTest, MutedPortSendsNothingAfterItsLinkComesBack) {
  ASSERT_EQ(Update(false, true), 0);
  FlapR();

  Run(kPollNs + kRunNs);

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
}

/* a resync would drop the pkts of P the session holds */
TEST_P(St20TxMutePipeTest, LinkDownOfAMutedPortCostsTheOtherNoPkt) {
  ASSERT_EQ(Update(false, true), 0);
  Run();
  ut_txv_pipe_set_link(ctx_, kR, false);

  Run(kPollNs + kRunNs);

  EXPECT_EQ(ut_txv_pipe_seq_breaks(ctx_, kP), 0);
}

TEST_P(St20TxMutePipeTest, DropsOfAMutedPortAreNoLinkDownDrops) {
  ASSERT_EQ(Update(false, true), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_link_down_drops(ctx_), 0u);
}

TEST_P(St20TxMutePipeTest, PortMutedPastTheHangTimeSendsAgainWithoutARecovery) {
  ASSERT_EQ(Update(false, true), 0);
  Run(kHangNs + kFrameNs);
  ASSERT_EQ(Update(false, false), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_recoveries(ctx_), 0);
  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kR), Pkts(kRunFrames - 2));
}

/* the muted port tried no burst, so a refusal of its first one, as on a queue other
 * sessions share, is no hang */
TEST_P(St20TxMutePipeTest, PortMutedPastTheHangTimeTakesARefusedBurstWithoutARecovery) {
  ASSERT_EQ(Update(false, true), 0);
  Run(kHangNs + kFrameNs);
  ASSERT_EQ(Update(false, false), 0);
  ut_txv_pipe_refuse_burst(ctx_, kR);

  std::string log = ut_session::capture_stderr([this] { Run(); });

  ASSERT_EQ(ut_txv_pipe_refused_bursts(ctx_, kR), 1);
  EXPECT_EQ(ut_txv_pipe_recoveries(ctx_), 0);
  EXPECT_EQ(log.find("hang duration"), std::string::npos);
  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kR), Pkts(kRunFrames - 2));
}

/* direct chain: a run after the flap long enough for each ring to take nb_tx_desc pkts */
TEST_P(St20TxMutePipeTest, LinkFlapOfAPortThatSendsPinsNoFrameForLong) {
  if (!GetParam().igc) GTEST_SKIP() << "pins are direct chain only";
  Run();
  FlapR();
  ut_txv_pipe_run(ctx_, kPollNs + kRunNs, kStepNs);

  int frames = Run(4 * kRunNs);

  EXPECT_EQ(ut_txv_pipe_pinned_frames(ctx_), 0);
  EXPECT_NEAR(frames, 4 * kRunFrames, 1);
}

TEST_P(St20TxMutePipeTest, LinkFlapOfAMutedPortPinsNoFrameForLong) {
  if (!GetParam().igc) GTEST_SKIP() << "pins are direct chain only";
  ASSERT_EQ(Update(false, true), 0);
  Run();
  FlapR();
  ut_txv_pipe_run(ctx_, kPollNs + kRunNs, kStepNs);

  int frames = Run(4 * kRunNs);

  EXPECT_EQ(ut_txv_pipe_pinned_frames(ctx_), 0);
  EXPECT_NEAR(frames, 4 * kRunFrames, 1);
}

/* the flush fails on a ring the link left hung, a poll before the flag of the link down;
 * once the flag says down, the link drain hands library frames back */
TEST_P(St20TxMutePipeTest, FrameInTheRingOfAFailedFlushIsNotDone) {
  if (!GetParam().igc) GTEST_SKIP() << "pins are direct chain only";
  ut_txv_pipe_set_link(ctx_, kR, false);
  ut_txv_pipe_run(ctx_, kFlagNs / 10, kStepNs);
  ASSERT_EQ(Update(false, true), 0);

  Run(kPollNs - kFlagNs);

  EXPECT_EQ(ut_txv_pipe_done_while_held(ctx_), 0);
}

/* the flush fails as above: the session takes the link resync, so P goes on through the
 * down, and the frames the ring held come back once the link is */
TEST_P(St20TxMutePipeTest, OtherPortGoesOnThroughTheDownOfAPortWhoseFlushFailed) {
  ut_txv_pipe_set_link(ctx_, kR, false);
  ut_txv_pipe_run(ctx_, kFlagNs / 10, kStepNs);
  ASSERT_EQ(Update(false, true), 0);
  ASSERT_GT(ut_txv_pipe_ring_holds_frames(ctx_, kR), 0);
  ut_txv_pipe_run(ctx_, kPollNs + kFrameNs, kStepNs);

  EXPECT_NEAR(Run(), kRunFrames, 1);
  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kP), Pkts(kRunFrames - 1));
  EXPECT_LT(ut_txv_pipe_max_late_ns(ctx_, kP), kOnTimeNs);

  ut_txv_pipe_set_link(ctx_, kR, true);
  ut_txv_pipe_run(ctx_, kPollNs + kHangNs + kFrameNs, kStepNs);

  EXPECT_FALSE(ut_txv_pipe_link_drain(ctx_));
  EXPECT_EQ(ut_txv_pipe_pinned_frames(ctx_), 0);
  EXPECT_NEAR(Run(), kRunFrames, 1);
}

/* the flag says down while the flush waits on the hung ring: the port takes the change
 * after the flush, which asked for the resync */
TEST_P(St20TxMutePipeTest, OtherPortGoesOnWhenTheLinkFlagGoesDownInAFailedFlush) {
  ut_txv_pipe_set_flag_delay(ctx_, kFlagNs);
  ut_txv_pipe_set_link(ctx_, kR, false);
  ut_txv_pipe_run(ctx_, kFlagNs / 10, kStepNs);
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 0);
  ASSERT_EQ(Update(false, true), 0);
  ut_txv_pipe_run(ctx_, kFrameNs, kStepNs);

  EXPECT_NEAR(Run(), kRunFrames, 1);
  EXPECT_LT(ut_txv_pipe_max_late_ns(ctx_, kP), kOnTimeNs);
}

/* the link drain of the down already holds what the ring keeps */
TEST_P(St20TxMutePipeTest, MuteOfAPortWhoseLinkIsDownCostsTheOtherNoPkt) {
  ut_txv_pipe_set_link(ctx_, kR, false);
  ut_txv_pipe_run(ctx_, kPollNs + kFrameNs, kStepNs);
  ut_txv_pipe_mark(ctx_);
  ASSERT_EQ(Update(false, true), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_seq_breaks(ctx_, kP), 0);
}

/* the fake rtcp_tx has no ring: its buffer reset is what empties the NACK source */
TEST_P(St20TxMutePipeTest, MuteDropsWhatAnRtcpNackWouldResend) {
  ut_txv_set_rtcp_legs(ctx_);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_rtcp_resets(ctx_, kR), 1);
  EXPECT_EQ(ut_txv_rtcp_resets(ctx_, kP), 0);
}

TEST_P(St20TxMutePipeTest, MuteThroughSt22SilencesThePort) {
  ASSERT_EQ(Update(false, true, nullptr, UT_TXV_DEST_ST22), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St20TxMutePipeTest, MuteThroughSt20pSilencesThePort) {
  ASSERT_EQ(ut20p_tx_init(), 0);
  ut20p_tx_ctx* pipe = ut20p_tx_ctx_create(2);
  ASSERT_NE(pipe, nullptr);
  ut20p_tx_set_transport(pipe, ut_txv_pipe_handle(ctx_));

  EXPECT_EQ(Update(false, true, nullptr, UT_TXV_DEST_ST20P, ut20p_tx_handle(pipe)), 0);
  Run();

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
  ut20p_tx_ctx_destroy(pipe);
}

TEST_P(St20TxMutePipeTest, MuteThroughSt22pSilencesThePort) {
  ASSERT_EQ(ut22p_tx_init(), 0);
  ut22p_tx_ctx* pipe = ut22p_tx_ctx_create(2);
  ASSERT_NE(pipe, nullptr);
  ut22p_tx_set_transport(pipe, ut_txv_pipe_handle22(ctx_));

  EXPECT_EQ(Update(false, true, nullptr, UT_TXV_DEST_ST22P, ut22p_tx_handle(pipe)), 0);
  Run();

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
  ut22p_tx_ctx_destroy(pipe);
}

TEST_P(St20TxMutePipeTest, MuteOfOnePortHoldsWhenTheNewDestinationOfTheOtherFails) {
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kNoRoute, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;
  ASSERT_LT(ut_txv_pipe_update_dest(ctx_, &dst), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St20TxMutePipeTest, MuteHoldsWhileArpWaitsForTheDestinationOfTheOther) {
  ASSERT_EQ(Update(false, false), 0);
  Run();
  ut_txv_pipe_arp_wait(ctx_, kUnicast, kArpNs, kStepNs, false);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kUnicast, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;
  ut_txv_pipe_mark(ctx_);

  ASSERT_LT(ut_txv_pipe_update_dest(ctx_, &dst), 0);

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
}

/* a call that mutes R and waits for ARP keeps R muted over one that unmutes it meanwhile
 */
TEST_P(St20TxMutePipeTest, MuteOfACallHoldsOverACallDuringItsArpWait) {
  ASSERT_EQ(Update(false, false), 0);
  Run();
  struct st_tx_dest_info meanwhile = {};
  memcpy(meanwhile.dip_addr, kGroup, sizeof(kGroup));
  ut_txv_pipe_arp_wait(ctx_, kUnicast, kFrameNs, kStepNs, true);
  ut_txv_pipe_arp_wait_then(ctx_, &meanwhile);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kUnicast, MTL_IP_ADDR_LEN);
  dst.mute[kR] = true;
  ASSERT_EQ(ut_txv_pipe_update_dest(ctx_, &dst), 0);

  Run();

  EXPECT_EQ(ut_txv_pipe_accepted(ctx_, kR), 0u);
}

TEST_P(St20TxMutePipeTest, FlushHoldsNoSessionLock) {
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 0);

  ASSERT_EQ(Update(false, true), 0);

  ASSERT_EQ(ut_txv_pipe_flushes(ctx_, kR), 1);
  EXPECT_EQ(ut_txv_pipe_locked_flushes(ctx_), 0);
}

TEST_P(St20TxMutePipeTest, OtherPortSendsOnTimeThroughTheFlush) {
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 0);
  ut_txv_pipe_mark(ctx_);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kP), Pkts(1));
  EXPECT_LT(ut_txv_pipe_max_late_ns(ctx_, kP), kOnTimeNs);
}

/* an update that unmutes the port during the flush would let the transmitter on it */
TEST_P(St20TxMutePipeTest, FlushKeepsTheOtherUpdatesOfTheSessionOut) {
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 0);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_unserialized_flushes(ctx_), 0);
}

/* the reclaims of the builder, and the link drain after a link down of P */
TEST_P(St20TxMutePipeTest, NoVisitTouchesTheQueueOfAPortInItsFlush) {
  Run();
  ut_txv_pipe_set_flag_delay(ctx_, kFlagNs);
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 1 << kP, 0);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_flush_touches(ctx_, kR), 0);
  ut_txv_pipe_run(ctx_, kStepNs, kStepNs);
  EXPECT_TRUE(ut_txv_pipe_link_drain(ctx_));
}

/* a link down of R the builder is yet to resync: the resync frees the done pkts of R */
TEST_P(St20TxMutePipeTest, LinkResyncOfAPortWaitsForItsFlush) {
  Run();
  ut_txv_pipe_set_flag_delay(ctx_, kFlagNs);
  ut_txv_pipe_set_link(ctx_, kR, false);
  ASSERT_TRUE(
      RunUntil([this] { return ut_txv_pipe_link_resync(ctx_) & (1 << kR); }, kPollNs));
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 0);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_flush_touches(ctx_, kR), 0);
}

/* the link drain of a down of P frees the done pkts of R while it holds frames */
TEST_P(St20TxMutePipeTest, LinkDrainWaitsForTheFlushOfTheOtherPort) {
  Run();
  ut_txv_pipe_set_flag_delay(ctx_, kFlagNs);
  ut_txv_pipe_set_link(ctx_, kP, false);
  ASSERT_TRUE(RunUntil([this] { return ut_txv_pipe_link_drain(ctx_); }, kPollNs));
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 0);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_flush_touches(ctx_, kR), 0);
}

/* the recovery of the queue of P flushes the queue of R */
TEST_P(St20TxMutePipeTest, QueueRecoveryOfTheOtherPortWaitsForTheFlush) {
  Run();
  ut_txv_pipe_set_real_visit(ctx_, true);
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 1 << kP);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_flush_touches(ctx_, kR), 0);
  EXPECT_EQ(ut_txv_pipe_queue_fatals(ctx_, kP), 0);
  Run(kFrameNs);
  EXPECT_EQ(ut_txv_pipe_queue_fatals(ctx_, kP), 1);
}

/* a migration that moves the session as the flush ends: the update locks it again in
 * its new slot, and the flush ends there */
TEST_P(St20TxMutePipeTest, FlushEndsAfterAMigrationRacesItsRelock) {
  Run();
  ut_txv_pipe_set_real_visit(ctx_, true);
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 1 << kP);
  ut_txv_pipe_flush_migrates(ctx_);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_migration_sleeps(ctx_), 1);
  Run(kFrameNs);
  EXPECT_EQ(ut_txv_pipe_queue_fatals(ctx_, kP), 1);
}

/* the link change waits for the end of the flush, which forgot the frame the ring held */
TEST_P(St20TxMutePipeTest, LinkFlapOfAPortInItsFlushPinsNoFrameForLong) {
  if (!GetParam().igc) GTEST_SKIP() << "pins are direct chain only";
  Run();
  ut_txv_pipe_set_flag_delay(ctx_, kFlagNs);
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 1 << kR, 0);
  ASSERT_EQ(Update(false, true), 0);
  ut_txv_pipe_set_link(ctx_, kR, true);
  ut_txv_pipe_run(ctx_, kRunNs, kStepNs);

  int frames = Run(4 * kRunNs);

  EXPECT_EQ(ut_txv_pipe_pinned_frames(ctx_), 0);
  EXPECT_NEAR(frames, 4 * kRunFrames, 1);
}

/* direct chain: only the last pkt of a frame counts on it, which R drops while the flush
 * waits for its ring to send the pkts before it */
TEST_P(St20TxMutePipeTest, FrameInTheRingOfAPortInItsFlushIsNotDone) {
  if (!GetParam().igc) GTEST_SKIP() << "pins are direct chain only";
  ASSERT_GT(ut_txv_pipe_ring_holds_frames(ctx_, kR), 0);
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 0);

  ASSERT_EQ(Update(false, true), 0);

  EXPECT_EQ(ut_txv_pipe_done_while_held(ctx_), 0);
  EXPECT_EQ(ut_txv_pipe_pinned_frames(ctx_), 0);
  EXPECT_NEAR(Run(), kRunFrames, 1);
}

/* notify_frame_done runs on a scheduler thread (st20_api.h): the mute of the last port
 * that sends, as its ring still holds the end of the frame before, hands it back later */
TEST_P(St20TxMutePipeTest, MuteHandsNoFrameBackOnTheThreadOfTheCall) {
  uint64_t pkt0;
  ASSERT_EQ(Update(true, false), 0);
  ut_txv_pipe_run_to_next_frame(ctx_, kStepNs, &pkt0);
  ut_txv_pipe_run_to_next_frame(ctx_, kStepNs, &pkt0);
  ut_txv_pipe_run(ctx_, kTailNs, kStepNs);
  ASSERT_GT(ut_txv_pipe_ring_holds_frames(ctx_, kR), 0);
  ut_txv_pipe_flush_wait(ctx_, kFlushNs, kStepNs, 0, 0);

  ASSERT_EQ(Update(true, true), 0);

  EXPECT_EQ(ut_txv_pipe_done_in_update(ctx_), 0);
  EXPECT_NEAR(Run(), kRunFrames, 1);
}

/* the RTCP buffer of a port keeps the pkts it sent: the reset of the mute frees the last
 * one of a frame the rings sent */
TEST_P(St20TxMutePipeTest, MuteHandsNoFrameOfTheRtcpBufferBackOnTheThreadOfTheCall) {
  ASSERT_EQ(ut_txv_pipe_rtcp_keep(ctx_, kR), 0);
  Run();
  ut_txv_set_rtcp_legs(ctx_);

  ASSERT_EQ(Update(true, true), 0);

  EXPECT_EQ(ut_txv_rtcp_resets(ctx_, kR), 1);
  EXPECT_EQ(ut_txv_pipe_done_in_update(ctx_), 0);
}

/* a queue recovery before the next visit of the builder, which retires sh_cur */
TEST_P(St20TxMutePipeTest, QueueRecoveryAfterTheFlushKeepsTheFramesInStep) {
  ASSERT_EQ(Update(false, true), 0);
  ASSERT_EQ(ut_txv_pipe_recover(ctx_, kP), 0);

  EXPECT_NEAR(Run(), kRunFrames, 1);
  EXPECT_EQ(ut_txv_pipe_done_while_held(ctx_), 0);
}

/* a frame the app has, or one no pkt counts on, takes no hold */
TEST_P(St20TxMutePipeTest, MuteHoldsOnlyTheFramesInFlight) {
  std::string log = ut_session::capture_stderr([this] {
    EXPECT_EQ(Update(false, true), 0);
    Run(kFrameNs);
  });

  EXPECT_EQ(log.find("err refcnt"), std::string::npos);
}

INSTANTIATE_TEST_SUITE_P(Sessions, St20TxMuteDeepPipeTest,
                         ::testing::Values(MuteCase{"Tsc", false, false, false},
                                           MuteCase{"Reclaim", true, false, false},
                                           MuteCase{"DirectChain", false, true, false},
                                           MuteCase{"Ptp", false, false, true}),
                         [](const ::testing::TestParamInfo<MuteCase>& info) {
                           return info.param.name;
                         });

INSTANTIATE_TEST_SUITE_P(Sessions, St20TxMutePipeTest,
                         ::testing::Values(MuteCase{"Tsc", false, false, false},
                                           MuteCase{"Reclaim", true, false, false},
                                           MuteCase{"DirectChain", false, true, false},
                                           MuteCase{"Ptp", false, false, true}),
                         [](const ::testing::TestParamInfo<MuteCase>& info) {
                           return info.param.name;
                         });

}  // namespace
