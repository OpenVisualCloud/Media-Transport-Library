/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st30_rx_update_source() with st_rx_source_info.detach: a detached port has no RX
 * queue, flow or multicast membership, so the session gets nothing from it, while the
 * session and its other port stay; an update without it attaches the port again.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>

#include "common/ut_rx_wire.h"
#include "session/st30/st30_rx_test_base.h"

namespace {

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

class St30RxDetachTest : public St30RxBaseTest {
 protected:
  void SetUp() override {
    St30RxBaseTest::SetUp();
    ASSERT_EQ(update(source(kGroup)), 0);
  }

  int update(struct st_rx_source_info src) {
    return ut30_update_source(ctx_, &src);
  }

  /* kFrames frames of ip on the wire of port: the frames the session delivered */
  int frames_from(enum mtl_session_port port, const uint8_t* ip = kGroup) {
    int before = frames_done();
    for (int f = 0; f < kFrames; f++, seq_ += ppf(), ts_ += ppf() * spp())
      ut30_wire_send_frame(ctx_, seq_, ts_, port, ip, kUdp);
    return frames_done() - before;
  }

  uint16_t seq_ = 0;
  uint32_t ts_ = kTs;
};

TEST_F(St30RxDetachTest, DetachedPortGetsNoPacket) {
  struct st_rx_source_info src = {};
  memcpy(src.ip_addr[kP], kUnicast[kP], MTL_IP_ADDR_LEN);
  memcpy(src.ip_addr[kR], kUnicast[kR], MTL_IP_ADDR_LEN);
  src.udp_port[kP] = src.udp_port[kR] = kUdp;
  src.detach[kR] = true;
  ASSERT_EQ(update(src), 0);

  EXPECT_EQ(frames_from(kR, kUnicast[kR]), 0);
  EXPECT_EQ(received(), 0u);
}

TEST_F(St30RxDetachTest, OtherPortKeepsDeliveringFrames) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);

  EXPECT_EQ(frames_from(kP), kFrames);
}

TEST_F(St30RxDetachTest, DetachOfOnePortLeavesTheOtherInItsGroup) {
  int leaves = ut_rxw_leaves(kP);

  ASSERT_EQ(update(source(kGroup, false, true)), 0);

  EXPECT_EQ(ut_rxw_leaves(kP) - leaves, 0) << "port P left and joined its group again";
}

TEST_F(St30RxDetachTest, AttachOfOnePortLeavesTheOtherInItsGroup) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  int leaves = ut_rxw_leaves(kP);

  ASSERT_EQ(update(source(kGroup)), 0);

  EXPECT_EQ(ut_rxw_leaves(kP) - leaves, 0) << "port P left and joined its group again";
}

/* a pkt that waits in the queue of P while R detaches still makes its frame */
TEST_F(St30RxDetachTest, DetachOfOnePortLosesNoPacketOfTheOther) {
  ut30_wire_send_pkt(ctx_, 0, kTs, kP, kGroup, kUdp);
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  for (int i = 1; i < ppf(); i++) {
    ut30_wire_send_pkt(ctx_, static_cast<uint16_t>(i), kTs + i * spp(), kP, kGroup, kUdp);
    ut30_wire_poll(ctx_);
  }

  EXPECT_EQ(frames_done(), 1);
}

TEST_F(St30RxDetachTest, DetachFreesTheQueueOfThePort) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);

  EXPECT_FALSE(ut_rxw_has_queue(kR));
}

TEST_F(St30RxDetachTest, DetachLeavesTheGroupOnce) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(update(source(kGroup, false, true)), 0);

  EXPECT_EQ(ut_rxw_members(kR), 0);
  EXPECT_EQ(ut_rxw_leaves(kR), 1);
  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
}

TEST_F(St30RxDetachTest, AllPortsDetachedDeliverNothing) {
  ASSERT_EQ(update(source(kGroup, true, true)), 0);

  EXPECT_EQ(frames_from(kP) + frames_from(kR), 0);
}

TEST_F(St30RxDetachTest, ReattachToTheSameSourceReceives) {
  ASSERT_EQ(update(source(kGroup, true, true)), 0);
  ASSERT_EQ(update(source(kGroup)), 0);

  EXPECT_EQ(frames_from(kR), kFrames);
}

TEST_F(St30RxDetachTest, ReattachToANewSourceReceives) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(update(source(kNewGroup)), 0);

  EXPECT_EQ(frames_from(kR, kNewGroup), kFrames);
}

