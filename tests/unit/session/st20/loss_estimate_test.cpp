/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The unrecovered packets of an incomplete frame: counted against the last
 * complete frame, or estimated from the size of the packets it did receive until
 * one completes.
 */

#include <gtest/gtest.h>

#include <cfenv>

#include "session/st20/st20_rx_test_base.h"

class St20RxLossEstimateTest : public St20RxBaseTest {
 protected:
  int num_port() const override {
    return 1;
  }
  int pkts_per_frame() const override {
    return 4;
  }

  void feed_complete_frame(uint32_t ts) {
    for (int i = 0; i < pkts_per_frame(); i++) feed(i, ts, MTL_SESSION_PORT_P);
  }

  /* a packet whose row is out of the frame, which the session drops */
  void feed_malformed(uint32_t ts) {
    ut20_feed_pkt(ctx_, 0, ts, /*line_num=*/pkts_per_frame(), 0, 40, MTL_SESSION_PORT_P);
  }
};

/* Before any frame has completed, a frame whose every packet was malformed has
 * nothing to estimate loss from. On x86 the float to int conversion of 0/0 yields
 * INT_MIN, so only the FP exception flags show the division. */
TEST_F(St20RxLossEstimateTest, FrameWithNoValidPacketEstimatesNoLoss) {
  feed_malformed(1000);
  EXPECT_EQ(offset_dropped(), 1u);

  std::feclearexcept(FE_ALL_EXCEPT);
  feed(0, 2000, MTL_SESSION_PORT_P); /* evicts the frame at 1000 */
  EXPECT_FALSE(std::fetestexcept(FE_DIVBYZERO | FE_INVALID));
  EXPECT_EQ(frames_incomplete(), 1u);
  EXPECT_EQ(pkts_unrecovered(), 0u);
}

TEST_F(St20RxLossEstimateTest, MissingPacketsCountedAgainstLastCompleteFrame) {
  feed_complete_frame(1000);
  feed(0, 2000, MTL_SESSION_PORT_P);
  feed(0, 3000, MTL_SESSION_PORT_P); /* evicts the frame at 2000 */
  EXPECT_EQ(frames_incomplete(), 1u);
  EXPECT_EQ(pkts_unrecovered(), (uint64_t)pkts_per_frame() - 1);
}

/* Once a frame has completed, a frame with no valid packet lost all of them. */
TEST_F(St20RxLossEstimateTest, FrameWithNoValidPacketAfterCompleteFrameLostEveryPacket) {
  feed_complete_frame(1000);
  feed_malformed(2000);
  EXPECT_EQ(offset_dropped(), 1u);

  std::feclearexcept(FE_ALL_EXCEPT);
  feed(0, 3000, MTL_SESSION_PORT_P); /* evicts the frame at 2000 */
  EXPECT_FALSE(std::fetestexcept(FE_DIVBYZERO | FE_INVALID));
  EXPECT_EQ(frames_incomplete(), 1u);
  EXPECT_EQ(pkts_unrecovered(), (uint64_t)pkts_per_frame());
}

/* Received packets of different sizes, like a frame's shorter last packet, skew a
 * byte estimate: 160 bytes in 4 rows, 60 received in 2 packets estimates 3 missing. */
TEST_F(St20RxLossEstimateTest, PacketSizesDoNotSkewTheCount) {
  feed_complete_frame(1000);
  feed(0, 2000, MTL_SESSION_PORT_P);
  /* half of row 1, in sequence after packet 0 */
  ut20_feed_pkt(ctx_, 2000u * pkts_per_frame() + 1, 2000, /*line_num=*/1, 0, 20,
                MTL_SESSION_PORT_P);
  EXPECT_EQ(received(), (uint64_t)pkts_per_frame() + 2);
  feed(0, 3000, MTL_SESSION_PORT_P); /* evicts the frame at 2000 */
  EXPECT_EQ(frames_incomplete(), 1u);
  EXPECT_EQ(pkts_unrecovered(), (uint64_t)pkts_per_frame() - 2);
}

/* The packets of a codestream are counted by their number of bytes: what is missing up to
 * the marker, over the mean size of those that arrived. */
class St22RxLossEstimateTest : public St20RxBaseTest {
 protected:
  static constexpr int kPkts = 20;
  static constexpr int kBytes = 64;

  int num_port() const override {
    return 1;
  }
  int pkts_per_frame() const override {
    return 32; /* 1280 bytes: 20 packets of 64 */
  }
  void SetUp() override {
    St20RxBaseTest::SetUp();
    ut20_ctx_enable_st22(ctx_);
  }
  /* last_bytes 0: the last packet is lost */
  void Frame(int number, int lost, int last_bytes = kBytes) {
    const uint8_t payload[kBytes] = {};
    for (int i = 0; i < kPkts; i++) {
      if (i >= 5 && i < 5 + lost) continue;
      if (i == kPkts - 1 && !last_bytes) continue;
      ASSERT_EQ(ut20_feed_st22_pkt(
                    ctx_, number * kPkts + i, 1000 + number * 1500, i, i == kPkts - 1,
                    payload, i == kPkts - 1 ? last_bytes : kBytes, MTL_SESSION_PORT_P),
                0);
    }
  }
};

TEST_F(St22RxLossEstimateTest, CountsWhatIsMissing) {
  uint64_t expected = 0;
  int number = 0;
  Frame(number++, 0);
  for (int lost : {1, 2, 5, 10, 14}) {
    SCOPED_TRACE(lost);
    Frame(number++, lost);
    Frame(number++, 0); /* ends the frame before */
    expected += lost;
    EXPECT_EQ(pkts_unrecovered(), expected);
    EXPECT_EQ(port_lost(MTL_SESSION_PORT_P), expected);
  }
}

/* The last packet is mostly smaller than the others. If it is lost, it is still one. */
TEST_F(St22RxLossEstimateTest, ALostLastPacketThatIsSmall) {
  Frame(0, 0, 40);
  Frame(1, 0, 0);
  Frame(2, 0);
  EXPECT_EQ(pkts_unrecovered(), 1u);
}

TEST_F(St22RxLossEstimateTest, AFrameWithoutAPacketDividesByNothing) {
  Frame(0, 0);
  const uint8_t payload[2] = {};
  std::feclearexcept(FE_ALL_EXCEPT);
  ut20_feed_st22_pkt(ctx_, 100, 5000, 1u << 20, false, payload, sizeof(payload),
                     MTL_SESSION_PORT_P); /* opens the frame, and is out of it */
  Frame(6, 0);
  EXPECT_FALSE(std::fetestexcept(FE_DIVBYZERO | FE_INVALID));
  EXPECT_EQ(frames_incomplete(), 1u);
  EXPECT_EQ(pkts_unrecovered(), 0u);
}
