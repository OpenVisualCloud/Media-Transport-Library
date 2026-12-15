/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20_rx_update_source() with st_rx_source_info.detach: a detached port has no RX
 * queue, flow or multicast membership, so the session gets nothing from it, while the
 * session and its other port stay; an update without it attaches the port again.
 */

#include <gtest/gtest.h>

#include <cstring>

#include "common/ut_rx_wire.h"
#include "session/st20/st20_rx_test_base.h"

namespace {

constexpr uint32_t kFrameTicks = 3003;
constexpr uint32_t kTs = 900000000;
constexpr int kFrames = 3;
constexpr int kCycles = 50;
constexpr uint16_t kUdp = 20000;
constexpr enum mtl_session_port kP = MTL_SESSION_PORT_P;
constexpr enum mtl_session_port kR = MTL_SESSION_PORT_R;
constexpr uint8_t kGroup[MTL_IP_ADDR_LEN] = {239, 1, 1, 1};
constexpr uint8_t kNewGroup[MTL_IP_ADDR_LEN] = {239, 1, 1, 2};
constexpr uint8_t kUnicast[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{10, 0, 0, 1},
                                                                     {10, 0, 0, 2}};

/* both ports on one group */
struct st_rx_source_info source(const uint8_t* ip, bool detach_p = false,
                                bool detach_r = false) {
  struct st_rx_source_info src = {};
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    memcpy(src.ip_addr[i], ip, MTL_IP_ADDR_LEN);
    src.udp_port[i] = kUdp;
  }
  src.detach[kP] = detach_p;
  src.detach[kR] = detach_r;
  return src;
}

}  // namespace

class St20RxDetachTest : public St20RxBaseTest {
 protected:
  void SetUp() override {
    St20RxBaseTest::SetUp();
    ASSERT_EQ(update(source(kGroup)), 0);
  }

  int update(struct st_rx_source_info src) {
    return ut20_update_source(ctx_, &src);
  }

  /* kFrames frames of ip on the wire of port: the frames the session delivered */
  int frames_from(enum mtl_session_port port, const uint8_t* ip = kGroup) {
    int before = frames_received();
    for (int f = 0; f < kFrames; f++, ts_ += kFrameTicks)
      ut20_wire_send_frame(ctx_, ts_, port, ip, kUdp);
    return frames_received() - before;
  }

  /* pkts [from, to) of frame ts on the wire of port */
  void pkts(enum mtl_session_port port, uint32_t ts, int from, int to) {
    for (int i = from; i < to; i++) {
      ut20_wire_send_pkt(ctx_, i, ts, port, kGroup, kUdp);
      ut20_wire_poll(ctx_);
    }
  }

  uint32_t ts_ = kTs;
};

TEST_F(St20RxDetachTest, DetachedPortGetsNoPacket) {
  struct st_rx_source_info src = {};
  memcpy(src.ip_addr[kP], kUnicast[kP], MTL_IP_ADDR_LEN);
  memcpy(src.ip_addr[kR], kUnicast[kR], MTL_IP_ADDR_LEN);
  src.udp_port[kP] = src.udp_port[kR] = kUdp;
  src.detach[kR] = true;
  ASSERT_EQ(update(src), 0);

  EXPECT_EQ(frames_from(kR, kUnicast[kR]), 0);
  EXPECT_EQ(received(), 0u);
}

TEST_F(St20RxDetachTest, OtherPortKeepsDeliveringFrames) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);

  EXPECT_EQ(frames_from(kP), kFrames);
}

/* as a port whose link is down */
TEST_F(St20RxDetachTest, DetachedPortIsChargedNoLoss) {
  ASSERT_EQ(update(source(kGroup, true, false)), 0);

  ASSERT_EQ(frames_from(kR), kFrames);
  ASSERT_EQ(frames_from(kR), kFrames);

  EXPECT_EQ(port_lost(kP), 0u);
  EXPECT_EQ(ooo(), 0u) << "stat_lost_packets";
  EXPECT_EQ(frames_partial(kP), 0u);
}

