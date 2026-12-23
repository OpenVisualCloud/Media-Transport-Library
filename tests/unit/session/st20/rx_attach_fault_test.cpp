/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The failure paths of rv_attach(): whichever allocation, ring or queue fails, attach
 * returns the error and rv_uinit() gives back each resource the steps before took, the
 * DMA device too, once; and the slot attaches again afterwards.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St20RxAttachFails.*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "common/ut_fault.h"
#include "gpu/mt_gpu_harness.h"
#include "session/st20_harness.h"

namespace {

struct Case {
  const char* name;
  ut20_fault_case c;
};

void ExpectBalanced(const ut_res_count& n) {
  int k = ut_res_unbalanced(&n);
  EXPECT_EQ(k, -1) << ut_res_name(k) << " takes " << (k < 0 ? 0 : n.takes[k]) << " gives "
                   << (k < 0 ? 0 : n.gives[k]) << " strays " << (k < 0 ? 0 : n.strays[k]);
  EXPECT_EQ(n.heap_elems, 0);
  EXPECT_EQ(n.heap_bytes, 0);
}

class St20RxAttachFails : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }
  ut20_test_ctx* ctx_ = nullptr;
};

TEST_F(St20RxAttachFails, EachStepFreesWhatItTook) {
  const Case cases[] = {
      {"st20 frame", {ST20_TYPE_FRAME_LEVEL, false, 1, false, 0, false}},
      {"st20 frame, 2 ports", {ST20_TYPE_FRAME_LEVEL, false, 2, false, 0, false}},
      {"st20 slice", {ST20_TYPE_SLICE_LEVEL, false, 1, false, 0, false}},
      {"st20 rtp", {ST20_TYPE_RTP_LEVEL, false, 1, false, 0, false}},
      {"st20 frame, dma", {ST20_TYPE_FRAME_LEVEL, false, 1, true, 0, false}},
      {"st22 frame", {ST20_TYPE_FRAME_LEVEL, true, 1, false, 0, false}},
      /* n = 2 fails rv_init_st22() with the DMA device already taken */
      {"st22 frame, dma", {ST20_TYPE_FRAME_LEVEL, true, 1, true, 0, false}},
      {"st20 hdr split", {ST20_TYPE_FRAME_LEVEL, false, 1, false, 1, false}},
      {"st20 ST 2110 split", {ST20_TYPE_FRAME_LEVEL, false, 1, false, 2, false}},
  };

  for (const Case& k : cases) {
    SCOPED_TRACE(k.name);
    ut_res_count full = {};
    ASSERT_EQ(ut20_attach_fault(ctx_, &k.c, 0, &full), 0);
    ExpectBalanced(full);
    EXPECT_EQ(full.takes[UT_RES_RXQ], k.c.num_port);
    EXPECT_EQ(full.takes[UT_RES_DMA], k.c.dma ? 1 : 0);

    for (int n = 1; n <= full.calls; n++) {
      SCOPED_TRACE(n);
      ut_res_count failed = {}, again = {};
      EXPECT_LT(ut20_attach_fault(ctx_, &k.c, n, &failed), 0);
      EXPECT_EQ(failed.calls, n); /* no step runs past the failed one */
      ExpectBalanced(failed);
      EXPECT_EQ(ut20_attach_fault(ctx_, &k.c, 0, &again), 0);
      EXPECT_EQ(again.calls, full.calls);
      ExpectBalanced(again);
    }
  }
}

/* rv_init_frames() refuses the type after rv_init_st22() took the st22 info */
TEST_F(St20RxAttachFails, InvalidTypeFreesTheSt22Info) {
  const ut20_fault_case c = {(enum st20_type)ST20_TYPE_MAX, true, 1, false, 0, false};
  ut_res_count n = {};

  EXPECT_LT(ut20_attach_fault(ctx_, &c, 0, &n), 0);
  EXPECT_GE(n.takes[UT_RES_MEM], 1);
  ExpectBalanced(n);
}

/* neither the frames in GPU memory nor what the split needs beside them may leak */
TEST_F(St20RxAttachFails, GpuFramesGoBackToTheGpu) {
  const struct {
    const char* name;
    ut20_fault_case c;
    const char* fn; /* fails once per frame, or once */
  } cases[] = {
      {"shared", {ST20_TYPE_FRAME_LEVEL, false, 1, false, 0, true}, "zeMemAllocShared"},
      {"split",
       {ST20_TYPE_FRAME_LEVEL, false, 1, false, 1 + MTL_HDR_SPLIT_ST2110, true},
       "zeMemAllocDevice"},
  };

  ASSERT_EQ(ut20_ctx_use_gpu(ctx_), 0);
  int live = ut_ze_live();
  for (const auto& k : cases) {
    SCOPED_TRACE(k.name);
    ut_res_count full = {}, failed = {};
    ASSERT_EQ(ut20_attach_fault(ctx_, &k.c, 0, &full), 0);
    ExpectBalanced(full);
    EXPECT_EQ(ut_ze_live(), live);
    EXPECT_EQ(ut20_dma_mapped(), 0);
    for (int n = 1; n <= full.calls; n++) {
      SCOPED_TRACE(n);
      EXPECT_LT(ut20_attach_fault(ctx_, &k.c, n, &failed), 0);
      ExpectBalanced(failed);
      EXPECT_EQ(ut_ze_live(), live);
      EXPECT_EQ(ut20_dma_mapped(), 0);
    }
    ut_ze_fail(k.fn, 1);
    EXPECT_EQ(ut20_attach_fault(ctx_, &k.c, 0, &failed), -ENOMEM);
    ExpectBalanced(failed);
    EXPECT_EQ(ut_ze_live(), live);
  }
}

}  // namespace
