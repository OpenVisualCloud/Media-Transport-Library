/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Validation of application-supplied RX frame buffers: the dedicated
 * st20_rx_ops.ext_frames[] array at create time and each buffer handed out by
 * query_ext_frame at the start of a frame. In IOVA PA mode, the DMA offload must follow
 * the pages of such a buffer.
 */

#include <gtest/gtest.h>

#include "session/st20/st20_rx_test_base.h"

class St20RxExtFrameTest : public St20RxBaseTest {
 protected:
  int num_port() const override {
    return 1;
  }
  static constexpr uint64_t kIova = 0x100000;
};

TEST_F(St20RxExtFrameTest, DedicatedExtFrameSmallerThanFrameRejected) {
  EXPECT_LT(ut20_alloc_ext_frames(ctx_, ut20_frame_size(ctx_) - 1), 0);
}

TEST_F(St20RxExtFrameTest, DedicatedExtFrameOfFrameSizeAccepted) {
  EXPECT_EQ(ut20_alloc_ext_frames(ctx_, ut20_frame_size(ctx_)), 0);
}

/* Unfixed, the payload copy writes through the NULL address and the test crashes. */
TEST_F(St20RxExtFrameTest, QueriedExtFrameWithoutAddressRejected) {
  ut20_ctx_enable_query_ext_frame(ctx_, false, kIova);
  EXPECT_LT(ut20_feed_frame_pkt(ctx_, 0, 1000, MTL_SESSION_PORT_P), 0);
  EXPECT_EQ(ut20_stat_slot_query_ext_fail(ctx_), 1u);
  EXPECT_EQ(received(), 0u);
}

/* With DMA offload the frame iova is the DMA write target; 0 would aim it at IOVA 0. */
TEST_F(St20RxExtFrameTest, QueriedExtFrameWithoutIovaRejectedWithDma) {
  ut20_ctx_enable_query_ext_frame(ctx_, true, 0);
  ut20_ctx_attach_idle_dma(ctx_);
  EXPECT_LT(ut20_feed_frame_pkt(ctx_, 0, 1000, MTL_SESSION_PORT_P), 0);
  EXPECT_EQ(ut20_stat_slot_query_ext_fail(ctx_), 1u);
  EXPECT_EQ(received(), 0u);
}

/* The CPU copy path never reads the iova, so an unmapped buffer stays usable. */
TEST_F(St20RxExtFrameTest, QueriedExtFrameWithoutIovaAcceptedWithoutDma) {
  ut20_ctx_enable_query_ext_frame(ctx_, true, 0);
  EXPECT_EQ(ut20_feed_frame_pkt(ctx_, 0, 1000, MTL_SESSION_PORT_P), 0);
  EXPECT_EQ(ut20_stat_slot_query_ext_fail(ctx_), 0u);
  EXPECT_EQ(received(), 1u);
}

/* The payload copies of a DMA device into ext frames across two pages whose IOVAs are not
 * contiguous, as memory of mtl_hp_malloc() can be in IOVA PA mode. */
class St20RxSplitExtFrameTest : public St20RxExtFrameTest {
 protected:
  static constexpr int kPkts = 8;
  static constexpr int kFrames = 4;

  int pkts_per_frame() const override {
    return kPkts;
  }

  void ExpectFramesArrive() {
    const size_t pkt_len = ut20_frame_size(ctx_) / kPkts;

    ut20_ctx_enable_delivery_log(ctx_);
    for (int f = 0; f < kFrames; f++) {
      for (int i = 0; i < kPkts; i++)
        ut20_feed_frame_pkt_fill(ctx_, i, 1000 * (f + 1), MTL_SESSION_PORT_P, Fill(f, i));
      ut20_session_visit(ctx_);
    }

    EXPECT_EQ(ut20_dma_strays(ctx_), 0u) << "of " << ut20_dma_copies(ctx_)
                                         << " copies, to memory that is not of the frame";
    /* the CPU copies the packet across the page border */
    EXPECT_EQ(ut20_dma_copies(ctx_), static_cast<uint64_t>(kFrames * (kPkts - 1)));
    ASSERT_EQ(ut20_delivery_count(ctx_), kFrames);
    for (int f = 0; f < kFrames; f++) {
      const uint8_t* bytes = ut20_delivery_get(ctx_, f)->bytes;
      for (int i = 0; i < kPkts; i++)
        EXPECT_EQ(bytes[i * pkt_len], Fill(f, i)) << "frame " << f << " packet " << i;
    }
  }

 private:
  static uint8_t Fill(int frame, int pkt) {
    return static_cast<uint8_t>(1 + frame * kPkts + pkt);
  }
};

TEST_F(St20RxSplitExtFrameTest, DedicatedExtFrameOverTwoPagesWithDma) {
  ASSERT_EQ(ut20_ctx_enable_split_ext_frames(ctx_, true), 0);
  ExpectFramesArrive();
}

TEST_F(St20RxSplitExtFrameTest, QueriedExtFrameOverTwoPagesWithDma) {
  ASSERT_EQ(ut20_ctx_enable_split_ext_frames(ctx_, false), 0);
  ExpectFramesArrive();
}

TEST_F(St20RxSplitExtFrameTest, QueryDoesNotAllocate) {
  EXPECT_EQ(ut20_query_ext_frame_allocs(ctx_), 0);
}
