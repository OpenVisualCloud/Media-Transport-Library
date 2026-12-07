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

#include "common/ut_fault.h"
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
      {"st20 frame", {ST20_TYPE_FRAME_LEVEL, false, 1, false}},
      {"st20 frame, 2 ports", {ST20_TYPE_FRAME_LEVEL, false, 2, false}},
      {"st20 slice", {ST20_TYPE_SLICE_LEVEL, false, 1, false}},
      {"st20 rtp", {ST20_TYPE_RTP_LEVEL, false, 1, false}},
      {"st20 frame, dma", {ST20_TYPE_FRAME_LEVEL, false, 1, true}},
      {"st22 frame", {ST20_TYPE_FRAME_LEVEL, true, 1, false}},
      /* n = 2 fails rv_init_st22() with the DMA device already taken */
      {"st22 frame, dma", {ST20_TYPE_FRAME_LEVEL, true, 1, true}},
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
  const ut20_fault_case c = {(enum st20_type)ST20_TYPE_MAX, true, 1, false};
  ut_res_count n = {};

  EXPECT_LT(ut20_attach_fault(ctx_, &c, 0, &n), 0);
  EXPECT_GE(n.takes[UT_RES_MEM], 1);
  ExpectBalanced(n);
}

}  // namespace
