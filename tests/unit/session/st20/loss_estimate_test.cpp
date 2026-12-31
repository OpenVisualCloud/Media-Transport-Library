/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The unrecovered packets of an incomplete frame: counted against the last
 * complete frame, or estimated from the size of the packets it did receive until
 * one completes.
 */

#include <gtest/gtest.h>

#include <cfenv>
#include <set>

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

/* An incomplete st22 frame misses the packets up to its last one, which has the marker.
 * If the marker is lost too, the frame before tells how many it had. */
class St22RxLossCountTest : public St20RxBaseTest {
 protected:
  static constexpr int kPkts = 20;
  static constexpr int kBytes = 64;
  static constexpr int kSmall = 8; /* the last packet has what is left of the frame */
  using Set = std::set<int>;

  struct Frame {
    uint32_t seq, ts;
    int pkts;
  };

  int num_port() const override {
    return 1;
  }
  int pkts_per_frame() const override {
    return 32; /* the buffer: 1280 bytes, 32 packets */
  }
  void SetUp() override {
    St20RxBaseTest::SetUp();
    ut20_ctx_enable_st22(ctx_);
  }
  Frame Next(int pkts = kPkts) {
    Frame f = {seq_, ts_, pkts};
    seq_ += pkts;
    ts_ += 1500;
    return f;
  }
  void Feed(const Frame& f, int i, enum mtl_session_port port = MTL_SESSION_PORT_P) {
    const uint8_t payload[kBytes] = {};
    const bool last = i == f.pkts - 1;
    ut20_feed_st22_pkt(ctx_, (uint16_t)(f.seq + i), f.ts, i % counter_wrap_, last,
                       payload, last ? kSmall : kBytes, port);
  }
  void Send(const Frame& f, const Set& lost = {},
            enum mtl_session_port port = MTL_SESSION_PORT_P) {
    for (int i = 0; i < f.pkts; i++)
      if (!lost.count(i)) Feed(f, i, port);
  }
  static Set Range(int first, int end) {
    Set s;
    for (int i = first; i < end; i++) s.insert(i);
    return s;
  }
  /* the next frame ends the incomplete one */
  uint64_t Missing() {
    const uint64_t before = unrecovered_;
    Send(Next());
    unrecovered_ = pkts_unrecovered();
    return unrecovered_ - before;
  }

  uint32_t seq_ = 100, ts_ = 1000;
  int counter_wrap_ = 2048;
  uint64_t unrecovered_ = 0;
};

TEST_F(St22RxLossCountTest, ExactIfTheLastPacketArrives) {
  uint64_t expected = 0;
  for (const Set& lost :
       {Set{0}, Set{5}, Set{0, 7, 18}, Range(5, 15), Range(1, 19), Range(0, 19)}) {
    SCOPED_TRACE(lost.size());
    Send(Next(), lost);
    EXPECT_EQ(Missing(), lost.size());
    expected += lost.size();
    EXPECT_EQ(port_lost(MTL_SESSION_PORT_P), expected);
  }
}

TEST_F(St22RxLossCountTest, ExactIfTheFramesDifferInSize) {
  Send(Next());
  Send(Next(6), {2});
  EXPECT_EQ(Missing(), 1u);
  Send(Next(6));
  Send(Next(), {2, 3});
  EXPECT_EQ(Missing(), 2u);
}

TEST_F(St22RxLossCountTest, ExactAcrossTheWrapOfTheSequenceNumber) {
  seq_ = 65536 - 10;
  Send(Next(), {0, 9, 10});
  EXPECT_EQ(Missing(), 3u);
}

/* The packet counter is only the start of the count: a sender that wraps it and does not
 * count the wraps in the SEP counter sends the frame unusable, not a wrong loss. */
TEST_F(St22RxLossCountTest, APacketCounterThatStartsAgainInTheFrame) {
  counter_wrap_ = 16;
  Send(Next(), {5});
  EXPECT_EQ(Missing(), 1u);
  Send(Next(), Range(10, 20));
  EXPECT_EQ(Missing(), 10u);
}

