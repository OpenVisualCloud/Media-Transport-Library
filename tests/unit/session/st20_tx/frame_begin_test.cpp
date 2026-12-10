/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins the frame begin of the st20 and st22 frame-level builders: what a builder visit
 * reports and counts when the app has no frame, hands over one still in use, one past
 * the session's frames or one whose meta is too large, and when it hands over a good one.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxFrameBegin*'
 */

#include <gtest/gtest.h>

#include <string>

#include "common/ut_known_bug.h"
#include "mtl_sch_api.h"
#include "session/st20_tx_harness.h"
#include "st2110/st_err.h"

namespace {

struct BeginFormat {
  const char* name;
  bool st22;
  int busy;
  int in_use;
  int bad_meta;
};

const BeginFormat kFormats[] = {
    {"St20", false, STI_FRAME_APP_GET_FRAME_BUSY, STI_FRAME_APP_ERR_TX_FRAME,
     STI_FRAME_APP_ERR_USER_META},
    {"St22", true, STI_ST22_APP_GET_FRAME_BUSY, STI_ST22_APP_ERR_TX_FRAME,
     STI_ST22_APP_GET_FRAME_ERR_SIZE},
};

class St20TxFrameBeginTest : public ::testing::TestWithParam<BeginFormat> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  ut_txv_begin_out run(ut_txv_begin_app app, int visits) {
    ut_txv_begin_out out;
    EXPECT_EQ(0, ut_txv_run_frame_begin(ctx_, GetParam().st22, app, visits, &out));
    return out;
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_P(St20TxFrameBeginTest, NoAppFrameCountsBusyOnceAndWaits) {
  ut_txv_begin_out out = run(UT_TXV_BEGIN_BUSY, 2);
  EXPECT_EQ(MTL_TASKLET_ALL_DONE, out.visit_ret);
  EXPECT_EQ(-GetParam().busy, out.ret_code);
  EXPECT_EQ(2, out.next_calls);
  EXPECT_EQ(1u, out.user_busy);
  EXPECT_FALSE(out.sending);
}

TEST_P(St20TxFrameBeginTest, FrameInUseIsRefusedAndNotTaken) {
  ut_txv_begin_out out = run(UT_TXV_BEGIN_IN_USE, 1);
  EXPECT_EQ(MTL_TASKLET_ALL_DONE, out.visit_ret);
  EXPECT_EQ(-GetParam().in_use, out.ret_code);
  EXPECT_EQ(1, out.refcnt);
  EXPECT_EQ(0, out.done_calls);
  EXPECT_FALSE(out.sending);
}

TEST_P(St20TxFrameBeginTest, MetaTooLargeIsRefused) {
  ut_txv_begin_out out = run(UT_TXV_BEGIN_BAD_META, 1);
  EXPECT_EQ(MTL_TASKLET_ALL_DONE, out.visit_ret);
  EXPECT_EQ(-GetParam().bad_meta, out.ret_code);
  EXPECT_EQ(0, out.refcnt);
  EXPECT_EQ(0u, out.user_meta_cnt);
  EXPECT_FALSE(out.sending);
  /* st22 hands the refused codestream back to the app, st20 keeps the frame index */
  EXPECT_EQ(GetParam().st22 ? 1 : 0, out.done_calls);
  if (GetParam().st22) {
    EXPECT_EQ(0, out.done_idx);
  }
}

TEST_P(St20TxFrameBeginTest, GoodFrameIsTakenAndCounted) {
  ut_txv_begin_out out = run(UT_TXV_BEGIN_OK, 1);
  EXPECT_EQ(MTL_TASKLET_HAS_PENDING, out.visit_ret);
  EXPECT_EQ(0, out.ret_code);
  EXPECT_EQ(1, out.next_calls);
  EXPECT_EQ(0u, out.user_busy);
  EXPECT_EQ(1u, out.first_field);
  EXPECT_EQ(0u, out.second_field);
  if (GetParam().st22) {
    /* st22 builds the codestream from the next visit on */
    EXPECT_TRUE(out.sending);
    EXPECT_EQ(1, out.refcnt);
  } else {
    EXPECT_EQ(1u, out.user_meta_cnt);
  }
}

/* with tasklet time measure, the longest get_next_frame() call of the app is kept for the
 * stats dump; without it the app is not timed */
TEST_P(St20TxFrameBeginTest, MeasuredAppCallKeepsItsDuration) {
  ut_txv_set_time_measure(ctx_, true, 7000);
  EXPECT_EQ(7u, run(UT_TXV_BEGIN_OK, 1).max_next_frame_us);
}

TEST_P(St20TxFrameBeginTest, UnmeasuredAppCallIsNotTimed) {
  ut_txv_set_time_measure(ctx_, false, 7000);
  EXPECT_EQ(0u, run(UT_TXV_BEGIN_OK, 1).max_next_frame_us);
}

/* An app frame index past the session's frames must be refused like a frame in use.
 * Bug: tv_st20_frame_begin() and tv_st22_frame_begin() index s->st20_frames[] with the
 * app's next_frame_idx unchecked, so they take the free frame the harness puts past the
 * session's one. ASan sees nothing: the read stays inside the harness's frames. */
TEST_P(St20TxFrameBeginTest, FrameIndexOutOfRangeIsRefused) {
  UT_KNOWN_BUG("the frame begin takes the app's frame index unchecked");
  ut_txv_begin_out out = run(UT_TXV_BEGIN_BAD_IDX, 1);
  EXPECT_EQ(MTL_TASKLET_ALL_DONE, out.visit_ret);
  EXPECT_EQ(-GetParam().in_use, out.ret_code);
  EXPECT_EQ(0, out.past_refcnt);
  EXPECT_FALSE(out.sending);
  EXPECT_EQ(0, out.done_calls);
}

INSTANTIATE_TEST_SUITE_P(Formats, St20TxFrameBeginTest, ::testing::ValuesIn(kFormats),
                         [](const ::testing::TestParamInfo<BeginFormat>& info) {
                           return std::string(info.param.name);
                         });

}  // namespace