/* the frames of the other port while it was detached are no loss of it */
TEST_F(St20RxDetachTest, AttachedPortIsChargedNoLossOfItsDetachedTime) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(frames_from(kP), kFrames);
  ASSERT_EQ(update(source(kGroup)), 0);

  for (int f = 0; f < kFrames; f++, ts_ += kFrameTicks) {
    ut20_wire_send_frame(ctx_, ts_, kP, kGroup, kUdp);
    ut20_wire_send_frame(ctx_, ts_, kR, kGroup, kUdp);
  }

  EXPECT_EQ(port_lost(kR), 0u);
  EXPECT_EQ(ooo(), 0u) << "stat_lost_packets";
}

/* as at a session create, the frame in progress at the attach is charged the pkts sent
 * before it; none of the frames after it */
TEST_F(St20RxDetachTest, AttachInAFrameIsChargedAtMostThePartBeforeIt) {
  int before = pkts_per_frame() / 2;
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(frames_from(kP), kFrames);
  pkts(kP, ts_, 0, before);

  ASSERT_EQ(update(source(kGroup)), 0);
  pkts(kP, ts_, before, pkts_per_frame());
  pkts(kR, ts_, before, pkts_per_frame());
  ts_ += kFrameTicks;
  for (int f = 0; f < kFrames; f++, ts_ += kFrameTicks) {
    ut20_wire_send_frame(ctx_, ts_, kR, kGroup, kUdp);
    ut20_wire_send_frame(ctx_, ts_, kP, kGroup, kUdp);
  }

  EXPECT_LE(port_lost(kR), static_cast<uint64_t>(before));
}

/* the loss of a port while it was attached is charged, although it is detached before
 * the slot of the frame is reused */
TEST_F(St20RxDetachTest, LossOfAPortBeforeItsDetachIsCharged) {
  ut20_wire_send_frame(ctx_, ts_, kP, kGroup, kUdp);
  pkts(kR, ts_, 0, pkts_per_frame() - 1);
  ts_ += kFrameTicks;

  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(frames_from(kP), kFrames);

  EXPECT_EQ(port_lost(kR), 1u);
  EXPECT_EQ(port_lost(kP), 0u);
}

/* an update that detaches no port leaves the loss to the late twins of the frames */
TEST_F(St20RxDetachTest, UpdateOfNoDetachChargesNoLossALateTwinCovers) {
  ut20_wire_send_frame(ctx_, ts_, kP, kGroup, kUdp);
  ASSERT_EQ(update(source(kGroup)), 0);
  ut20_wire_send_frame(ctx_, ts_, kR, kGroup, kUdp);
  ts_ += kFrameTicks;

  for (int f = 0; f < kFrames; f++, ts_ += kFrameTicks) {
    ut20_wire_send_frame(ctx_, ts_, kP, kGroup, kUdp);
    ut20_wire_send_frame(ctx_, ts_, kR, kGroup, kUdp);
  }

  EXPECT_EQ(port_lost(kR), 0u);
  EXPECT_EQ(ooo(), 0u) << "stat_lost_packets";
}

/* the sender of the other port restarts on a clock behind */
TEST_F(St20RxDetachTest, JumpBackOfTheOtherPortResumesAfterThreshold) {
  ASSERT_EQ(update(source(kGroup, true, false)), 0);
  ASSERT_EQ(frames_from(kR), kFrames);
  int before = frames_received();

  ts_ = 5000;
  for (int f = 1; f < ut20_redundant_error_threshold(); f++, ts_ += kFrameTicks)
    ut20_wire_send_frame(ctx_, ts_, kR, kGroup, kUdp);
  ASSERT_EQ(frames_received(), before) << "a frame behind before the threshold";

  EXPECT_EQ(frames_from(kR), kFrames);
}

/* R lags P by three frames, behind both slots, so its frames are dropped as late; when
 * P is detached, R takes over at the first frame P did not deliver */