/* no attached port keeps its source: the session takes the timeline of the new one */
TEST_F(St30RxDetachTest, NewSourceBehindOnEveryPortIsDeliveredAtOnce) {
  ASSERT_EQ(frames_from(kP), kFrames);
  ASSERT_EQ(update(source(kNewGroup)), 0);
  ts_ -= 1000 * ppf() * spp();

  EXPECT_EQ(frames_from(kP, kNewGroup), kFrames);
}

/* a detached port that keeps its address holds no timeline */
TEST_F(St30RxDetachTest, NewSourceBehindOnTheOnlyAttachedPortIsDeliveredAtOnce) {
  ASSERT_EQ(update(source(kGroup, true, false)), 0);
  ASSERT_EQ(frames_from(kR), kFrames);
  struct st_rx_source_info src = source(kGroup, true, false);
  memcpy(src.ip_addr[kR], kNewGroup, MTL_IP_ADDR_LEN);
  ASSERT_EQ(update(src), 0);
  ts_ -= 1000 * ppf() * spp();

  EXPECT_EQ(frames_from(kR, kNewGroup), kFrames);
}

/* the new source of a port starts the seq of the port: its jump is no loss */
TEST_F(St30RxDetachTest, NewSourceOfAPortIsChargedNoLoss) {
  ASSERT_EQ(frames_from(kP), kFrames);
  ASSERT_EQ(update(source(kNewGroup)), 0);
  seq_ += 1000;

  EXPECT_EQ(frames_from(kP, kNewGroup), kFrames);
  EXPECT_EQ(ut30_stat_port_lost(ctx_, kP), 0u);
}

/* the sender of the other port restarts on a clock 100 frames behind */
TEST_F(St30RxDetachTest, JumpBackOfTheOtherPortResumesAfterThreshold) {
  ASSERT_EQ(update(source(kGroup, true, false)), 0);
  ASSERT_EQ(frames_from(kR), kFrames);
  int before = frames_done();

  ts_ = kTs - 100 * ppf() * spp();
  for (int f = 1; f < ut30_redundant_error_threshold(); f++) {
    ut30_wire_send_frame(ctx_, seq_, ts_, kR, kGroup, kUdp);
    seq_ += ppf();
    ts_ += ppf() * spp();
  }
  ASSERT_EQ(frames_done(), before) << "a frame behind before the threshold";

  EXPECT_EQ(frames_from(kR), kFrames);
}

/* a new source of the port that stays detached starts no count of the other again */
TEST_F(St30RxDetachTest, NewSourceOfTheDetachedPortKeepsTheCountOfTheOther) {
  ASSERT_EQ(update(source(kGroup, true, false)), 0);
  ASSERT_EQ(frames_from(kR), kFrames);
  int before = frames_done();
  ts_ = kTs - 100 * ppf() * spp();
  for (int f = 1; f < ut30_redundant_error_threshold(); f++) {
    ut30_wire_send_frame(ctx_, seq_, ts_, kR, kGroup, kUdp);
    seq_ += ppf();
    ts_ += ppf() * spp();
  }
  struct st_rx_source_info src = source(kGroup, true, false);
  memcpy(src.ip_addr[kP], kNewGroup, MTL_IP_ADDR_LEN);

  ASSERT_EQ(update(src), 0);

  ASSERT_EQ(frames_done(), before) << "a frame behind before the threshold";
  EXPECT_EQ(frames_from(kR), kFrames);
}

/* R lags P by three frames, behind the floor, for more frames than the threshold; when
 * P is detached, R takes over at the first frame P did not deliver */
TEST_F(St30RxDetachTest, DetachOfTheLeadingLegDeliversNoFrameTwice) {
  auto send = [this](uint32_t f, enum mtl_session_port port) {
    ut30_wire_send_frame(ctx_, static_cast<uint16_t>(f * ppf()), kTs + f * ppf() * spp(),
                         port, kGroup, kUdp);
  };
  for (uint32_t f = 0; f < 30; f++) {
    send(f, kP);
    if (f >= 3) send(f - 3, kR);
  }
  ASSERT_EQ(frames_done(), 30);
  ASSERT_EQ(update(source(kGroup, true, false)), 0);

  for (uint32_t f = 30; f < 40; f++) send(f - 3, kR);

  EXPECT_EQ(frames_done(), 37) << "frames of R that P delivered, a second time";
}

/* R lags two frames, so its guard count is at the threshold; P is detached with frame 30
 * half received on it: R completes it, then each frame once in order */
