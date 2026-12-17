/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * RTP-level RX (ST30_TYPE_RTP_LEVEL): seq and timestamp wrap accounting of
 * rx_audio_session_handle_rtp_pkt(), reached through the production dispatcher.
 *
 * Build: meson setup build_unit -Denable_unit_tests=true && ninja -C build_unit
 * Run:   ./build_unit/tests/unit/UnitTest --gtest_filter='St30RxRtpLevelTest.*'
 */

#include <gtest/gtest.h>

#include "session/st30/st30_rx_test_base.h"

/* RTP level: each accepted packet goes to the app's ring and needs a newer timestamp. */
class St30RxRtpLevelTest : public St30RxBaseTest {
 protected:
  void SetUp() override {
    St30RxBaseTest::SetUp();
    ASSERT_EQ(ut30_ctx_enable_rtp(ctx_), 0);
  }

  void feed(uint16_t seq, uint32_t ts, enum mtl_session_port port) {
    ut30_feed_pkt_via_wrapper(ctx_, seq, ts, port, 0, 0, ut30_pkt_len(ctx_));
  }
  /* the base's feed_burst() would drive the frame-level handler */
  void feed_burst(uint16_t, int, uint32_t, enum mtl_session_port) = delete;
};

TEST_F(St30RxRtpLevelTest, SeqWrapNotCountedAsReorder) {
  feed(65534, 1000, MTL_SESSION_PORT_P);
  feed(65535, 1001, MTL_SESSION_PORT_P);
  feed(0, 1002, MTL_SESSION_PORT_P);
  feed(1, 1003, MTL_SESSION_PORT_P);

  EXPECT_EQ(port_reordered(MTL_SESSION_PORT_P), 0u);
  EXPECT_EQ(port_ooo(MTL_SESSION_PORT_P), 0u);
  EXPECT_EQ(unrecovered(), 0u);
}

/* Seq 65535 is a seq, not the -1 of a port or session with no packet yet. */
TEST_F(St30RxRtpLevelTest, GapAfterSeq65535Counted) {
  feed(65534, 1000, MTL_SESSION_PORT_P);
  feed(65535, 1001, MTL_SESSION_PORT_P);
  feed(2, 1002, MTL_SESSION_PORT_P);

  EXPECT_EQ(port_ooo(MTL_SESSION_PORT_P), 2u);
  EXPECT_EQ(unrecovered(), 2u);
}

TEST_F(St30RxRtpLevelTest, DuplicateSamePortAtSeqWrap) {
  feed(65534, 1000, MTL_SESSION_PORT_P);
  feed(65535, 1001, MTL_SESSION_PORT_P);
  feed(65535, 1001, MTL_SESSION_PORT_P);

  EXPECT_EQ(port_duplicates(MTL_SESSION_PORT_P), 1u);
  EXPECT_EQ(redundant(), 1u);
}

TEST_F(St30RxRtpLevelTest, LateSeqFromBeforeWrapIsReorder) {
  feed(65534, 1000, MTL_SESSION_PORT_P);
  feed(0, 1001, MTL_SESSION_PORT_P);
  feed(65535, 1002, MTL_SESSION_PORT_P);

  EXPECT_EQ(port_reordered(MTL_SESSION_PORT_P), 1u);
  EXPECT_EQ(port_ooo(MTL_SESSION_PORT_P), 1u);
}

TEST_F(St30RxRtpLevelTest, TimestampWrapAround) {
  for (int i = 0; i < 8; i++)
    feed((uint16_t)i, 0xFFFFFFF0 + (uint32_t)i * spp(), MTL_SESSION_PORT_P);

  EXPECT_EQ(received(), 8u);
  EXPECT_EQ(redundant(), 0u);
}

TEST_F(St30RxRtpLevelTest, StaleTimestampAcrossWrapIsRedundant) {
  feed(0, 0xFFFFFFFF, MTL_SESSION_PORT_P);
  feed(1, spp() - 1, MTL_SESSION_PORT_P);
  feed(0, 0xFFFFFFFF, MTL_SESSION_PORT_R);

  EXPECT_EQ(received(), 2u);
  EXPECT_EQ(redundant(), 1u);
}

/* After a packet at 0xFFFFFFFF the floor is 0xFFFFFFFF, not the -1 of no packet yet. */
TEST_F(St30RxRtpLevelTest, RedundantCopyAtTimestampAllOnesFiltered) {
  feed(0, 0xFFFFFFFF, MTL_SESSION_PORT_P);
  feed(0, 0xFFFFFFFF, MTL_SESSION_PORT_R);

  EXPECT_EQ(received(), 1u);
  EXPECT_EQ(redundant(), 1u);
}
