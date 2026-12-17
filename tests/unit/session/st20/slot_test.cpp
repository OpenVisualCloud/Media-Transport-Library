/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * Slot management:
 * slot allocation/reuse, frame-gone path, threshold bypass for past timestamps,
 * incomplete-frame and frame-completion accounting.
 *
 * Build: meson setup build_unit -Denable_unit_tests=true && ninja -C build_unit
 * Run:   ./build_unit/tests/unit/UnitTest --gtest_filter='St20RxSlotTest.*'
 */

#include <gtest/gtest.h>

#include "session/st20/st20_rx_test_base.h"

class St20RxSlotTest : public St20RxBaseTest {};

/* Single port sends a complete 2-packet frame. Expects 1 frame received. */
TEST_F(St20RxSlotTest, SinglePortFullFrame) {
  feed_full(1000, MTL_SESSION_PORT_P);

  EXPECT_EQ(received(), 2u);
  EXPECT_EQ(redundant(), 0u);
  EXPECT_EQ(frames_received(), 1);
}

/* Two consecutive frames occupy two separate slots. Both delivered. */
TEST_F(St20RxSlotTest, TwoFramesTwoSlots) {
  feed_full(1000, MTL_SESSION_PORT_P);
  feed_full(2000, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 2);
  EXPECT_EQ(redundant(), 0u);
}

/* Three consecutive frames with 2 slots: slot 0 is reused for the third frame.
 * Frame 1 must be complete before the slot is recycled. */
TEST_F(St20RxSlotTest, SlotReuse) {
  feed_full(1000, MTL_SESSION_PORT_P);
  feed_full(2000, MTL_SESSION_PORT_P);
  feed_full(3000, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 3);
  EXPECT_EQ(redundant(), 0u);
}

/* After both slots hold newer timestamps, a packet with an older timestamp
 * is rejected because no slot can accept it. */
TEST_F(St20RxSlotTest, OldTimestampAfterSlotReuse) {
  feed_full(2000, MTL_SESSION_PORT_P);
  feed_full(3000, MTL_SESSION_PORT_P);

  uint64_t recv_before = received();
  feed(0, 1000, MTL_SESSION_PORT_P);

  EXPECT_EQ(received(), recv_before) << "Old-timestamp packet should be rejected";
}

/* Redundancy error threshold bypass for video. ST20 has two threshold paths:
 *  (a) rv_slots_in_past: old ts rejected when all slots are newer
 *  (b) frame-gone: slot && !slot->frame → redundant_error_cnt++
 * Path (b) increments the counter. After both ports exceed threshold=20,
 * path (a) lets the old-timestamp packet allocate a new slot. */
TEST_F(St20RxSlotTest, ThresholdBypassVideo) {
  /* Fill both slots with completed frames */
  feed_full(5000, MTL_SESSION_PORT_P);
  feed_full(6000, MTL_SESSION_PORT_P);
  EXPECT_EQ(frames_received(), 2);

  uint64_t recv_before = received();

  /* Send 21 old-timestamp packets for completed-frame timestamps.
   * These hit path (b): slot && !slot->frame, incrementing
   * redundant_error_cnt on each port. */
  for (int i = 0; i < 21; i++) {
    feed_seq(0, 50000 + i, 5000, MTL_SESSION_PORT_P);
    feed_seq(0, 60000 + i, 5000, MTL_SESSION_PORT_R);
  }

  /* Now send a truly old timestamp that hits path (a) in rv_slots_in_past.
   * With threshold exceeded, it should be accepted (new slot allocated). */
  feed_seq(0, 90000, 1000, MTL_SESSION_PORT_P);

  EXPECT_GT(received(), recv_before)
      << "After exceeding threshold on both ports, old-ts packet should be accepted";
}

/* Frame-gone path: complete a frame, then send same-ts packets.
 * The slot exists but its frame is NULL → counted as redundant. */
TEST_F(St20RxSlotTest, FrameGoneRedundant) {
  feed_full(1000, MTL_SESSION_PORT_P);
  EXPECT_EQ(frames_received(), 1);

  uint64_t red_before = redundant();
  feed(0, 1000, MTL_SESSION_PORT_R);

  EXPECT_GT(redundant(), red_before)
      << "Pkt for completed frame should be counted as redundant";
}

/* Incomplete frame evicted by slot reuse. Only pkt 0 of frame ts=1000
 * is sent, then two full frames fill both slots. The third frame forces
 * slot reuse, evicting the incomplete frame 1. */