TEST_F(St30RxDetachTest, DetachOfTheLeadingLegInAFrameDeliversEachFrameOnceInOrder) {
  auto ts_of = [this](uint32_t f) { return kTs + f * ppf() * spp(); };
  auto send = [&](uint32_t f, enum mtl_session_port port) {
    ut30_wire_send_frame(ctx_, static_cast<uint16_t>(f * ppf()), ts_of(f), port, kGroup,
                         kUdp);
  };
  for (uint32_t f = 0; f < 30; f++) {
    send(f, kP);
    if (f >= 2) send(f - 2, kR);
  }
  for (int i = 0; i < ppf() / 2; i++) {
    ut30_wire_send_pkt(ctx_, static_cast<uint16_t>(30 * ppf() + i), ts_of(30) + i * spp(),
                       kP, kGroup, kUdp);
    ut30_wire_poll(ctx_);
  }
  ASSERT_EQ(update(source(kGroup, true, false)), 0);

  for (uint32_t f = 30; f < 36; f++) send(f - 2, kR);

  ASSERT_EQ(ut30_frame_log_count(ctx_), 34) << "frames 30 to 33 from R";
  for (int i = 30; i < 34; i++) {
    EXPECT_EQ(ut30_frame_log_ts(ctx_, i), ts_of(i)) << "frame " << i;
    EXPECT_EQ(ut30_frame_log_status(ctx_, i), ST_FRAME_STATUS_COMPLETE) << "frame " << i;
  }
}

TEST_F(St30RxDetachTest, RepeatedDetachAndAttachLeakNothing) {
  for (int i = 0; i < kCycles; i++) {
    ASSERT_EQ(update(source(kGroup, true, i % 2)), 0);
    ASSERT_EQ(update(source(kGroup)), 0);
  }

  EXPECT_EQ(ut_rxw_queues_out(), 2);
  EXPECT_EQ(ut_rxw_members(kP), 1);
  EXPECT_EQ(ut_rxw_members(kR), 1);
  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
}

TEST_F(St30RxDetachTest, AddressOfADetachedPortIsNotRead) {
  struct st_rx_source_info src = {};
  memcpy(src.ip_addr[kP], kUnicast[kP], MTL_IP_ADDR_LEN);
  memcpy(src.ip_addr[kR], kUnicast[kP], MTL_IP_ADDR_LEN);
  src.detach[kR] = true;

  EXPECT_EQ(update(src), 0);
  memset(src.ip_addr[kR], 0, MTL_IP_ADDR_LEN);
  EXPECT_EQ(update(src), 0);
}

TEST_F(St30RxDetachTest, QueueMetaOfADetachedPortIsZero) {
  struct st_queue_meta meta = {};
  ASSERT_EQ(ut30_queue_meta(ctx_, &meta), 0);
  ASSERT_NE(meta.queue_id[kR], 0) << "the wire's queue ids start at 1";

  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  ASSERT_EQ(ut30_queue_meta(ctx_, &meta), 0);

  EXPECT_EQ(meta.queue_id[kR], 0);
}

/* the session did not join the group of an update whose queue setup failed */
TEST_F(St30RxDetachTest, FailedUpdateThenDetachLeavesNoGroupItDidNotJoin) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(source(kNewGroup)), 0);
  ut_rxw_fail_get(false);

  ASSERT_EQ(update(source(kGroup, true, true)), 0);

  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
  EXPECT_EQ(ut_rxw_queues_out(), 0);
}

class St30RxSinglePortDetachTest : public St30RxDetachTest {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut30_init(), 0);
    ctx_ = ut30_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(update(source(kGroup)), 0);
  }
};

TEST_F(St30RxSinglePortDetachTest, DetachOfTheOnlyPortThenAttachReceives) {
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

/* RTP-level: the session hands each pkt to the app, and its guard counts pkts */
class St30RxDetachRtpTest : public St30RxDetachTest {
 protected:
  void SetUp() override {
    St30RxBaseTest::SetUp();
    ut30_ctx_enable_rtp(ctx_);
    ASSERT_EQ(update(source(kGroup)), 0);
  }
  /* n pkts of port from ts_ */
  void send_pkts(enum mtl_session_port port, int n) {
    for (int i = 0; i < n; i++, seq_++, ts_ += spp()) {
      ut30_wire_send_pkt(ctx_, seq_, ts_, port, kGroup, kUdp);
      ut30_wire_poll(ctx_);
    }
  }
};

/* the sender of the other port restarts on a clock behind */
TEST_F(St30RxDetachRtpTest, JumpBackOfTheOtherPortResumesAfterThreshold) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  send_pkts(kP, ppf());
  ASSERT_EQ(received(), static_cast<uint64_t>(ppf()));

  ts_ = kTs - 100 * ppf() * spp();
  send_pkts(kP, ut30_redundant_error_threshold() - 1);
  ASSERT_EQ(received(), static_cast<uint64_t>(ppf()))
      << "a pkt behind before the threshold";

  send_pkts(kP, ppf());
  EXPECT_EQ(received(), static_cast<uint64_t>(2 * ppf()));
}