TEST_F(St20RxDetachTest, DetachOfTheLeadingLegDeliversNoFrameTwice) {
  for (uint32_t f = 0; f < 30; f++) {
    ut20_wire_send_frame(ctx_, kTs + f * kFrameTicks, kP, kGroup, kUdp);
    if (f >= 3) ut20_wire_send_frame(ctx_, kTs + (f - 3) * kFrameTicks, kR, kGroup, kUdp);
  }
  ASSERT_EQ(frames_received(), 30);
  ASSERT_EQ(update(source(kGroup, true, false)), 0);

  for (uint32_t f = 30; f < 40; f++)
    ut20_wire_send_frame(ctx_, kTs + (f - 3) * kFrameTicks, kR, kGroup, kUdp);

  EXPECT_EQ(frames_received(), 37) << "frames of R that P delivered, a second time";
}

/* the same with frame 30 half received on P: R completes it, then each frame once in
 * order */
TEST_F(St20RxDetachTest, DetachOfTheLeadingLegInAFrameDeliversEachFrameOnceInOrder) {
  for (uint32_t f = 0; f < 30; f++) {
    ut20_wire_send_frame(ctx_, kTs + f * kFrameTicks, kP, kGroup, kUdp);
    if (f >= 3) ut20_wire_send_frame(ctx_, kTs + (f - 3) * kFrameTicks, kR, kGroup, kUdp);
  }
  ut20_ctx_enable_delivery_log(ctx_);
  pkts(kP, kTs + 30 * kFrameTicks, 0, pkts_per_frame() / 2);
  ASSERT_EQ(update(source(kGroup, true, false)), 0);

  for (uint32_t f = 30; f < 40; f++)
    ut20_wire_send_frame(ctx_, kTs + (f - 3) * kFrameTicks, kR, kGroup, kUdp);

  ASSERT_EQ(ut20_delivery_count(ctx_), 7);
  for (int i = 0; i < 7; i++)
    EXPECT_EQ(ut20_delivery_get(ctx_, i)->rtp_timestamp, kTs + (30 + i) * kFrameTicks)
        << "delivery " << i;
}

TEST_F(St20RxDetachTest, DetachOfOnePortLeavesTheOtherInItsGroup) {
  int leaves = ut_rxw_leaves(kP);

  ASSERT_EQ(update(source(kGroup, false, true)), 0);

  EXPECT_EQ(ut_rxw_leaves(kP) - leaves, 0) << "port P left and joined its group again";
}

TEST_F(St20RxDetachTest, AttachOfOnePortLeavesTheOtherInItsGroup) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  int leaves = ut_rxw_leaves(kP);

  ASSERT_EQ(update(source(kGroup)), 0);

  EXPECT_EQ(ut_rxw_leaves(kP) - leaves, 0) << "port P left and joined its group again";
}

/* a pkt that waits in the queue of P while R detaches still makes its frame */
TEST_F(St20RxDetachTest, DetachOfOnePortLosesNoPacketOfTheOther) {
  ut20_wire_send_pkt(ctx_, 0, ts_, kP, kGroup, kUdp);
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ut20_wire_send_pkt(ctx_, 1, ts_, kP, kGroup, kUdp);
  ut20_wire_poll(ctx_);

  EXPECT_EQ(frames_received(), 1);
}

TEST_F(St20RxDetachTest, DetachFreesTheQueueOfThePort) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);

  EXPECT_FALSE(ut_rxw_has_queue(kR));
}

TEST_F(St20RxDetachTest, DetachLeavesTheGroupOnce) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(update(source(kGroup, false, true)), 0);

  EXPECT_EQ(ut_rxw_members(kR), 0);
  EXPECT_EQ(ut_rxw_leaves(kR), 1);
  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
}

TEST_F(St20RxDetachTest, AllPortsDetachedDeliverNothing) {
  ASSERT_EQ(update(source(kGroup, true, true)), 0);

  EXPECT_EQ(frames_from(kP) + frames_from(kR), 0);
}

TEST_F(St20RxDetachTest, ReattachToTheSameSourceReceives) {
  ASSERT_EQ(update(source(kGroup, true, true)), 0);
  ASSERT_EQ(update(source(kGroup)), 0);

  EXPECT_EQ(frames_from(kR), kFrames);
}

TEST_F(St20RxDetachTest, ReattachToANewSourceReceives) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(update(source(kNewGroup)), 0);

  EXPECT_EQ(frames_from(kR, kNewGroup), kFrames);
}

