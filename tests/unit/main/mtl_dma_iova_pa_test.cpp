/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The DMA calls of the application map a buffer at an IOVA that MTL selects. That needs
 * IOVA VA mode, so in PA mode each call gives an error.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='MtlDmaIovaModeTest.*'
 */

#include <gtest/gtest.h>
#include <mtl_api.h>

#include <cerrno>

#include "main/tsc_calibrate_harness.h"

TEST(MtlDmaIovaModeTest, PaRefusesEachDmaCall) {
  ut_dma_api result;
  ASSERT_TRUE(ut_mtl_dma_api(true, &result));

  EXPECT_EQ(result.map_iova, MTL_BAD_IOVA);
  EXPECT_EQ(result.unmap, -EINVAL);
  EXPECT_FALSE(result.mem_alloc);
  EXPECT_FALSE(result.udma_create);
}

/* The same calls work in VA mode, so it is the mode that PA mode refuses. */
TEST(MtlDmaIovaModeTest, VaAcceptsEachDmaCall) {
  ut_dma_api result;
  ASSERT_TRUE(ut_mtl_dma_api(false, &result));

  EXPECT_NE(result.map_iova, MTL_BAD_IOVA);
  EXPECT_EQ(result.unmap, 0);
  EXPECT_TRUE(result.mem_alloc);
  EXPECT_TRUE(result.udma_create);
}