TEST_F(St22RxLossCountTest, ALostLastPacketIsCountedByTheFrameBefore) {
  Send(Next());
  for (const Set& lost : {Set{19}, Set{3, 19}, Range(10, 20), Range(1, 20)}) {
    SCOPED_TRACE(lost.size());
    Send(Next(), lost);
    EXPECT_EQ(Missing(), lost.size());
  }
}

/* The marker is missing for sure, also if more packets came than the frame before had. */
TEST_F(St22RxLossCountTest, ALostLastPacketIsAtLeastOne) {
  Send(Next(), {19});
  EXPECT_EQ(Missing(), 1u) << "no frame before";
  Send(Next(6));
  Send(Next(), {4, 19});
  EXPECT_EQ(Missing(), 2u) << "a smaller frame before";
}

TEST_F(St22RxLossCountTest, AFrameOfWhichNoPacketFits) {
  const uint8_t payload[2] = {};
  Send(Next());
  ut20_feed_st22_pkt(ctx_, seq_, ts_, 1u << 20, false, payload, sizeof(payload),
                     MTL_SESSION_PORT_P); /* opens the frame, and is out of it */
  Next();
  EXPECT_EQ(Missing(), (uint64_t)kPkts);
  EXPECT_EQ(frames_incomplete(), 1u);
}

/* The last packet tells the number of packets, also if there is no room for it. */
TEST_F(St22RxLossCountTest, ALastPacketThatDoesNotFit) {
  Send(Next(21)); /* 1288 bytes, 8 more than the buffer */
  EXPECT_EQ(Missing(), 1u);
  EXPECT_EQ(offset_dropped(), 1u);
  Send(Next(21), {3});
  EXPECT_EQ(Missing(), 2u);
}

/* Two ports have two slots: a frame ends after the next one is complete. */
class St22RxRedundantLossCountTest : public St22RxLossCountTest {
 protected:
  static constexpr auto kP = MTL_SESSION_PORT_P;
  static constexpr auto kR = MTL_SESSION_PORT_R;

  int num_port() const override {
    return 2;
  }
  void Both(const Frame& f) {
    Send(f, {}, kP);
    Send(f, {}, kR);
  }
};

TEST_F(St22RxRedundantLossCountTest, OnlyWhatBothPortsMiss) {
  const Frame f = Next();
  for (int i = 0; i < f.pkts; i++) {
    if (i != 4 && i != 5) Feed(f, i, kP);
    if (i != 5 && i != 19) Feed(f, i, kR);
  }
  Both(Next());
  Both(Next());
  EXPECT_EQ(pkts_unrecovered(), 1u);
  EXPECT_EQ(port_lost(kP), 2u);
  EXPECT_EQ(port_lost(kR), 2u);
}

TEST_F(St22RxRedundantLossCountTest, APortThatIsSilent) {
  Send(Next(), {5}, kR);
  Both(Next());
  Both(Next());
  EXPECT_EQ(pkts_unrecovered(), 1u);
  EXPECT_EQ(port_lost(kP), (uint64_t)kPkts);
  EXPECT_EQ(port_lost(kR), 1u);
}

TEST_F(St22RxRedundantLossCountTest, TheMarkerOfTheNextFrameDoesNotCount) {
  Send(Next(), {5});
  Send(Next(6));
  Send(Next());
  EXPECT_EQ(pkts_unrecovered(), 1u);
}

TEST_F(St22RxRedundantLossCountTest, APacketAfterTheFrameEndedChangesNothing) {
  const Frame f = Next();
  Send(f, {5});
  Send(Next());
  Send(Next());
  ASSERT_EQ(pkts_unrecovered(), 1u);
  Feed(f, 5, kP);
  Feed(f, 5, kR);
  EXPECT_EQ(pkts_unrecovered(), 1u);
}
