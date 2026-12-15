/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * Timestamp-only redundancy filter:
 * normal redundancy, single-port baseline, same-vs-new timestamp acceptance,
 * burst switchover, threshold bypass and same-port duplicates.
 *
 * Build: meson setup build_unit -Denable_unit_tests=true && ninja -C build_unit
 * Run:   ./build_unit/tests/unit/UnitTest --gtest_filter='St30RxRedundancyTest.*'
 */

#include <gtest/gtest.h>

#include "session/st30/st30_rx_test_base.h"

class St30RxRedundancyTest : public St30RxBaseTest {};

/* Same packets on both ports. ST30 filters by timestamp: R's packets
 * have timestamps not strictly greater than P's, so all are filtered.
 * feed_burst auto-increments ts per packet (real ST30 behavior). */
TEST_F(St30RxRedundancyTest, NormalRedundancy) {
  feed_burst(0, 4, 1000, MTL_SESSION_PORT_P);
  feed_burst(0, 4, 1000, MTL_SESSION_PORT_R);

  feed_burst(4, 4, 2000, MTL_SESSION_PORT_P);
  feed_burst(4, 4, 2000, MTL_SESSION_PORT_R);

  EXPECT_EQ(unrecovered(), 0u);
  EXPECT_EQ(redundant(), 8u);
  EXPECT_EQ(received(), 8u);
}

/* Redundancy via positional dedup: R's packets land on slots already filled by
 * P (same frame base), so each is counted redundant and returns accepted (0).
 * The timestamps are not strictly greater, but positional placement dedups. */
TEST_F(St30RxRedundancyTest, TimestampOnlyFilter) {
  feed_burst(0, 4, 1000, MTL_SESSION_PORT_P);

  uint32_t s = spp();
  for (int i = 0; i < 4; i++) {
    int rc = feed(4 + i, 1000 + (uint32_t)i * s, MTL_SESSION_PORT_R);
    EXPECT_EQ(rc, 0) << "seq " << (4 + i) << " deduped on a filled slot";
  }

  EXPECT_EQ(redundant(), 4u);
  EXPECT_EQ(received(), 4u);
}

/* New timestamp always accepted even if seq goes backward.
 * R has lower seq_ids but strictly newer timestamps, so packets are accepted.
 * A source switch with new timestamps must not produce phantom unrecovered. */
TEST_F(St30RxRedundancyTest, NewTimestampAlwaysAccepted) {
  feed_burst(10, 4, 2000, MTL_SESSION_PORT_P);
  feed_burst(0, 4, 3000, MTL_SESSION_PORT_R);

  EXPECT_EQ(redundant(), 0u);
  EXPECT_EQ(received(), 8u);
  /* Session seq after P = 13. R brings seq 0. The seq gap wraps to 65522
   * via uint16_t arithmetic. This is phantom loss from source switch,
   * not real packet loss. */
  EXPECT_EQ(unrecovered(), 0u)
      << "Source switch with new timestamp should not produce phantom unrecovered";
}

/* Same timestamp, different seq on second port: R lands on the slot P already
 * filled, so it is deduped and counted redundant. */
TEST_F(St30RxRedundancyTest, SameTimestampDiffSeqFiltered) {
  feed(5, 1000, MTL_SESSION_PORT_P);

  int rc = feed(6, 1000, MTL_SESSION_PORT_R);
  EXPECT_EQ(rc, 0) << "same slot deduped";
  EXPECT_EQ(redundant(), 1u);
}

/* Burst switchover for audio: R has newer timestamps and is processed
 * first, then P arrives with old timestamps. P's late arrivals have
 * stale timestamps and must be filtered. */
TEST_F(St30RxRedundancyTest, BurstSwitchoverAudio) {
  /* establish history */
  feed_burst(0, 4, 1000, MTL_SESSION_PORT_P);

  /* port 1 arrives first with NEW timestamps */
  feed_burst(6, 4, 2000, MTL_SESSION_PORT_R);

  /* port 0 late arrivals with OLD timestamps */
  feed(4, 1004, MTL_SESSION_PORT_P);
  feed(5, 1005, MTL_SESSION_PORT_P);

  /* both late packets should be filtered (old timestamp < 2003) */
  EXPECT_EQ(redundant(), 2u);
  /* the 4 packets from port 1 advance seq from 3 to 6 — gap of 2 */
  EXPECT_EQ(unrecovered(), 2u);
}

/* Multiple packets with the same timestamp on the same port. Only the
 * first fills the slot; subsequent ones are deduped as redundant. */