TEST_F(St20RxSlotTest, IncompleteFrameOnSlotReuse) {
  /* partial frame 1 — only pkt 0 */
  feed(0, 1000, MTL_SESSION_PORT_P);

  /* full frame 2 → fills slot 1 */
  feed_full(2000, MTL_SESSION_PORT_P);

  /* full frame 3 → forces slot 0 reuse, evicts incomplete frame 1 */
  feed_full(3000, MTL_SESSION_PORT_P);

  /* frame 1 was notified as incomplete (dropped), frames 2 & 3 complete */
  EXPECT_EQ(frames_received(), 2) << "Only complete frames increment stat";
  EXPECT_GE(frames_incomplete(), 1u) << "Incomplete frame should be counted";
}

/* After completing a frame the bitmap is reset. A new frame reusing the
 * same slot must not get false duplicate rejections from a stale bitmap. */
TEST_F(St20RxSlotTest, FrameCompletionResetsBitmap) {
  /* Frame 1 and 2 fill both slots */
  feed_full(1000, MTL_SESSION_PORT_P);
  feed_full(2000, MTL_SESSION_PORT_P);

  /* Frame 3 reuses slot 0 (previously held frame 1) */
  feed_full(3000, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 3);
  EXPECT_EQ(redundant(), 0u) << "No false duplicates from stale bitmap";
}

/* Frame-gone path must not double-count as received. After completing a
 * frame, redundant packets for the same timestamp hit the frame-gone path
 * and must be counted as redundant ONLY, not also as received.
 * Invariant: received + redundant == total accepted packets. */
TEST_F(St20RxSlotTest, FrameGoneNoDoubleCount) {
  feed_full(1000, MTL_SESSION_PORT_P);
  EXPECT_EQ(frames_received(), 1);
  EXPECT_EQ(received(), 2u);

  /* Send duplicates for the completed frame */
  feed(0, 1000, MTL_SESSION_PORT_R);
  feed(1, 1000, MTL_SESSION_PORT_R);

  /* Received must NOT increase — these are redundant */
  EXPECT_EQ(received(), 2u) << "Frame-gone redundant packets must not increment received";
  EXPECT_EQ(redundant(), 2u);
  /* Invariant: received + redundant == total accepted packets */
  EXPECT_EQ(received() + redundant(), 4u);
}

/* Multiple frames delivered in sequence with zero redundant. */
TEST_F(St20RxSlotTest, MultipleFrameDelivery) {
  for (uint32_t ts = 1000; ts < 1010; ts++) {
    feed_full(ts, MTL_SESSION_PORT_P);
  }

  EXPECT_EQ(frames_received(), 10);
  EXPECT_EQ(redundant(), 0u);
}

/* Slot allocation across the 32-bit RTP timestamp wrap boundary.
 * Slot 0 holds ts near 0xFFFFFFF0, slot 1 holds ts near 0xFFFFFFFE.
 * A new packet with ts wrapping to 0x00000010 must be ranked as
 * "newer" by `mt_seq32_greater` and recycle the oldest slot, NOT be
 * rejected as "timestamp in the past". */
TEST_F(St20RxSlotTest, SlotTimestampWrapAroundAdvance) {
  feed_full(0xFFFFFFF0, MTL_SESSION_PORT_P);
  feed_full(0xFFFFFFFE, MTL_SESSION_PORT_P);

  uint64_t recv_before = received();
  int frames_before = frames_received();
  feed_full(0x00000010, MTL_SESSION_PORT_P); /* wraps over UINT32_MAX */

  EXPECT_EQ(received() - recv_before, 2u)
      << "wrapped timestamp must allocate a new slot, not be dropped as past";
  EXPECT_EQ(frames_received() - frames_before, 1) << "the wrapped frame must complete";
}

namespace {
constexpr uint32_t kTicks = 3003; /* a frame at 29.97 fps */
}  // namespace

/* 2022-7: R lags P by more than the two slots, so every R packet is in the past. R alone
 * past the threshold must not open a slot while P is live. */
TEST_F(St20RxSlotTest, LaggingRedundantPortStaysInThePast) {
  const int lag = 3, frames = 2 * ut20_redundant_error_threshold();
  for (int f = 0; f < frames; f++) {
    feed_full(1000 + f * kTicks, MTL_SESSION_PORT_P);
    if (f >= lag) feed_full(1000 + (f - lag) * kTicks, MTL_SESSION_PORT_R);
  }

  EXPECT_EQ(frames_received(), frames);
  EXPECT_EQ(no_slot(), (uint64_t)(frames - lag) * pkts_per_frame())
      << "no R packet may get a slot";
}

