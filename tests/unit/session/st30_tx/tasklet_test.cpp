/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The ST30 TX session around its packet builders: its ports, its counters and the names
 * it logs.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St30TxTaskletTest.*'
 */

#include <gtest/gtest.h>

#include "session/st30_tx_harness.h"

namespace {

class St30TxTaskletTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
    ctx_ = ut_txa30_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txa30_destroy(ctx_);
  }
  ut_txa30_ctx* ctx_ = nullptr;
};

TEST_F(St30TxTaskletTest, ADestinationWithoutAPortKeepsTheDefaultOfTheCreate) {
  ASSERT_EQ(ut_txa30_attach_ports(ctx_, false), 0);
  uint16_t created = ut_txa30_dst_port(ctx_);

  ASSERT_EQ(ut_txa30_update_dst_no_port(ctx_), 0);
  EXPECT_EQ(ut_txa30_dst_port(ctx_), created);
  EXPECT_EQ(ut_txa30_src_port(ctx_), created);
}

}  // namespace