TEST_F(St30RxRedundancyTest, SameTimestampFiltered) {
  feed(0, 1000, MTL_SESSION_PORT_P);
  /* same ts again — deduped */
  int rc = feed(1, 1000, MTL_SESSION_PORT_P);
  EXPECT_EQ(rc, 0) << "same slot deduped";
  /* a third one too */
  rc = feed(5, 1000, MTL_SESSION_PORT_P);
  EXPECT_EQ(rc, 0) << "same slot deduped";
  EXPECT_EQ(redundant(), 2u);
  EXPECT_EQ(received(), 1u);
}

/* Redundancy error threshold bypass: old-timestamp packets of 21 frames on
 * both ports should force-accept once both reach threshold=20, a frame each. */
TEST_F(St30RxRedundancyTest, ThresholdBypass) {
  const uint32_t ticks = (uint32_t)ppf() * spp();
  /* establish state with a newer timestamp */
  feed_burst(0, 4, 100000, MTL_SESSION_PORT_P);
  /* also init port 1 with same timestamps so its error counter resets */
  feed_burst(0, 4, 100004, MTL_SESSION_PORT_R);

  uint64_t recv_before = received();

  /* send a packet of each of 21 old frames on BOTH ports, alternating */
  for (int i = 0; i < 21; i++) {
    feed(50 + i, 1000 + i * ticks, MTL_SESSION_PORT_P);
    feed(50 + i, 1000 + i * ticks, MTL_SESSION_PORT_R);
  }

  /* After both ports reach threshold (20), the 20th pair should be accepted.
   * Requires redundant_error_cnt to be incremented in the ST30 handler. */
  EXPECT_GT(received(), recv_before)
      << "After exceeding threshold on both ports, packets should be accepted";
}

/* The late packets of one frame, as many as a reorder at a frame boundary
 * brings, count once on each port and never open the guard. */
TEST_F(St30RxRedundancyTest, LatePktsOfOneFrameNeverOpenTheGuard) {
  const uint32_t ticks = (uint32_t)ppf() * spp();
  feed_burst(0, 4, 100000, MTL_SESSION_PORT_P);
  feed_burst(0, 4, 100000, MTL_SESSION_PORT_R);
  uint64_t recv_before = received();

  for (int i = 0; i < ppf(); i++) {
    feed(50 + i, 100000 - ticks + (uint32_t)i * spp(), MTL_SESSION_PORT_P);
    feed(50 + i, 100000 - ticks + (uint32_t)i * spp(), MTL_SESSION_PORT_R);
  }

  EXPECT_EQ(received(), recv_before) << "a late packet of the frame before was taken";
}

/* Interleaved ports with strictly newer timestamps spaced by one slot each.
 * Every packet lands on its own positional slot — all accepted. */
TEST_F(St30RxRedundancyTest, InterleavedPortsIncreasingTs) {
  uint32_t s = spp();
  feed(0, 1000 + 0u * s, MTL_SESSION_PORT_P);
  feed(1, 1000 + 1u * s, MTL_SESSION_PORT_R);
  feed(2, 1000 + 2u * s, MTL_SESSION_PORT_P);
  feed(3, 1000 + 3u * s, MTL_SESSION_PORT_R);
  feed(4, 1000 + 4u * s, MTL_SESSION_PORT_P);
  feed(5, 1000 + 5u * s, MTL_SESSION_PORT_R);

  EXPECT_EQ(unrecovered(), 0u);
  EXPECT_EQ(redundant(), 0u);
  EXPECT_EQ(received(), 6u);
}

/* ─────────────────────────────────────────────────────────────────────────
 * Per-port frame accounting (audio).
 *
 * ST30 credits exactly one port per completed frame: the port whose first
 * accepted packet of the new RTP timestamp allocated the frame buffer (see
 * `rx_audio_session_handle_frame_pkt` in
 * `lib/src/st2110/st_rx_audio_session.c`). Subsequent packets of the same
 * frame — whether on the same port or the other — never bump
 * `port[i].frames`. Redundant packets filtered by the timestamp check do
 * not even reach the credit branch.
 *
 * Invariant per session, while every frame arrives whole: port[P].frames +
 * port[R].frames == frames_received.
 * ───────────────────────────────────────────────────────────────────────── */

/* P delivers all frames; R is silent. P is credited once per frame. */
TEST_F(St30RxRedundancyTest, PerPortFramesPrimaryOnly) {
  uint32_t t = (uint32_t)ppf() * spp();
  feed_burst(0, ppf(), 1000, MTL_SESSION_PORT_P);
  feed_burst(ppf(), ppf(), 1000 + t, MTL_SESSION_PORT_P);
  feed_burst(2 * ppf(), ppf(), 1000 + 2 * t, MTL_SESSION_PORT_P);

  EXPECT_EQ(frames_done(), 3);
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_P), 3u);
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_R), 0u);
}

