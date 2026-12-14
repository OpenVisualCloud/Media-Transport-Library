/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * ST 2110-22 RX frame completion when lost packets arrive late, as RTCP
 * retransmits them (rv_handle_st22_pkt).
 */

#include <gtest/gtest.h>

#include <vector>

#include "session/st20/st20_rx_test_base.h"

static constexpr uint16_t kPktLen = 40;
static constexpr uint32_t kTsA = 1000;
static constexpr uint32_t kTsB = 4003;
static constexpr uint32_t kTsC = 7006;
/* pkt 0: the 60 bytes of boxes and 40 bytes; pkt 1: 100 bytes; pkt 2: 40 bytes */
static constexpr uint16_t kBoxedPktLen[3] = {100, 100, 40};
static constexpr size_t kBoxedFrameLen = 180;

/* two ports give the session two slots, as RTCP does */
class St22RxRetransmitTest : public St20RxBaseTest {
 protected:
  int pkts_per_frame() const override {
    return 8;
  }

  void SetUp() override {
    St20RxBaseTest::SetUp();
    ut20_ctx_enable_st22(ctx_);
  }

  static uint8_t pkt_byte(uint32_t ts, uint32_t counter) {
    return static_cast<uint8_t>(ts + counter);
  }

  int feed22(uint32_t seq, uint32_t ts, uint32_t counter, bool marker) {
    std::vector<uint8_t> payload(kPktLen, pkt_byte(ts, counter));
    return ut20_feed_st22_pkt(ctx_, seq, ts, counter, marker, payload.data(), kPktLen,
                              MTL_SESSION_PORT_P);
  }

  static uint64_t frame_hash(uint32_t ts, uint32_t pkts) {
    std::vector<uint8_t> frame;
    for (uint32_t k = 0; k < pkts; k++)
      frame.insert(frame.end(), kPktLen, pkt_byte(ts, k));
    return ut20_fnv1a_hash(frame.data(), frame.size());
  }

  int feed_boxed(uint32_t seq, uint32_t ts, uint32_t counter) {
    std::vector<uint8_t> payload(kBoxedPktLen[counter], pkt_byte(ts, counter));
    if (!counter) ut20_st22_build_boxes(payload.data(), 42, 18);
    return ut20_feed_st22_pkt(ctx_, seq, ts, counter, counter == 2, payload.data(),
                              kBoxedPktLen[counter], MTL_SESSION_PORT_P);
  }

  static uint64_t boxed_frame_hash(uint32_t ts) {
    std::vector<uint8_t> frame(40, pkt_byte(ts, 0));
    frame.insert(frame.end(), 100, pkt_byte(ts, 1));
    frame.insert(frame.end(), 40, pkt_byte(ts, 2));
    return ut20_fnv1a_hash(frame.data(), frame.size());
  }

  uint64_t frames_ready() const {
    return ut20_st22_frames_ready(ctx_);
  }
};

TEST_F(St22RxRetransmitTest, FrameCompletesWhenItsLostPktArrivesAfterNextFrame) {
  ASSERT_EQ(feed22(100, kTsA, 0, false), 0);
  ASSERT_EQ(feed22(101, kTsA, 1, false), 0);
  ASSERT_EQ(feed22(103, kTsA, 3, true), 0);
  for (uint32_t k = 0; k < 4; k++) ASSERT_EQ(feed22(104 + k, kTsB, k, k == 3), 0);
  ASSERT_EQ(frames_ready(), 1u);

  ASSERT_EQ(feed22(102, kTsA, 2, false), 0);

  EXPECT_EQ(frames_ready(), 2u);
  EXPECT_EQ(ut20_st22_last_frame_size(ctx_), 4u * kPktLen);
  EXPECT_EQ(ut20_st22_last_frame_hash(ctx_), frame_hash(kTsA, 4));
}

/* frame A of 2 pkts waits for its pkt 0; the first 2 pkts of frame B have A's size */
TEST_F(St22RxRetransmitTest, FrameDoesNotCompleteAtSizeOfOtherFrame) {
  ASSERT_EQ(feed22(101, kTsA, 1, true), 0);
  ASSERT_EQ(feed22(102, kTsB, 0, false), 0);
  ASSERT_EQ(feed22(103, kTsB, 1, false), 0);

  EXPECT_EQ(frames_ready(), 0u);
}

/* frame C gets the slot of frame A, which parsed the boxes */
TEST_F(St22RxRetransmitTest, LateFirstPktCompletesFrameOfSlotThatKnowsBoxes) {
  for (uint32_t k = 0; k < 3; k++) ASSERT_EQ(feed_boxed(100 + k, kTsA, k), 0);
  for (uint32_t k = 0; k < 3; k++) ASSERT_EQ(feed_boxed(103 + k, kTsB, k), 0);
  ASSERT_EQ(frames_ready(), 2u);

  ASSERT_EQ(feed_boxed(107, kTsC, 1), 0);
  ASSERT_EQ(feed_boxed(108, kTsC, 2), 0);
  ASSERT_EQ(feed_boxed(106, kTsC, 0), 0);

  EXPECT_EQ(frames_ready(), 3u);
  EXPECT_EQ(ut20_st22_last_frame_size(ctx_), kBoxedFrameLen);
  EXPECT_EQ(ut20_st22_last_frame_hash(ctx_), boxed_frame_hash(kTsC));
}

/* the new slot has no box length: pkts 1 and 2 went to offsets with no boxes */
TEST_F(St22RxRetransmitTest, LateFirstPktOfSlotWithNoBoxLengthRefused) {
  ASSERT_EQ(feed_boxed(101, kTsA, 1), 0);
  ASSERT_EQ(feed_boxed(102, kTsA, 2), 0);

  EXPECT_LT(feed_boxed(100, kTsA, 0), 0);
  EXPECT_EQ(frames_ready(), 0u);
}
