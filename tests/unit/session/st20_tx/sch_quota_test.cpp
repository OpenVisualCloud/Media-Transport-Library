/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * How many 1080p59 ST20 TX sessions the default scheduler quota holds: the quota over
 * what each charges. A frame-level session that gets the RL bulk of the Sapphire Rapids
 * tuning packs 24 a scheduler; every other one packs as without the tuning, slice level
 * and frame level 12, RTP level 8.
 *
 * Run: ./build_unit/tests/unit/UnitTest
 * --gtest_filter='St20TxSch*:St22TxSch*:St20TxAdmin*'
 */

#include <gtest/gtest.h>

#include <string>

#include "session/st20_tx_harness.h"

namespace {

int PerSch(const ut_txv_quota_case& c) {
  int bandwidth = static_cast<int>(st20_1080p59_yuv422_10bit_bandwidth_mps());
  int sch_quota = ut_txv_quota_tx1080p_per_sch() * bandwidth; /* dev_sch_init() */
  return sch_quota / ut_txv_quota_mbs(&c, bandwidth);
}

struct QuotaCase {
  const char* name;
  ut_txv_quota_case c;
  int off, on; /* the sessions a scheduler takes with the tuning off and on */
};

ut_txv_quota_case Frame() {
  ut_txv_quota_case c = {};
  c.type = ST20_TYPE_FRAME_LEVEL;
  return c;
}

ut_txv_quota_case With(ut_txv_quota_case c, void (*set)(ut_txv_quota_case*)) {
  set(&c);
  return c;
}

const QuotaCase kQuotaCases[] = {
    {"RlFrame", Frame(), 12, 24},
    /* an ST 2022-7 session charges a 1080p59 bandwidth on each of its two ports */
    {"RlRlFrame", With(Frame(), [](ut_txv_quota_case* c) { c->num_port = 2; }), 6, 12},
    {"RlTscFrame",
     With(Frame(),
          [](ut_txv_quota_case* c) {
            c->num_port = 2;
            c->way[1] = UT_TXV_PACING_TSC;
          }),
     6, 6},
    {"TscFrame",
     With(Frame(), [](ut_txv_quota_case* c) { c->way[0] = UT_TXV_PACING_TSC; }), 12, 12},
    {"TscNarrowFrame",
     With(Frame(), [](ut_txv_quota_case* c) { c->way[0] = UT_TXV_PACING_TSC_NARROW; }),
     12, 12},
    {"RlDisableBulkFrame",
     With(Frame(), [](ut_txv_quota_case* c) { c->disable_bulk = true; }), 12, 12},
    {"RlSlice",
     With(Frame(), [](ut_txv_quota_case* c) { c->type = ST20_TYPE_SLICE_LEVEL; }), 12,
     12},
    {"RlRtp", With(Frame(), [](ut_txv_quota_case* c) { c->type = ST20_TYPE_RTP_LEVEL; }),
     8, 8},
};

class St20TxSchQuotaTest : public ::testing::TestWithParam<QuotaCase> {};

TEST_P(St20TxSchQuotaTest, TuningOffPacksAsBefore) {
  ut_txv_quota_case c = GetParam().c;
  c.spr_tuning = false;
  EXPECT_EQ(GetParam().off, PerSch(c));
}

TEST_P(St20TxSchQuotaTest, TuningOnPacks24OnlyWithTheRlBulk) {
  ut_txv_quota_case c = GetParam().c;
  c.spr_tuning = true;
  EXPECT_EQ(GetParam().on, PerSch(c));
}

INSTANTIATE_TEST_SUITE_P(Sessions, St20TxSchQuotaTest, ::testing::ValuesIn(kQuotaCases),
                         [](const ::testing::TestParamInfo<QuotaCase>& info) {
                           return std::string(info.param.name);
                         });

/* a frame whose ring tv_attach() sizes to 16 or less never gets the RL bulk */
TEST(St20TxSchQuotaTinyTest, AFrameTooSmallForTheRlBulkChargesItsBandwidth) {
  constexpr int kMbs = 100;
  ut_txv_quota_case c = Frame();
  c.spr_tuning = true;
  c.width = 64;
  c.height = 64;
  EXPECT_EQ(kMbs, ut_txv_quota_mbs(&c, kMbs));
}

/* the quota halves for the frames tv_attach() gives the RL bulk, and only for those */
TEST(St20TxSchQuotaTinyTest, TheQuotaHalvesWhereTheAttachGivesTheRlBulk) {
  constexpr int kMbs = 100;
  ASSERT_EQ(ut_txv_init(), 0);
  for (uint32_t height = 1; height <= 16; height++) {
    SCOPED_TRACE(height);
    ut_txv_bulk_case b = {};
    b.spr_tuning = true;
    b.num_port = 1;
    b.way[0] = UT_TXV_PACING_RL;
    b.height = height;
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    unsigned int bulk = ut_txv_attach_bulk(ctx, &b);
    ut_txv_destroy(ctx);
    ut_txv_quota_case c = Frame();
    c.spr_tuning = true;
    c.height = height;
    EXPECT_EQ(bulk == 16 ? kMbs / 2 : kMbs, ut_txv_quota_mbs(&c, kMbs)) << bulk;
  }
}

/* a user data_quota_mbs_per_sch charges the bandwidth times the ports, tuning or not */
TEST(St20TxSchQuotaTinyTest, AUserQuotaChargesTheBandwidth) {
  constexpr int kMbs = 2000;
  for (bool spr_tuning : {false, true}) {
    ut_txv_quota_case c = Frame();
    c.spr_tuning = spr_tuning;
    c.user_quota = true;
    EXPECT_EQ(kMbs, ut_txv_quota_mbs(&c, kMbs));
    c.num_port = 2;
    EXPECT_EQ(2 * kMbs, ut_txv_quota_mbs(&c, kMbs));
    c.num_port = 1;
    c.type = ST20_TYPE_RTP_LEVEL;
    EXPECT_EQ(kMbs, ut_txv_quota_mbs(&c, kMbs));
  }
}

/* 720p50 at half its bandwidth passes the quota of more sessions than a scheduler has TX
 * video slots: the creates past the slots go to a second scheduler, none fails */
TEST(St20TxSchSlotTest, SessionsPastTheSlotsGoToTheNextScheduler) {
  ASSERT_EQ(ut_txv_init(), 0);
  constexpr int kSessions = 64;
  ut_txv_sch_pack r = {};
  ASSERT_EQ(0, ut_txv_sch_pack_720p50(true, kSessions, &r));
  const int q = r.session_quota_mbs;
  const int on_sch[] = {60, kSessions - 60, 0, 0};
  for (int i = 0; i < 4; i++) {
    SCOPED_TRACE(i);
    EXPECT_EQ(on_sch[i], r.created[i].sessions);
    EXPECT_EQ(on_sch[i] * q, r.created[i].quota_mbs);
    EXPECT_EQ(on_sch[i], r.created[i].refs);
    EXPECT_EQ(0, r.put[i].quota_mbs);
    EXPECT_EQ(0, r.put[i].refs);
  }
}

TEST(St20TxSchSlotTest, TheQuotaStillSplitsWithTheTuningOff) {
  ASSERT_EQ(ut_txv_init(), 0);
  constexpr int kSessions = 64;
  ut_txv_sch_pack r = {};
  ASSERT_EQ(0, ut_txv_sch_pack_720p50(false, kSessions, &r));
  EXPECT_LT(r.created[0].sessions, 60);
  int sessions = 0;
  for (const ut_txv_sch_load& l : r.created) sessions += l.sessions;
  EXPECT_EQ(kSessions, sessions);
}

/* A session packed at half its bandwidth whose RL training falls back is charged its full
 * quota: the sessions after it pack as with bulk 4, and the frees leave nothing. */
struct FallbackCase {
  const char* name;
  int num_port;
  int per_sch; /* of the default quota at bulk 4 */
};

class St20TxSchRlFallbackTest : public ::testing::TestWithParam<FallbackCase> {};

TEST_P(St20TxSchRlFallbackTest, ATrainingFallbackChargesTheFullQuota) {
  ASSERT_EQ(ut_txv_init(), 0);
  const int per_sch = GetParam().per_sch;
  ut_txv_rl_fallback_case c = {};
  c.num_port = GetParam().num_port;
  c.sessions = per_sch + 1;
  ut_txv_rl_fallback r = {};
  ASSERT_EQ(0, ut_txv_sch_pack_rl_fallback(&c, &r));
  const int full = r.full_quota_mbs[1];
  ASSERT_LT(r.half_quota_mbs[1], full);
  EXPECT_EQ(r.full_quota_mbs[0], r.quota_mbs[0]);
  EXPECT_EQ(per_sch, r.created[0].sessions);
  EXPECT_EQ(r.full_quota_mbs[0] + (per_sch - 1) * full, r.created[0].quota_mbs);
  EXPECT_EQ(1, r.created[1].sessions);
  EXPECT_EQ(full, r.created[1].quota_mbs);
  for (int i = 0; i < 4; i++) {
    SCOPED_TRACE(i);
    EXPECT_EQ(0, r.freed[i].quota_mbs);
    EXPECT_EQ(0, r.freed[i].refs);
  }
}

INSTANTIATE_TEST_SUITE_P(Sessions, St20TxSchRlFallbackTest,
                         ::testing::Values(FallbackCase{"Rl", 1, 12},
                                           FallbackCase{"RlRl", 2, 6}),
                         [](const ::testing::TestParamInfo<FallbackCase>& info) {
                           return std::string(info.param.name);
                         });

/* a scheduler with less than the rest left keeps the session at the half it took */
TEST(St20TxSchRlFallbackShortTest, ASchedulerShortOfTheRestKeepsTheHalf) {
  ASSERT_EQ(ut_txv_init(), 0);
  ut_txv_rl_fallback_case c = {};
  c.num_port = 1;
  c.sessions = 1;
  c.short_of_full = true;
  ut_txv_rl_fallback r = {};
  ASSERT_EQ(0, ut_txv_sch_pack_rl_fallback(&c, &r));
  EXPECT_EQ(r.half_quota_mbs[0], r.quota_mbs[0]);
  EXPECT_EQ(0, r.sch[0]);
  EXPECT_EQ(2, r.created[0].refs);
  EXPECT_LE(r.created[0].quota_mbs, r.limit_mbs);
  EXPECT_EQ(0, r.freed[0].quota_mbs);
  EXPECT_EQ(0, r.freed[0].refs);
}

/* one that is its scheduler's only charge tops up past the limit, as a first request
 * does, so a session after it goes to another scheduler: 8K59.94 on the default quota,
 * and 1080p59 on a limit under its full quota, its rest not its half */
struct AloneCase {
  const char* name;
  uint32_t width, height;
  int limit_mbs;
};

class St20TxSchRlFallbackAloneTest : public ::testing::TestWithParam<AloneCase> {};

TEST_P(St20TxSchRlFallbackAloneTest, ASessionAloneTopsUpPastTheLimit) {
  ASSERT_EQ(ut_txv_init(), 0);
  ut_txv_rl_fallback_case c = {};
  c.num_port = 1;
  c.sessions = 2;
  c.width = GetParam().width;
  c.height = GetParam().height;
  c.limit_mbs = GetParam().limit_mbs;
  ut_txv_rl_fallback r = {};
  ASSERT_EQ(0, ut_txv_sch_pack_rl_fallback(&c, &r));
  ASSERT_GT(r.full_quota_mbs[0], r.limit_mbs);
  ASSERT_LT(r.half_quota_mbs[0], r.limit_mbs);
  EXPECT_EQ(r.full_quota_mbs[0], r.quota_mbs[0]);
  EXPECT_EQ(r.full_quota_mbs[0], r.created[0].quota_mbs);
  EXPECT_EQ(1, r.created[0].sessions);
  EXPECT_EQ(1, r.sch[1]);
  EXPECT_EQ(r.full_quota_mbs[1], r.quota_mbs[1]);
  for (int i = 0; i < 2; i++) {
    SCOPED_TRACE(i);
    EXPECT_EQ(0, r.freed[i].quota_mbs);
    EXPECT_EQ(0, r.freed[i].refs);
  }
}

INSTANTIATE_TEST_SUITE_P(Sessions, St20TxSchRlFallbackAloneTest,
                         ::testing::Values(AloneCase{"Uhd8k", 7680, 4320, 0},
                                           AloneCase{"Low1080p", 1920, 1080, 2000}),
                         [](const ::testing::TestParamInfo<AloneCase>& info) {
                           return std::string(info.param.name);
                         });

TEST(St22TxSchSlotTest, ACreatePastTheSlotsOfSt20GoesToTheNextScheduler) {
  ASSERT_EQ(ut_txv_init(), 0);
  ut_txv_sch_load load[2] = {};
  EXPECT_EQ(1, ut_txv_st22_create_sch(load, 2));
  EXPECT_EQ(1, load[0].refs);
  EXPECT_EQ(0, load[1].refs);
  EXPECT_EQ(0, load[1].quota_mbs);
}

/* a target with no free slot is refunded and the next one takes the session */
TEST(St20TxAdminMigrateTest, ATargetWithNoFreeSlotPassesToTheNext) {
  ASSERT_EQ(ut_txv_init(), 0);
  ut_admin_migrate r = {};
  ASSERT_EQ(0, ut_admin_tx_video_migrate(false, &r));
  const int q = r.session_quota_mbs;
  EXPECT_EQ(0, r.ret);
  EXPECT_TRUE(r.migrated);
  EXPECT_EQ(2, r.sch);
  EXPECT_EQ(q, r.load[0].quota_mbs);
  EXPECT_EQ(1, r.load[0].refs);
  EXPECT_EQ(q, r.load[1].quota_mbs);
  EXPECT_EQ(1, r.load[1].refs);
  EXPECT_EQ(q, r.load[2].quota_mbs);
  EXPECT_EQ(1, r.load[2].refs);
}

TEST(St20TxAdminMigrateTest, NoFreeSlotAnywhereLeavesTheSessionAndItsQuota) {
  ASSERT_EQ(ut_txv_init(), 0);
  ut_admin_migrate r = {};
  ASSERT_EQ(0, ut_admin_tx_video_migrate(true, &r));
  const int q = r.session_quota_mbs;
  EXPECT_LT(r.ret, 0);
  EXPECT_FALSE(r.migrated);
  EXPECT_EQ(0, r.sch);
  EXPECT_EQ(2 * q, r.load[0].quota_mbs);
  EXPECT_EQ(2, r.load[0].refs);
  EXPECT_EQ(q, r.load[1].quota_mbs);
  EXPECT_EQ(1, r.load[1].refs);
}

}  // namespace
