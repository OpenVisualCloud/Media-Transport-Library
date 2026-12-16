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

#include <string>

#include "session/st20/st20_rx_test_base.h"
#include "session/stderr_capture.h"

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

/* 2022-7 at 59.94 fps, whose frames are 1501 and 1502 ticks apart: both senders restart
 * 9 s behind, and on each port a frame's last packet comes after the next frame's first.
 * That late tail is neither a new frame nor a restart further back, so the slot still
 * opens on the frame that reaches the threshold. */
TEST_F(St20RxSlotTest, RestartBehindWithLateTailsOpensAfterTheThreshold) {
  const int t = ut20_redundant_error_threshold(), frames = 2 * t;
  auto ts = [](uint32_t start, int f) { return start + (uint32_t)f * 3003 / 2; };
  ASSERT_EQ(ut20_ctx_set_fps(ctx_, ST_FPS_P59_94), 0);
  for (int f = 0; f < 2; f++) {
    feed_full(ts(900000, f), MTL_SESSION_PORT_P);
    feed_full(ts(900000, f), MTL_SESSION_PORT_R);
  }
  for (int f = 0; f <= frames; f++) {
    for (auto port : {MTL_SESSION_PORT_P, MTL_SESSION_PORT_R}) {
      if (f < frames) feed(0, ts(90000, f), port);
      if (f > 0) feed(1, ts(90000, f - 1), port);
    }
  }

  EXPECT_EQ(frames_received(), 2 + frames - (t - 1));
}

/* 2022-7 while the app holds every frame, so the slot that the restart opens gets no
 * buffer. Opening it zeroes the count of the port that opened it all the same: a late
 * tail of the frame before stays in the past, and the restart is reported once. */
TEST_F(St20RxSlotTest, RestartWithNoBufferIsReportedOnce) {
  const int t = ut20_redundant_error_threshold();
  const std::string line = "stream restarted behind";
  ut20_set_hold_frames(ctx_, true);
  for (int f = 0; f < t; f++) {
    feed_full(900000 + f * kTicks, MTL_SESSION_PORT_P);
    feed_full(900000 + f * kTicks, MTL_SESSION_PORT_R);
  }
  const std::string log = ut_session::capture_stderr([&] {
    for (int f = 0; f < t; f++) {
      feed_full(90000 + f * kTicks, MTL_SESSION_PORT_P);
      feed(0, 90000 + f * kTicks, MTL_SESSION_PORT_R);
      if (f == t - 1) feed(1, 90000 + (f - 1) * kTicks, MTL_SESSION_PORT_R);
      feed(1, 90000 + f * kTicks, MTL_SESSION_PORT_R);
    }
  });
  int reports = 0;
  for (size_t at = log.find(line); at != std::string::npos; at = log.find(line, at + 1))
    reports++;

  EXPECT_EQ(reports, 1) << log;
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

/* As above, and with each frame P also sends a late packet of a frame behind both slots.
 * P's frames are ahead of the slots, so P stays live: R must not get a slot, not even
 * with the first packet once the app frees its frames. */
TEST_F(St20RxSlotRedundantWideTest, StarvedPrimaryWithLatePacketsKeepsTheLaggingPortOut) {
  const int lag = 3, frames = 2 * ut20_redundant_error_threshold();
  int f = 0;
  auto feed_frames = [&](int n, bool late) {
    for (const int end = f + n; f < end; f++) {
      feed_full(1000 + f * kTicks, MTL_SESSION_PORT_P);
      if (late) feed(0, 1000 + (f - lag) * kTicks, MTL_SESSION_PORT_P);
      if (f >= lag) feed_full(1000 + (f - lag) * kTicks, MTL_SESSION_PORT_R);
    }
  };
  feed_frames(frames, false);
  ut20_set_hold_frames(ctx_, true);
  feed_frames(frames, true);
  ut20_set_hold_frames(ctx_, false);
  const int before = frames_received();
  feed_full(1000 + (f - lag) * kTicks, MTL_SESSION_PORT_R);

  EXPECT_EQ(frames_received(), before) << "R's frame, " << lag << " behind P, got a slot";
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

/* A sender that restarts behind again, further back, before the slot opened starts the
 * count again: the frame of the second restart that reaches the threshold opens it. */
TEST_F(St20RxSlotSinglePortTest, SecondRestartFurtherBehindCountsAgain) {
  const int t = ut20_redundant_error_threshold(), first = t / 2, frames = 2 * t;
  feed_full(900000, MTL_SESSION_PORT_P);
  for (int f = 0; f < first; f++) feed_full(90000 + f * kTicks, MTL_SESSION_PORT_P);
  for (int f = 0; f < frames; f++) feed_full(9000 + f * kTicks, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 1 + frames - (t - 1));
}

/* Opening the slot for a restart zeroes that port's count, so a late tail of the frame
 * before it is in the past again and must not open a second slot over it. */
TEST_F(St20RxSlotSinglePortTest, LateTailAfterTheRestartOpenStaysInThePast) {
  const int t = ut20_redundant_error_threshold(), frames = 2 * t;
  feed_full(900000, MTL_SESSION_PORT_P);
  for (int f = 0; f < frames; f++) {
    feed(0, 90000 + f * kTicks, MTL_SESSION_PORT_P);
    if (f == t - 1)
      feed(pkts_per_frame() - 1, 90000 + (f - 1) * kTicks, MTL_SESSION_PORT_P);
    for (int i = 1; i < pkts_per_frame(); i++)
      feed(i, 90000 + f * kTicks, MTL_SESSION_PORT_P);
  }

  EXPECT_EQ(frames_received(), 1 + frames - (t - 1));
  EXPECT_EQ(no_slot(), (uint64_t)(t - 1) * pkts_per_frame() + 1);
}

/* A restart to RTP timestamp 0 counts its first frame like any other. */
TEST_F(St20RxSlotSinglePortTest, BackwardRestartToTimestampZeroAcceptedAfterThreshold) {
  const int t = ut20_redundant_error_threshold(), frames = 2 * t;
  feed_full(900000, MTL_SESSION_PORT_P);
  for (int f = 0; f < frames; f++) feed_full((uint32_t)f * kTicks, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 1 + frames - (t - 1));
}

/* The tails of two frames that come, interleaved, after a newer frame began are in the
 * past. Each counts as one frame however their packets alternate, so more alternating
 * packets than the threshold must not evict the new frame. */
TEST_F(St20RxSlotSinglePortTest, InterleavedLateTailsKeepTheNewFrame) {
  const int late = ut20_redundant_error_threshold() / 2 + 1,
            head = pkts_per_frame() - late;
  const uint32_t a = 1000, b = a + kTicks, c = b + kTicks;
  ASSERT_GT(head, 0);
  for (int i = 0; i < head; i++) feed(i, a, MTL_SESSION_PORT_P);
  for (int i = 0; i < head; i++) feed(i, b, MTL_SESSION_PORT_P);
  feed(0, c, MTL_SESSION_PORT_P);
  for (int i = head; i < pkts_per_frame(); i++) {
    feed(i, a, MTL_SESSION_PORT_P);
    feed(i, b, MTL_SESSION_PORT_P);
  }
  for (int i = 1; i < pkts_per_frame(); i++) feed(i, c, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_received(), 1);
  EXPECT_EQ(no_slot(), (uint64_t)(2 * late));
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
