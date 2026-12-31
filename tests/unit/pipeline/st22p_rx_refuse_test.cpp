/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The transport puts back a complete frame that the st22p RX callback refuses, but not
 * an incomplete one. The callback has to do that, or each one takes a transport buffer
 * for good and the receiver stops after framebuff_cnt of them.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St22pRxRefuse*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "pipeline/st22p_harness.h"

namespace {

class St22pRxRefuseTest : public ::testing::Test {
 protected:
  static constexpr int kFrames = 3;

  void SetUp() override {
    ASSERT_EQ(0, ut22p_init());
    ctx_ = ut22p_ctx_create(kFrames);
    ASSERT_NE(nullptr, ctx_);
    puts_ = ut22p_stub_call_count();
  }
  void TearDown() override {
    ut22p_ctx_destroy(ctx_);
  }
  int Incomplete() {
    return ut22p_inject_frame(ctx_, ST_FRAME_STATUS_CORRUPTED, ts_++);
  }
  int Complete() {
    return ut22p_inject_frame(ctx_, ST_FRAME_STATUS_COMPLETE, ts_++);
  }
  /* transport buffers put back since the last call */
  uint64_t Puts() {
    const uint64_t before = puts_;
    puts_ = ut22p_stub_call_count();
    return puts_ - before;
  }

  ut22p_ctx* ctx_ = nullptr;
  uint32_t ts_ = 1000;
  uint64_t puts_ = 0;
};

TEST_F(St22pRxRefuseTest, WhileTheAppHoldsAllFrames) {
  for (int i = 0; i < kFrames; i++) {
    ASSERT_EQ(0, Incomplete());
    ASSERT_NE(nullptr, ut22p_get_frame(ctx_));
  }
  EXPECT_EQ(0u, Puts()) << "the app has them";

  EXPECT_EQ(-EBUSY, Incomplete());
  EXPECT_EQ(1u, Puts());
  EXPECT_EQ(-EBUSY, Complete());
  EXPECT_EQ(0u, Puts()) << "the transport puts it back";
}

TEST_F(St22pRxRefuseTest, WhenTheAppGivesNoExtFrame) {
  ut22p_set_query_ext_frame(
      ctx_, [](void*, struct st_ext_frame*, struct st22_rx_frame_meta*) { return -EIO; });
  EXPECT_EQ(-EIO, Incomplete());
  EXPECT_EQ(1u, Puts());
  EXPECT_EQ(-EIO, Complete());
  EXPECT_EQ(0u, Puts());
}

TEST_F(St22pRxRefuseTest, WhenTheExtFrameIsBad) {
  ut22p_set_query_ext_frame(
      ctx_, [](void*, struct st_ext_frame*, struct st22_rx_frame_meta*) { return 0; });
  EXPECT_GT(0, Incomplete());
  EXPECT_EQ(1u, Puts());
}

/* st22_rx_create() has not returned yet, so there is no handle to put a frame back. */
TEST_F(St22pRxRefuseTest, BeforeCreateIsDone) {
  ut22p_set_ready(ctx_, false);
  ut22p_set_transport(ctx_, nullptr);
  for (int i = 0; i < kFrames; i++) EXPECT_EQ(-EBUSY, Incomplete());
  EXPECT_EQ(-EBUSY, Complete());
  EXPECT_EQ(0u, Puts());

  ut22p_set_transport(ctx_, reinterpret_cast<st22_rx_handle>(1));
  ut22p_set_ready(ctx_, true);
  EXPECT_EQ(static_cast<uint64_t>(kFrames), Puts());
  EXPECT_EQ(0, Complete());
  EXPECT_EQ(0u, Puts()) << "each one once";
}

/* The tasklet saw the session not ready, and parks the frame after create put back the
 * parked ones. */
TEST_F(St22pRxRefuseTest, WhileCreateGetsReady) {
  ut22p_park_frame(ctx_);
  EXPECT_EQ(0, Complete());
  EXPECT_EQ(1u, Puts());
  EXPECT_EQ(0, Complete());
  EXPECT_EQ(0u, Puts());
}

}  // namespace
