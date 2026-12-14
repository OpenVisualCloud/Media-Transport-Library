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

}  // namespace