/* 2022-7: both senders restart 9 s behind, R a few frames after P. The slot opens on the
 * frame where R, the later port, reaches the threshold. */
TEST_F(St20RxSlotTest, BothPortsRestartBehindOpenOnceBothReachTheThreshold) {
  const int r_late = 5, frames = 2 * ut20_redundant_error_threshold();
  for (int f = 0; f < 2; f++) {
    feed_full(900000 + f * kTicks, MTL_SESSION_PORT_P);
    feed_full(900000 + f * kTicks, MTL_SESSION_PORT_R);
  }
  for (int f = 0; f < frames; f++) {
    for (int i = 0; i < pkts_per_frame(); i++) {
      feed(i, 90000 + f * kTicks, MTL_SESSION_PORT_P);
      if (f >= r_late) feed(i, 90000 + f * kTicks, MTL_SESSION_PORT_R);
    }
  }

  const int first_open = r_late + ut20_redundant_error_threshold() - 1;
  EXPECT_EQ(frames_received(), 2 + frames - first_open);
}

/* 2022-7, a frame of more packets than the redundant error threshold */
class St20RxSlotRedundantWideTest : public St20RxSlotTest {
 protected:
  int pkts_per_frame() const override {
    return 32;
  }
};

/* R lags P by more than the two slots while the app holds every frame, so each P frame
 * without a buffer sends more redundant packets than the threshold. R must still never
 * get a slot. */
TEST_F(St20RxSlotRedundantWideTest, StarvedPrimaryKeepsTheLaggingPortInThePast) {
  const int lag = 3, frames = 2 * ut20_redundant_error_threshold(), after = 10;
  ASSERT_GT(pkts_per_frame() - 1, ut20_redundant_error_threshold());
  int f = 0;
  auto feed_frames = [&](int n) {
    for (const int end = f + n; f < end; f++) {
      feed_full(1000 + f * kTicks, MTL_SESSION_PORT_P);
      if (f >= lag) feed_full(1000 + (f - lag) * kTicks, MTL_SESSION_PORT_R);
    }
  };
  feed_frames(frames);
  ut20_set_hold_frames(ctx_, true);
  feed_frames(frames);
  ut20_set_hold_frames(ctx_, false);
  const int before = frames_received();
  feed_frames(after);

  EXPECT_EQ(frames_received() - before, after) << "P's frames only, each once";
}

/* single port, a frame of more packets than the redundant error threshold */
class St20RxSlotSinglePortTest : public St20RxSlotTest {
 protected:
  int num_port() const override {
    return 1;
  }
  int pkts_per_frame() const override {
    return 32;
  }
};

/* A sender that restarts 9 s of media time behind is in the past until its clock
 * catches up. The frame that reaches the threshold must open the slot. */
TEST_F(St20RxSlotSinglePortTest, BackwardRestartAcceptedAfterThreshold) {
  const int t = ut20_redundant_error_threshold(), frames = 2 * t;
  feed_full(900000, MTL_SESSION_PORT_P);
  for (int f = 0; f < frames; f++) feed_full(90000 + f * kTicks, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 1 + frames - (t - 1));
}

/* The old clock is just past the 32-bit wrap and the restart just below it, so it is
 * behind across the wrap. */
TEST_F(St20RxSlotSinglePortTest, BackwardRestartAcrossTheRtpWrapAccepted) {
  const int t = ut20_redundant_error_threshold(), frames = 2 * t;
  feed_full(1000, MTL_SESSION_PORT_P);
  for (int f = 0; f < frames; f++)
    feed_full(0u - (uint32_t)(frames - f) * kTicks, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 1 + frames - (t - 1));
}

/* The tail of a frame that comes after the next frame began is in the past. A burst of
 * it longer than the threshold must not evict the new frame. */
