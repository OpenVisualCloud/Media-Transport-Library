/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The ST40 TX session around its packet builders: the mbufs it takes from the app, the
 * frames it ends early and the counters it reports.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St40TxTaskletTest.*'
 */

#include <gtest/gtest.h>

#include "session/st40_tx_harness.h"

namespace {

class St40TxTaskletTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa_init(), 0);
    ctx_ = ut_txa_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txa_destroy(ctx_);
  }
  ut_txa_ctx* ctx_ = nullptr;
};

TEST_F(St40TxTaskletTest, PutMbufOnADyingHandleFreesTheMbuf) {
  unsigned int leaked = 0;

  EXPECT_EQ(ut_txa_put_mbuf_dying(&leaked), -EIO);
  EXPECT_EQ(leaked, 0u);
}

}  // namespace