/* All frames originate on R; P is silent. R is credited once per frame. */
TEST_F(St30RxRedundancyTest, PerPortFramesSecondaryOnly) {
  uint32_t t = (uint32_t)ppf() * spp();
  feed_burst(0, ppf(), 1000, MTL_SESSION_PORT_R);
  feed_burst(ppf(), ppf(), 1000 + t, MTL_SESSION_PORT_R);

  EXPECT_EQ(frames_done(), 2);
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_P), 0u);
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_R), 2u);
}

/* P delivers a full frame, R delivers the same frame's pkts after. R's pkts
 * have stale timestamps and are filtered by the timestamp guard before the
 * frame-credit branch — R must NOT be credited. */
TEST_F(St30RxRedundancyTest, PerPortFramesPrimaryFirstSecondaryFiltered) {
  feed_burst(0, ppf(), 1000, MTL_SESSION_PORT_P);
  feed_burst(0, ppf(), 1000, MTL_SESSION_PORT_R); /* all stale → redundant */

  EXPECT_EQ(frames_done(), 1);
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_P), 1u);
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_R), 0u)
      << "R's pkts were filtered before reaching the credit branch";
  EXPECT_EQ(redundant(), static_cast<uint64_t>(ppf()));
}

/* Frame N arrives on P; the first packet of frame N+1 arrives on R first
 * (with a strictly newer ts). R wins the credit for frame N+1; P keeps the
 * credit for frame N. */
TEST_F(St30RxRedundancyTest, PerPortFramesAlternatingWinner) {
  uint32_t t = (uint32_t)ppf() * spp();
  uint32_t s = spp();
  /* frame 1: P starts and finishes */
  feed_burst(0, ppf(), 1000, MTL_SESSION_PORT_P);
  /* frame 2: R sends the first pkt (new ts) — wins the credit */
  feed(ppf(), 1000 + t, MTL_SESSION_PORT_R);
  /* finish frame 2 from R */
  for (int i = 1; i < ppf(); i++) {
    feed(ppf() + i, 1000 + t + (uint32_t)i * s, MTL_SESSION_PORT_R);
  }

  EXPECT_EQ(frames_done(), 2);
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_P), 1u) << "frame 1";
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_R), 1u) << "frame 2";
  EXPECT_EQ(port_frames(MTL_SESSION_PORT_P) + port_frames(MTL_SESSION_PORT_R),
            static_cast<uint64_t>(frames_done()))
      << "audio invariant: per-port frames sum equals frames_received";
}

/* Mid-stream cable disconnect: P delivers the first half of the stream while
 * R sends same-ts duplicates (filtered). P then dies; R continues alone with
 * fresh timestamps. The handover must be seamless — every unique packet
 * accepted exactly once, no phantom unrecovered. */
TEST_F(St30RxRedundancyTest, PortGoesSilentMidStreamPeerContinues) {
  uint32_t s = spp();
  for (int i = 0; i < 4; i++) feed(i, 1000 + (uint32_t)i * s, MTL_SESSION_PORT_P);
  for (int i = 0; i < 4; i++) feed(i, 1000 + (uint32_t)i * s, MTL_SESSION_PORT_R);
  /* P dies. R takes over with strictly newer timestamps. */
  for (int i = 4; i < 8; i++) feed(i, 1000 + (uint32_t)i * s, MTL_SESSION_PORT_R);

  EXPECT_EQ(received(), 8u);
  EXPECT_EQ(redundant(), 4u) << "R's first 4 pkts duplicated P's";
  EXPECT_EQ(unrecovered(), 0u);
}

/* Sustained alternating burst-switchover: 8 successive bursts alternate
 * between P and R, each burst using strictly newer timestamps. Pins that
 * recurring source switches do not leak phantom unrecovered, do not
 * accumulate redundant, and do not corrupt session_seq tracking. */
TEST_F(St30RxRedundancyTest, SustainedAlternatingBurstSwitchover) {
  uint32_t s = spp();
  uint32_t ts = 1000;
  uint16_t seq = 0;
  for (int g = 0; g < 8; g++) {
    enum mtl_session_port p = (g % 2 == 0) ? MTL_SESSION_PORT_P : MTL_SESSION_PORT_R;
    for (int i = 0; i < 4; i++) feed(seq + i, ts + (uint32_t)i * s, p);
    seq += 4;
    ts += 4u * s;
  }

  EXPECT_EQ(received(), 32u);
  EXPECT_EQ(redundant(), 0u);
  EXPECT_EQ(unrecovered(), 0u);
}
