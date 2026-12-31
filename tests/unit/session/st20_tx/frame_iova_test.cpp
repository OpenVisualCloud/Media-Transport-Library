/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins tv_frame_get_offset_iova(), the IOVA a zero-copy chain mbuf gets for a frame
 * offset: contiguous in IOVA:VA mode, through the per-hugepage table in IOVA:PA mode. A
 * pkt across two such pages is copied, so in PA mode a chain mbuf has room for a payload.
 * The pages of a frame of the app are looked up each time it gives one.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St20TxFrameIovaTest.*'
 */

#include <gtest/gtest.h>

#include <cstdint>

#include "session/st20_tx_harness.h"

namespace {

constexpr mtl_iova_t kFrameIova = 0x100000;
/* out of order, so a walk that assumes contiguous pages gets the second one wrong */
constexpr mtl_iova_t kPageIova[UT_TXV_IOVA_PAGES_MAX] = {0x9000, 0x3000};

class St20TxFrameIovaTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_F(St20TxFrameIovaTest, FrameWithoutPageTableIsContiguous) {
  EXPECT_EQ(ut_txv_frame_offset_iova(ctx_, kFrameIova, nullptr, 0, 1234),
            kFrameIova + 1234);
}

TEST_F(St20TxFrameIovaTest, PageTableMapsOffsetIntoItsPage) {
  EXPECT_EQ(ut_txv_frame_offset_iova(ctx_, kFrameIova, kPageIova, 2, 10), 0x9000u + 10);
  EXPECT_EQ(
      ut_txv_frame_offset_iova(ctx_, kFrameIova, kPageIova, 2, UT_TXV_IOVA_PAGE_LEN + 6),
      0x3000u + 6);
}

TEST_F(St20TxFrameIovaTest, OffsetPastThePageTableIsBadIova) {
  EXPECT_EQ(ut_txv_frame_offset_iova(ctx_, kFrameIova, kPageIova, 2,
                                     size_t{2} * UT_TXV_IOVA_PAGE_LEN),
            MTL_BAD_IOVA);
}

TEST_F(St20TxFrameIovaTest, PaChainMbufHasRoomForAFullPayload) {
  EXPECT_EQ(ut_txv_chain_room(ctx_, /*st22=*/false, /*iova_pa=*/true),
            UT_TXV_CHAIN_PKT_LEN);
  EXPECT_EQ(ut_txv_chain_room(ctx_, /*st22=*/true, /*iova_pa=*/true),
            UT_TXV_CHAIN_PKT_LEN);
}

TEST_F(St20TxFrameIovaTest, VaChainMbufHasNoRoom) {
  EXPECT_EQ(ut_txv_chain_room(ctx_, /*st22=*/false, /*iova_pa=*/false), 0);
  EXPECT_EQ(ut_txv_chain_room(ctx_, /*st22=*/true, /*iova_pa=*/false), 0);
}

TEST_F(St20TxFrameIovaTest, PaExtFrameIsReadFromItsOwnPages) {
  ut_txv_oracle_cfg cfg = {};
  cfg.kind = UT_TXV_ORACLE_FRAME;
  cfg.packing = ST20_PACKING_BPM;
  cfg.fmt = ST20_FMT_YUV_422_10BIT;
  cfg.width = 1920;
  cfg.height = 8;
  cfg.num_port = 1;
  cfg.ext_frame = true;
  ut_txv_oracle_out out = {};
  ASSERT_EQ(ut_txv_oracle_run(ctx_, &cfg, &out), 0);

  EXPECT_GT(out.frame_segs, 0u);
  EXPECT_EQ(out.stray_segs, 0u)
      << "of " << out.frame_segs << " payloads, read from the memory of another page";
  EXPECT_EQ(out.chain_overruns, 0u);
  EXPECT_EQ(out.mbufs_out, 0u);
  ut_txv_oracle_release(&out);
}

/* memory of rte_extmem_register() with no IOVAs: only the app knows its address */
TEST_F(St20TxFrameIovaTest, PaExtFrameThatDpdkHasNoIovaForKeepsTheIovaOfTheApp) {
  EXPECT_EQ(ut_txv_ext_frame_no_iova(ctx_, 0x1234000000, 64), 0x1234000040u);
}

/* an app can call it from get_next_frame, in the builder tasklet */
TEST_F(St20TxFrameIovaTest, PaExtFrameSetDoesNotAllocate) {
  EXPECT_EQ(ut_txv_set_ext_frame_allocs(ctx_), 0);
}

}  // namespace
