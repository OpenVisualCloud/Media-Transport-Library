/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20p_tx_free() and st22p_tx_free() let the converter or encoder plugin finish the
 * frames that the app put before the free.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='TxFreeWithPlugin*'
 */

#include <gtest/gtest.h>

#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st22p_tx_harness.h"

TEST(TxFreeWithPluginTest, St20pSendsTheFramesPut) {
  ASSERT_EQ(0, ut20p_tx_init());
  EXPECT_EQ(3, ut20p_tx_free_with_plugin(3));
}

TEST(TxFreeWithPluginTest, St22pSendsTheFramesPut) {
  ASSERT_EQ(0, ut22p_tx_init());
  EXPECT_EQ(3, ut22p_tx_free_with_plugin(3));
}

TEST(TxFreeWithPluginTest, St22pEndsTheWaitOfTheEncoder) {
  uint32_t calls_left = 1;

  ASSERT_EQ(0, ut22p_tx_init());
  const int ms = ut22p_tx_free_with_blocked_encoder(&calls_left);
  EXPECT_GE(ms, 0);
  EXPECT_LT(ms, 5000);
  EXPECT_EQ(0U, calls_left) << "the plugin is given back while it is in get_frame";
}

TEST(TxFreeWithPluginTest, St20pACallbackOnTheConvertersThreadReadsTheHandle) {
  ASSERT_EQ(0, ut20p_tx_init());
  for (const bool fails : {false, true}) {
    int bad_reads = -1;
    EXPECT_GT(ut20p_tx_free_plugin_reads(fails, &bad_reads), 0) << fails;
    EXPECT_EQ(0, bad_reads) << fails;
  }
}

/* only a failed frame has a callback there */
TEST(TxFreeWithPluginTest, St22pACallbackOnTheEncodersThreadReadsTheHandle) {
  int bad_reads = -1;

  ASSERT_EQ(0, ut22p_tx_init());
  EXPECT_GT(ut22p_tx_free_plugin_reads(true, &bad_reads), 0);
  EXPECT_EQ(0, bad_reads);
}