/* A 2022-7 session whose R leg lags P by two frames, so each pkt of R is behind the
 * frame P delivered last and is dropped as redundant. A frame of R that P delivered
 * must not be delivered again after an update. */
class St30RxLaggingLegTest : public St30RxDetachTest {
 protected:
  void send(uint32_t f, enum mtl_session_port port) {
    ut30_wire_send_frame(ctx_, static_cast<uint16_t>(f * ppf()), kTs + f * ppf() * spp(),
                         port, kGroup, kUdp);
  }
  /* frame f of P and frame f - 2 of R; with a P leg, R first when r_first */
  void frame(uint32_t f, bool r_first, bool p = true) {
    if (r_first && f >= 2) send(f - 2, kR);
    if (p) send(f, kP);
    if (!r_first && f >= 2) send(f - 2, kR);
  }
  uint64_t max_ts(int from, int to) {
    uint64_t m = 0;
    for (int i = from; i < to; i++) m = std::max(m, ut30_frame_log_ts(ctx_, i));
    return m;
  }
  /* the frames logged from `from` whose ts is not past `limit` */
  int replays(int from, uint64_t limit) {
    int n = 0;
    for (int i = from; i < ut30_frame_log_count(ctx_); i++)
      if (ut30_frame_log_ts(ctx_, i) <= limit) n++;
    return n;
  }
  void SetUp() override {
    St30RxDetachTest::SetUp();
    for (; f_ < 10; f_++) frame(f_, false);
    ASSERT_EQ(ut30_frame_log_count(ctx_), 10);
    before_ = ut30_frame_log_count(ctx_);
    max_before_ = max_ts(0, before_);
  }
  uint32_t f_ = 0;
  int before_ = 0;
  uint64_t max_before_ = 0;
};

/* as an IS-05 activation with the parameters the receiver has */
TEST_F(St30RxLaggingLegTest, UpdateThatChangesNoPortReplaysNoFrame) {
  ASSERT_EQ(update(source(kGroup)), 0);
  for (; f_ < 20; f_++) frame(f_, true);

  EXPECT_EQ(replays(before_, max_before_), 0) << "a frame of R that P delivered";
  EXPECT_EQ(ut30_frame_log_count(ctx_) - before_, 10);
}

TEST_F(St30RxLaggingLegTest, DetachOfTheLeadingLegReplaysNoFrame) {
  ASSERT_EQ(update(source(kGroup, true, false)), 0);
  for (; f_ < 20; f_++) frame(f_, true, false);

  EXPECT_EQ(replays(before_, max_before_), 0) << "a frame of R that P delivered";
  EXPECT_EQ(ut30_frame_log_count(ctx_) - before_, 8) << "R from frame 10";
}

TEST_F(St30RxLaggingLegTest, ReattachOfTheLaggingLegReplaysNoFrame) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  for (; f_ < 15; f_++) frame(f_, false);
  ASSERT_EQ(update(source(kGroup)), 0);
  int before = ut30_frame_log_count(ctx_);
  uint64_t max_before = max_ts(0, before);
  for (; f_ < 25; f_++) frame(f_, true);

  EXPECT_EQ(replays(before, max_before), 0) << "a frame of R that P delivered";
  EXPECT_EQ(ut30_frame_log_count(ctx_) - before, 10);
}

/* one call swaps the legs: R, detached while P delivered, is attached as P is detached */
TEST_F(St30RxLaggingLegTest, SwapOfTheLegsInOneCallReplaysNoFrame) {
  ASSERT_EQ(update(source(kGroup, false, true)), 0);
  for (; f_ < 15; f_++) frame(f_, false);
  int before = ut30_frame_log_count(ctx_);
  uint64_t max_before = max_ts(0, before);
  ASSERT_EQ(update(source(kGroup, true, false)), 0);
  for (; f_ < 25; f_++) frame(f_, true, false);

  EXPECT_EQ(replays(before, max_before), 0) << "a frame of R that P delivered";
  EXPECT_EQ(ut30_frame_log_count(ctx_) - before, 8) << "R from frame 15";
}
