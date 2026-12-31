/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Which RX video sessions request a DMA device for ST20_RX_FLAG_DMA_OFFLOAD.
 * GPU VRAM framebuffers carry no iova, so a DMA copy into one would target
 * IOVA 0 + offset.
 */

#include <gtest/gtest.h>

#include "common/ut_fault.h"
#include "session/st20/st20_rx_test_base.h"

class St20RxDmaOffloadTest : public St20RxBaseTest {
 protected:
  int num_port() const override {
    return 1;
  }
};

TEST_F(St20RxDmaOffloadTest, HostFramesRequestDma) {
  EXPECT_EQ(ut20_init_sw_dma_requests(ctx_, false), 1);
}

/* Up to 16 sessions share the ring. At 128 entries a late core filled it, copied by
 * CPU, and stayed late. A session can hold the full ring, so the ring stays below the
 * 1024 spare mbufs of an RX queue. */
TEST_F(St20RxDmaOffloadTest, RingHoldsTheCopiesOfALateCore) {
  const ut20_fault_case c = {ST20_TYPE_FRAME_LEVEL, false, 1, true};
  ut_res_count n = {};
  ASSERT_EQ(ut20_attach_fault(ctx_, &c, 0, &n), 0);
  EXPECT_GE(ut20_dma_request_nb_desc(), 512);
  EXPECT_LT(ut20_dma_request_nb_desc(), 1024);
}

TEST_F(St20RxDmaOffloadTest, GpuFramesDoNotRequestDma) {
  EXPECT_EQ(ut20_init_sw_dma_requests(ctx_, true), 0);
}
