/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The failure paths of tv_attach(): whichever allocation, pool, ring, queue, pad or RTCP
 * object fails, attach returns the error and tv_uinit() gives back each resource the
 * steps before took, once; and the slot attaches again afterwards.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St20TxAttachFails.*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "common/ut_fault.h"
#include "session/st20_tx_harness.h"

namespace {

struct Case {
  const char* name;
  ut_txv_fault_case c;
};

void ExpectBalanced(const ut_res_count& n) {
  int k = ut_res_unbalanced(&n);
  EXPECT_EQ(k, -1) << ut_res_name(k) << " takes " << (k < 0 ? 0 : n.takes[k]) << " gives "
                   << (k < 0 ? 0 : n.gives[k]) << " strays " << (k < 0 ? 0 : n.strays[k]);
  EXPECT_EQ(n.heap_elems, 0);
  EXPECT_EQ(n.heap_bytes, 0);
}

TEST(St20TxAttachFails, EachStepFreesWhatItTook) {
  const Case cases[] = {
      {"st20 frame", {UT_TXV_ATTACH_ST20_FRAME, 1, false, false, false, false}},
      {"st20 frame, 2 ports, rtcp, copy pool",
       {UT_TXV_ATTACH_ST20_FRAME, 2, true, false, true, false}},
      {"st20 frame, rl trim pads",
       {UT_TXV_ATTACH_ST20_FRAME, 1, false, true, false, false}},
      {"st22 frame", {UT_TXV_ATTACH_ST22_FRAME, 1, false, false, false, false}},
      {"rtp, 2 ports", {UT_TXV_ATTACH_ST20_RTP, 2, false, false, false, false}},
  };

  ASSERT_EQ(ut_txv_init(), 0);
  for (const Case& k : cases) {
    SCOPED_TRACE(k.name);
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_res_count full = {};
    ASSERT_EQ(ut_txv_attach_fault(ctx, &k.c, 0, &full), 0);
    ExpectBalanced(full);
    EXPECT_EQ(full.takes[UT_RES_TXQ], k.c.num_port);
    EXPECT_GE(full.takes[UT_RES_PAD], k.c.num_port);

    for (int n = 1; n <= full.calls; n++) {
      SCOPED_TRACE(n);
      ut_res_count failed = {}, again = {};
      EXPECT_LT(ut_txv_attach_fault(ctx, &k.c, n, &failed), 0);
      EXPECT_EQ(failed.calls, n); /* no step runs past the failed one */
      ExpectBalanced(failed);
      EXPECT_EQ(ut_txv_attach_fault(ctx, &k.c, 0, &again), 0);
      EXPECT_EQ(again.calls, full.calls);
      ExpectBalanced(again);
    }
    ut_txv_destroy(ctx);
  }
}

/* a failed rl training paces tsc under auto, and fails the attach of rl the user asked
 * for, which gives back all it took */
TEST(St20TxAttachFails, ExplicitRlFailedTrainingFailsTheAttach) {
  const ut_txv_fault_case c = {UT_TXV_ATTACH_ST20_FRAME, 1, false, true, false, true};

  ASSERT_EQ(ut_txv_init(), 0);
  ut_txv_ctx* ctx = ut_txv_create();
  ASSERT_NE(ctx, nullptr);
  ut_res_count automatic = {}, asked = {};
  EXPECT_EQ(ut_txv_attach_fault(ctx, &c, 0, &automatic), 0);
  ExpectBalanced(automatic);
  ut_txv_set_user_pacing_way(ctx, UT_TXV_PACING_RL);
  EXPECT_EQ(ut_txv_attach_fault(ctx, &c, 0, &asked), -ETIMEDOUT);
  ExpectBalanced(asked);
  ut_txv_destroy(ctx);
}

}  // namespace
