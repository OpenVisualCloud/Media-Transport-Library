/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The bulk tv_attach() picks: 16 for an all-RL ST20 frame-level session with the
 * Sapphire Rapids tuning on, 4 for any other, 1 with ST20_TX_FLAG_DISABLE_BULK or TSC
 * narrow pacing.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxBulk*'
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <string>

#include "session/st20_tx_harness.h"

namespace {

ut_txv_bulk_case Rl1() {
  ut_txv_bulk_case c = {};
  c.num_port = 1;
  c.way[0] = UT_TXV_PACING_RL;
  return c;
}

struct BulkCase {
  const char* name;
  ut_txv_bulk_case c;
  unsigned int bulk_off; /* the tuning off */
  unsigned int bulk_on;
};

ut_txv_bulk_case With(ut_txv_bulk_case c, void (*set)(ut_txv_bulk_case*)) {
  set(&c);
  return c;
}

const BulkCase kBulkCases[] = {
    {"RlFrame", Rl1(), 4, 16},
    {"RlRlFrame",
     With(Rl1(),
          [](ut_txv_bulk_case* c) {
            c->num_port = 2;
            c->way[1] = UT_TXV_PACING_RL;
          }),
     4, 16},
    {"RlTscFrame",
     With(Rl1(),
          [](ut_txv_bulk_case* c) {
            c->num_port = 2;
            c->way[1] = UT_TXV_PACING_TSC;
          }),
     4, 4},
    {"TscFrame", With(Rl1(), [](ut_txv_bulk_case* c) { c->way[0] = UT_TXV_PACING_TSC; }),
     4, 4},
    {"TscNarrowFrame",
     With(Rl1(), [](ut_txv_bulk_case* c) { c->way[0] = UT_TXV_PACING_TSC_NARROW; }), 1,
     1},
    /* a slice-level bulk waits for the lines of all its pkts */
    {"RlSlice", With(Rl1(), [](ut_txv_bulk_case* c) { c->slice_level = true; }), 4, 4},
    {"RlRtp", With(Rl1(), [](ut_txv_bulk_case* c) { c->rtp_level = true; }), 4, 4},
    {"RlSt22", With(Rl1(), [](ut_txv_bulk_case* c) { c->st22 = true; }), 4, 4},
    {"RlDisableBulk", With(Rl1(), [](ut_txv_bulk_case* c) { c->disable_bulk = true; }), 1,
     1},
    /* 31 pkts: a 16-entry ring holds 15 */
    {"RlFrame31Pkts", With(Rl1(), [](ut_txv_bulk_case* c) { c->height = 8; }), 4, 4},
    /* 35 pkts: a 32-entry ring holds 31 */
    {"RlFrame35Pkts", With(Rl1(), [](ut_txv_bulk_case* c) { c->height = 9; }), 4, 16},
};

class St20TxBulkAttachTest : public ::testing::TestWithParam<BulkCase> {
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

TEST_P(St20TxBulkAttachTest, TuningOffKeepsBulk4) {
  ut_txv_bulk_case c = GetParam().c;
  c.spr_tuning = false;
  EXPECT_EQ(GetParam().bulk_off, ut_txv_attach_bulk(ctx_, &c));
}

TEST_P(St20TxBulkAttachTest, TuningOnPicksTheBulkOfItsPacingAndType) {
  ut_txv_bulk_case c = GetParam().c;
  c.spr_tuning = true;
  EXPECT_EQ(GetParam().bulk_on, ut_txv_attach_bulk(ctx_, &c));
}

INSTANTIATE_TEST_SUITE_P(Sessions, St20TxBulkAttachTest, ::testing::ValuesIn(kBulkCases),
                         [](const ::testing::TestParamInfo<BulkCase>& info) {
                           return std::string(info.param.name);
                         });

class St20TxBulkTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  unsigned int PoolN(bool spr_tuning) {
    ut_txv_ctx* ctx = ut_txv_create();
    ut_txv_bulk_case c = Rl1();
    c.deep = true;
    c.spr_tuning = spr_tuning;
    EXPECT_EQ(spr_tuning ? 16u : 4u, ut_txv_attach_bulk(ctx, &c));
    unsigned int n = ut_txv_first_pool_n(ctx);
    ut_txv_destroy(ctx);
    return n;
  }
  ut_txv_ctx* ctx_ = nullptr;
};

/* a ring short of a bulk refuses every one, and the session sends nothing */
TEST_F(St20TxBulkTest, TheBuilderRingOfASmallFrameTakesABulk) {
  for (uint32_t pkts = 1; pkts <= 9; pkts++) {
    for (bool disable_bulk : {false, true}) {
      SCOPED_TRACE(testing::Message() << pkts << " pkts, bulk off " << disable_bulk);
      ut_txv_ctx* ctx = ut_txv_create();
      ASSERT_NE(ctx, nullptr);
      ut_txv_bulk_case c = Rl1();
      c.way[0] = UT_TXV_PACING_TSC;
      c.disable_bulk = disable_bulk;
      c.width = pkts * 504; /* 1260 bytes, one BPM pkt */
      c.height = 1;
      unsigned int bulk = ut_txv_attach_bulk(ctx, &c);
      EXPECT_EQ(disable_bulk ? 1u : 4u, bulk);
      EXPECT_GE(ut_txv_builder_ring_room(ctx), bulk);
      ut_txv_destroy(ctx);
    }
  }
}

/* 64x32 in 5 pkts and 16x8 in 1, through the builder and transmitter to the NIC ring */
TEST_F(St20TxBulkTest, TheFramesOfASmallPictureLeave) {
  constexpr uint64_t kStepNs = 10000;
  constexpr uint64_t kRunNs = 200000000; /* 12 periods of 59.94 fps */
  const struct {
    uint32_t width, height;
    int pkts;
  } kPictures[] = {{64, 32, 5}, {16, 8, 1}};
  for (const auto& p : kPictures) {
    SCOPED_TRACE(testing::Message() << p.width << "x" << p.height);
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_pipe_case c = {};
    c.width = p.width;
    c.height = p.height;
    c.frames_cnt = 3;
    c.num_port = 1;
    c.copy = true;
    c.nb_tx_desc[0] = 512;
    c.free_thresh = 32;
    ASSERT_EQ(0, ut_txv_pipe_setup(ctx, &c));
    ASSERT_EQ(p.pkts, ut_txv_pipe_total_pkts(ctx));
    ut_txv_pipe_mark(ctx);
    ut_txv_pipe_run(ctx, kRunNs, kStepNs);
    EXPECT_GE(ut_txv_pipe_accepted(ctx, 0), 10u * p.pkts);
    EXPECT_EQ(0, ut_txv_pipe_teardown(ctx));
    ut_txv_destroy(ctx);
  }
}

/* with a bulk of 1, by the flag or by TSC narrow, the builder is at most 2 frames ahead
 * of the NIC, also when a frame is a few pkts: each frame more is a frame period of
 * latency for the app */
TEST_F(St20TxBulkTest, WithoutBulkFewSmallFramesAreTakenEarly) {
  constexpr uint64_t kStepNs = 10000;
  constexpr int kSteps = 20000; /* 12 periods of 59.94 fps */
  for (uint32_t i = 0; i < 18; i++) {
    const uint32_t pkts = i / 2 + 1;
    const bool narrow = i % 2;
    SCOPED_TRACE(testing::Message() << pkts << " pkts, TSC narrow " << narrow);
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_pipe_case c = {};
    c.width = pkts * 504; /* 1260 bytes, one BPM pkt */
    c.height = 1;
    c.frames_cnt = 8;
    c.num_port = 1;
    c.copy = true;
    c.nb_tx_desc[0] = 512;
    c.free_thresh = 32;
    c.disable_bulk = !narrow;
    c.tsc_narrow = narrow;
    ASSERT_EQ(0, ut_txv_pipe_setup(ctx, &c));
    ut_txv_pipe_mark(ctx);
    uint64_t ahead = 0;
    for (int step = 0; step < kSteps; step++) {
      ut_txv_pipe_run(ctx, kStepNs, kStepNs);
      ahead = std::max(
          ahead, ut_txv_pipe_frames_asked(ctx) - ut_txv_pipe_accepted(ctx, 0) / pkts);
    }
    EXPECT_LE(ahead, 2u);
    EXPECT_GE(ut_txv_pipe_accepted(ctx, 0), 10u * pkts);
    EXPECT_EQ(0, ut_txv_pipe_teardown(ctx));
    ut_txv_destroy(ctx);
  }
}

/* a deep RL pool holds the transmitter's two bulks: 12 more pkts each at 16 */
TEST_F(St20TxBulkTest, DeepRlPoolsHoldTwoRlBulks) {
  EXPECT_EQ(PoolN(false) + 2 * (16 - 4), PoolN(true));
}

TEST_F(St20TxBulkTest, TrainedRlKeepsTheRlBulk) {
  ASSERT_EQ(0, ut_txv_init_rl_pacing_bulk(ctx_, true, false));

  EXPECT_EQ(UT_TXV_PACING_RL, ut_txv_session_pacing_way(ctx_, 0));
  EXPECT_EQ(16u, ut_txv_bulk(ctx_));
}

TEST_F(St20TxBulkTest, TrainedRlWithTheTuningOffKeepsBulk4) {
  ASSERT_EQ(0, ut_txv_init_rl_pacing_bulk(ctx_, false, false));

  EXPECT_EQ(UT_TXV_PACING_RL, ut_txv_session_pacing_way(ctx_, 0));
  EXPECT_EQ(4u, ut_txv_bulk(ctx_));
}

/* TSC spends bulk - 1 of the narrow vrx: the 3 of the TSC bulk, as with the tuning off */
TEST_F(St20TxBulkTest, RlFallingBackToTscTakesTheTscBulk) {
  ut_txv_ctx* off = ut_txv_create();
  ASSERT_NE(off, nullptr);
  ASSERT_EQ(0, ut_txv_init_rl_pacing_bulk(off, false, true));
  ASSERT_EQ(0, ut_txv_init_rl_pacing_bulk(ctx_, true, true));

  EXPECT_EQ(UT_TXV_PACING_TSC, ut_txv_session_pacing_way(ctx_, 0));
  EXPECT_EQ(4u, ut_txv_bulk(ctx_));
  EXPECT_EQ(ut_txv_pacing_vrx(off), ut_txv_pacing_vrx(ctx_));
  EXPECT_EQ(4u, ut_txv_bulk(off));
  ut_txv_destroy(off);
}

/* tv_rl_sawtooth_ns() takes a bulk's slice of 4, as its pads follow those slices: the
 * RL plan of a session is the same at bulk 16 as at bulk 4 */
TEST_F(St20TxBulkTest, TheRlBulkKeepsTheRlPlanOfBulk4) {
  ut_txv_ctx* off = ut_txv_create();
  ASSERT_NE(off, nullptr);
  ASSERT_EQ(0, ut_txv_init_rl_pacing_bulk(off, false, false));
  ASSERT_EQ(0, ut_txv_init_rl_pacing_bulk(ctx_, true, false));
  ASSERT_EQ(4u, ut_txv_bulk(off));
  ASSERT_EQ(16u, ut_txv_bulk(ctx_));

  EXPECT_EQ(ut_txv_rl_absorb(off, 0), ut_txv_rl_absorb(ctx_, 0));
  EXPECT_EQ(ut_txv_rl_vrx_budget(off, 0), ut_txv_rl_vrx_budget(ctx_, 0));
  ut_txv_destroy(off);
}

}  // namespace