TEST_F(St20RxSlotSinglePortTest, LateTailBurstKeepsTheNewFrame) {
  const int late = ut20_redundant_error_threshold() + 2, head = pkts_per_frame() - late;
  ASSERT_GT(head, 0);
  for (int i = 0; i < head; i++) feed(i, 1000, MTL_SESSION_PORT_P);
  feed(0, 1000 + kTicks, MTL_SESSION_PORT_P);
  for (int i = head; i < pkts_per_frame(); i++) feed(i, 1000, MTL_SESSION_PORT_P);
  for (int i = 1; i < pkts_per_frame(); i++) feed(i, 1000 + kTicks, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 1);
  EXPECT_EQ(no_slot(), (uint64_t)late);
}

namespace {
/* the deliveries since the log was enabled whose frame the app got before */
int deliveries_twice(const ut20_test_ctx* ctx) {
  int twice = 0;
  for (int i = 0; i < ut20_delivery_count(ctx); i++)
    for (int j = 0; j < i; j++)
      if (ut20_delivery_get(ctx, j)->rtp_timestamp ==
          ut20_delivery_get(ctx, i)->rtp_timestamp) {
        twice++;
        break;
      }
  return twice;
}
}  // namespace

/* 2022-7: R alone holds both slots, then P begins `lead` frames ahead, as a P link that
 * comes up or a P sender that starts late: frame f + lead on P, then frame f on R */
class St20RxSlotLeadingPortTest : public St20RxSlotTest {
 protected:
  void SetUp() override {
    St20RxSlotTest::SetUp();
    for (uint32_t f = 0; f < 10; f++) feed_full(ts(f), MTL_SESSION_PORT_R);
    ut20_ctx_enable_delivery_log(ctx_);
  }
  static uint32_t ts(uint32_t f) {
    return 1000 + f * kTicks;
  }
  void frames(uint32_t lead) {
    for (uint32_t f = 10; f < 20; f++) {
      feed_full(ts(f + lead), MTL_SESSION_PORT_P);
      feed_full(ts(f), MTL_SESSION_PORT_R);
    }
  }
};

TEST_F(St20RxSlotLeadingPortTest, PortThatBeginsAFrameAheadDeliversNoFrameTwice) {
  frames(1);

  EXPECT_EQ(deliveries_twice(ctx_), 0);
  EXPECT_EQ(ut20_delivery_count(ctx_), 11) << "frames 10 to 20";
}

TEST_F(St20RxSlotLeadingPortTest, PortThatBeginsTwoFramesAheadDeliversNoFrameTwice) {
  frames(2);

  EXPECT_EQ(deliveries_twice(ctx_), 0);
  EXPECT_EQ(ut20_delivery_count(ctx_), 11) << "frames 10 and 12 to 21, 11 behind both";
}

/* P a frame and a half ahead, a pkt of each port in turn */
TEST_F(St20RxSlotLeadingPortTest, PortThatBeginsInterleavedDeliversNoFrameTwice) {
  const int n = pkts_per_frame(), h = n / 2;
  for (uint32_t f = 10; f < 20; f++) {
    for (int i = 0; i < n; i++) {
      if (i < h)
        feed(i + h, ts(f + 1), MTL_SESSION_PORT_P);
      else
        feed(i - h, ts(f + 2), MTL_SESSION_PORT_P);
      feed(i, ts(f), MTL_SESSION_PORT_R);
    }
  }

  EXPECT_EQ(deliveries_twice(ctx_), 0);
}

/* 2022-7: both senders restart behind. The slots of the old clock go with it, so the late
 * twin on R of a pkt that P lost still completes its frame on the new clock */
TEST_F(St20RxSlotTest, RestartBehindKeepsBothSlotsForTheNewClock) {
  const int t = ut20_redundant_error_threshold();
  for (int f = 0; f < 2; f++) {
    feed_full(900000 + f * kTicks, MTL_SESSION_PORT_P);
    feed_full(900000 + f * kTicks, MTL_SESSION_PORT_R);
  }
  for (int f = 0; f < t; f++) {
    feed_full(90000 + f * kTicks, MTL_SESSION_PORT_P);
    feed_full(90000 + f * kTicks, MTL_SESSION_PORT_R);
  }
  ASSERT_EQ(frames_received(), 3) << "the frame that reaches the threshold opens";
  const int before = frames_received(), frames = 5;
  for (int f = t; f < t + frames; f++) {
    feed(0, 90000 + f * kTicks, MTL_SESSION_PORT_P);
    feed(0, 90000 + (f + 1) * kTicks, MTL_SESSION_PORT_P);
    feed(1, 90000 + f * kTicks, MTL_SESSION_PORT_R);
  }

  EXPECT_EQ(frames_received() - before, frames);
}
