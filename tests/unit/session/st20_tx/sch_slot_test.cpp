/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The TX video scheduler pick and the admin migration need a free TX video slot
 * (ST_SCH_MAX_TX_VIDEO_SESSIONS) as well as the quota.
 *
 * Run: ./build_unit/tests/unit/UnitTest
 * --gtest_filter='St20TxSch*:St22TxSch*:St20TxAdmin*'
 */

#include <gtest/gtest.h>

#include "session/st20_tx_harness.h"

namespace {

/* 640x480p59.94 passes the default quota of more sessions than a scheduler has TX video
 * slots: the creates past the slots go to a second scheduler, none fails */
TEST(St20TxSchSlotTest, SessionsPastTheSlotsGoToTheNextScheduler) {
  ASSERT_EQ(ut_txv_init(), 0);
  constexpr int kSessions = 64;
  ut_txv_sch_pack r = {};
  ASSERT_EQ(0, ut_txv_sch_pack_480p59(kSessions, &r));
  const int q = r.session_quota_mbs;
  ASSERT_GE(r.limit_mbs / q, kSessions);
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

/* through st20_tx_create(): its attach runs on scheduler 1, and scheduler 0 keeps only
 * the quota of its own sessions */
TEST(St20TxSchSlotTest, ACreatePastTheSlotsGoesToTheNextScheduler) {
  ASSERT_EQ(ut_txv_init(), 0);
  ut_txv_sch_load load[2] = {};
  EXPECT_EQ(1, ut_txv_st20_create_sch(load, 2));
  EXPECT_EQ(1, load[0].refs);
  EXPECT_EQ(0, load[1].refs);
  EXPECT_EQ(0, load[1].quota_mbs);
}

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
