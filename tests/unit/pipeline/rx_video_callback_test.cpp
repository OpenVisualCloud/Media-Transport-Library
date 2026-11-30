/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The st20p/st22p RX free and st20rc_rx_free() on the scheduler thread of their
 * transport, where its callbacks into them run: they must return -EBUSY before they
 * change anything, so no transport is left calling back into a freed ctx.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*RxVideoCallbackFree*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "pipeline/st20p_harness.h"
#include "pipeline/st22p_harness.h"
#include "session/st20_harness.h"

TEST(St20pRxVideoCallbackFree, RefusesOnTheTransportSchedulerThread) {
  ASSERT_EQ(0, ut20p_init());
  ut20p_ctx* ctx = ut20p_ctx_create(1);
  ASSERT_NE(nullptr, ctx);
  bool destroying = true;

  EXPECT_EQ(-EBUSY, ut20p_free_in_callback(ctx, &destroying));
  EXPECT_FALSE(destroying);
  ASSERT_EQ(0, ut20p_inject_frame(ctx, ST_FRAME_STATUS_COMPLETE, 1));
  EXPECT_NE(nullptr, ut20p_get_frame(ctx));

  ut20p_ctx_destroy(ctx);
}

TEST(St22pRxVideoCallbackFree, RefusesOnTheTransportSchedulerThread) {
  ASSERT_EQ(0, ut22p_init());
  ut22p_ctx* ctx = ut22p_ctx_create(1);
  ASSERT_NE(nullptr, ctx);
  bool destroying = true;

  EXPECT_EQ(-EBUSY, ut22p_free_in_callback(ctx, &destroying));
  EXPECT_FALSE(destroying);
  ASSERT_EQ(0, ut22p_inject_frame(ctx, ST_FRAME_STATUS_COMPLETE, 1));
  EXPECT_NE(nullptr, ut22p_get_frame(ctx));

  ut22p_ctx_destroy(ctx);
}

TEST(St20rcRxVideoCallbackFree, RefusesOnEitherTransportSchedulerThread) {
  ASSERT_EQ(0, ut20_init());
  for (auto port : {MTL_SESSION_PORT_P, MTL_SESSION_PORT_R}) {
    SCOPED_TRACE(port);
    bool kept = false;

    EXPECT_EQ(-EBUSY, ut20_st20rc_free_in_callback(port, &kept));
    EXPECT_TRUE(kept);
  }
}
