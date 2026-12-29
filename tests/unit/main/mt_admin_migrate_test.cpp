/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The admin thread moves a CPU-busy video session by the quota its handle holds. A
 * create publishes the session on its scheduler before it stores that handle, so the
 * admin takes a session as the one to move only once it has its handle.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*MtAdminMigrateTest*'
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <string>
#include <tuple>

#include "session/st20_tx_harness.h"

namespace {

using MigrateCase = std::tuple<bool, enum ut_admin_handle>;

class MtAdminMigrateTest : public testing::TestWithParam<MigrateCase> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
  }
};

TEST_P(MtAdminMigrateTest, BusySessionIsPickedOnlyWithItsHandle) {
  const bool rx = std::get<0>(GetParam());
  const enum ut_admin_handle handle = std::get<1>(GetParam());
  bool picked = false;

  EXPECT_EQ(0, ut_admin_video_migrate_busy(rx, handle, &picked));
  EXPECT_EQ(handle != UT_ADMIN_NO_HANDLE, picked);
}

std::string MigrateCaseName(const testing::TestParamInfo<MigrateCase>& info) {
  const enum ut_admin_handle handle = std::get<1>(info.param);
  return std::string(std::get<0>(info.param) ? "Rx" : "Tx") +
         (handle == UT_ADMIN_NO_HANDLE     ? "NoHandle"
          : handle == UT_ADMIN_ST20_HANDLE ? "St20Handle"
                                           : "St22Handle");
}

INSTANTIATE_TEST_SUITE_P(Sessions, MtAdminMigrateTest,
                         testing::Combine(testing::Bool(),
                                          testing::Values(UT_ADMIN_NO_HANDLE,
                                                          UT_ADMIN_ST20_HANDLE,
                                                          UT_ADMIN_ST22_HANDLE)),
                         MigrateCaseName);

/* the session the scan picked may be freed before the move, and a new one take its slot,
 * at the same address too */
using ReplacedCase = std::tuple<bool, enum ut_admin_replace>;

class MtAdminMigrateReplacedTest : public testing::TestWithParam<ReplacedCase> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
  }
};

TEST_P(MtAdminMigrateReplacedTest, ASessionReplacedInItsSlotStaysWhereItIs) {
  ut_admin_replaced r = {};

  ASSERT_EQ(0, ut_admin_video_migrate_replaced(std::get<0>(GetParam()),
                                               std::get<1>(GetParam()), &r));

  EXPECT_LT(r.ret, 0);
  EXPECT_FALSE(r.migrated);
  EXPECT_TRUE(r.slot_kept);
  EXPECT_FALSE(r.moved);
  EXPECT_EQ(0, r.to_quota_mbs);
}

std::string ReplacedCaseName(const testing::TestParamInfo<ReplacedCase>& info) {
  const enum ut_admin_replace how = std::get<1>(info.param);
  return std::string(std::get<0>(info.param) ? "Rx" : "Tx") +
         (how == UT_ADMIN_REPLACE_OTHER         ? "OtherSession"
          : how == UT_ADMIN_REPLACE_NO_HANDLE   ? "SameAddressNoHandle"
          : how == UT_ADMIN_REPLACE_OTHER_QUOTA ? "SameAddressOtherQuota"
                                                : "SameAddressNoMigrate");
}

INSTANTIATE_TEST_SUITE_P(Sessions, MtAdminMigrateReplacedTest,
                         testing::Combine(testing::Bool(),
                                          testing::Values(UT_ADMIN_REPLACE_OTHER,
                                                          UT_ADMIN_REPLACE_NO_HANDLE,
                                                          UT_ADMIN_REPLACE_OTHER_QUOTA)),
                         ReplacedCaseName);

/* ST20_RX_FLAG_DISABLE_MIGRATE is RX only */
INSTANTIATE_TEST_SUITE_P(RxOptOut, MtAdminMigrateReplacedTest,
                         testing::Values(ReplacedCase{true, UT_ADMIN_REPLACE_NO_MIGRATE}),
                         ReplacedCaseName);

/* as on TX, a target with no free slot gets its quota back */
TEST(MtAdminMigrateNoSlotTest, AnRxSessionWithNoFreeSlotToMoveToKeepsItsScheduler) {
  ASSERT_EQ(ut_txv_init(), 0);
  ut_admin_replaced r = {};

  ASSERT_EQ(0, ut_admin_video_migrate_replaced(true, UT_ADMIN_REPLACE_NONE, &r));

  EXPECT_EQ(-ENOSPC, r.ret);
  EXPECT_FALSE(r.migrated);
  EXPECT_TRUE(r.slot_kept);
  EXPECT_FALSE(r.moved);
  EXPECT_EQ(0, r.to_quota_mbs);
}

/* the move may come between the free's read of the scheduler and its lock: the free then
 * takes the session off the scheduler it is on now, which gets its quota back */
class MtAdminMigrateFreeTest : public testing::TestWithParam<enum ut_admin_free> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
  }
};

TEST_P(MtAdminMigrateFreeTest, AFreeThatRacesTheMoveFreesTheSessionWhereItWent) {
  ut_admin_freed r = {};

  ASSERT_EQ(0, ut_admin_video_free(GetParam(), false, &r));

  EXPECT_EQ(0, r.ret);
  EXPECT_FALSE(r.attached);
  EXPECT_EQ(0, r.from_puts);
  EXPECT_EQ(1, r.to_puts);
}

/* a free that finds no session to detach reports it, and takes nothing apart */
TEST_P(MtAdminMigrateFreeTest, AFreeThatDetachesNothingKeepsTheHandle) {
  ut_admin_freed r = {};

  ASSERT_EQ(0, ut_admin_video_free(GetParam(), true, &r));

  EXPECT_LT(r.ret, 0);
  EXPECT_EQ(0, r.from_puts);
  EXPECT_TRUE(r.handle_kept);
}

std::string FreeCaseName(const testing::TestParamInfo<enum ut_admin_free>& info) {
  switch (info.param) {
    case UT_ADMIN_FREE_ST20_TX:
      return "St20Tx";
    case UT_ADMIN_FREE_ST22_TX:
      return "St22Tx";
    case UT_ADMIN_FREE_ST20_RX:
      return "St20Rx";
    case UT_ADMIN_FREE_ST22_RX:
      return "St22Rx";
  }
  return "Unknown";
}

INSTANTIATE_TEST_SUITE_P(Sessions, MtAdminMigrateFreeTest,
                         testing::Values(UT_ADMIN_FREE_ST20_TX, UT_ADMIN_FREE_ST22_TX,
                                         UT_ADMIN_FREE_ST20_RX, UT_ADMIN_FREE_ST22_RX),
                         FreeCaseName);

}  // namespace