TEST_F(St20RxDetachTest, RepeatedDetachAndAttachLeakNothing) {
  for (int i = 0; i < kCycles; i++) {
    ASSERT_EQ(update(source(kGroup, true, i % 2)), 0);
    ASSERT_EQ(update(source(kGroup)), 0);
  }

  EXPECT_EQ(ut_rxw_queues_out(), 2);
  EXPECT_EQ(ut_rxw_members(kP), 1);
  EXPECT_EQ(ut_rxw_members(kR), 1);
  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
}

TEST_F(St20RxDetachTest, AddressOfADetachedPortIsNotRead) {
  struct st_rx_source_info src = {};
  memcpy(src.ip_addr[kP], kUnicast[kP], MTL_IP_ADDR_LEN);
  memcpy(src.ip_addr[kR], kUnicast[kP], MTL_IP_ADDR_LEN);
  src.detach[kR] = true;

  EXPECT_EQ(update(src), 0);
  memset(src.ip_addr[kR], 0, MTL_IP_ADDR_LEN);
  EXPECT_EQ(update(src), 0);
}

TEST_F(St20RxDetachTest, DetachedPortHasNoRtcpReceiver) {
  ut20_ctx_enable_rtcp(ctx_);
  ASSERT_EQ(update(source(kNewGroup)), 0);
  ASSERT_EQ(ut20_rtcp_receivers(kR), 1);

  ASSERT_EQ(update(source(kNewGroup, false, true)), 0);

  EXPECT_EQ(ut20_rtcp_receivers(kR), 0);
}

TEST_F(St20RxDetachTest, QueueMetaOfADetachedPortIsZero) {
  struct st_queue_meta meta = {};
  ASSERT_EQ(ut20_queue_meta(ctx_, &meta), 0);
  ASSERT_NE(meta.queue_id[kR], 0) << "the wire's queue ids start at 1";

  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(ut20_queue_meta(ctx_, &meta), 0);

  EXPECT_EQ(meta.queue_id[kR], 0);
}

/* the session did not join the group of an update whose queue setup failed */
TEST_F(St20RxDetachTest, FailedUpdateThenDetachLeavesNoGroupItDidNotJoin) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(source(kNewGroup)), 0);
  ut_rxw_fail_get(false);

  ASSERT_EQ(update(source(kGroup, true, true)), 0);

  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
  EXPECT_EQ(ut_rxw_queues_out(), 0);
}

class St20RxSinglePortDetachTest : public St20RxDetachTest {
 protected:
  int num_port() const override {
    return 1;
  }
};

TEST_F(St20RxSinglePortDetachTest, DetachOfTheOnlyPortThenAttachReceives) {
  struct st_rx_source_info src = source(kGroup, true);
  memset(src.ip_addr[kP], 0, MTL_IP_ADDR_LEN);

  ASSERT_EQ(update(src), 0) << "the address of a detached port is not read";
  EXPECT_EQ(ut_rxw_members(kP), 0);
  EXPECT_FALSE(ut_rxw_has_queue(kP));
  EXPECT_EQ(frames_from(kP), 0);

  ASSERT_EQ(update(source(kGroup)), 0);
  EXPECT_EQ(ut_rxw_members(kP), 1);
  EXPECT_EQ(frames_from(kP), kFrames);
  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
}

/* St22: the same update, through st22_rx_update_source() */
class St22RxDetachTest : public St20RxBaseTest {
 protected:
  void SetUp() override {
    St20RxBaseTest::SetUp();
    ut20_ctx_enable_st22(ctx_);
    struct st_rx_source_info src = source(kGroup);
    ASSERT_EQ(st22_rx_update_source(ut20_handle22(ctx_), &src), 0);
  }
};

TEST_F(St22RxDetachTest, DetachLeavesTheGroupOfThePortOnly) {
  struct st_rx_source_info src = source(kGroup, false, true);

  ASSERT_EQ(st22_rx_update_source(ut20_handle22(ctx_), &src), 0);

  EXPECT_EQ(ut_rxw_members(kR), 0);
  EXPECT_EQ(ut_rxw_leaves(kP), 0);
}
