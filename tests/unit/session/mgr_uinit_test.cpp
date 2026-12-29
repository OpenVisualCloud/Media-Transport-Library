/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * A manager that goes away with a session still attached frees it. The slot lock is not
 * recursive: a detach that takes it again hangs.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*MgrUinitTest*'
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include <string>

#include "session/mgr_uinit_harness.h"

namespace {

class MgrUinitTest : public ::testing::TestWithParam<ut_mgr_family> {
 protected:
  void SetUp() override {
    /* a fork shares the heap of DPDK, which --no-huge maps shared, and a child killed in
     * a hang leaves it broken: the child runs the test binary anew */
    testing::GTEST_FLAG(death_test_style) = "threadsafe";
    ASSERT_EQ(ut_mgr_uinit_init(), 0);
  }
};

TEST_P(MgrUinitTest, FreesTheAttachedSession) {
  EXPECT_EXIT(
      {
        alarm(5); /* a hang ends in SIGALRM */
        _exit(ut_mgr_uinit_attached(GetParam()) == 0 ? 0 : 1);
      },
      ::testing::ExitedWithCode(0), "");
}

std::string FamilyName(const ::testing::TestParamInfo<ut_mgr_family>& info) {
  switch (info.param) {
    case UT_MGR_TX_VIDEO:
      return "TxVideo";
    case UT_MGR_RX_VIDEO:
      return "RxVideo";
    case UT_MGR_TX_AUDIO:
      return "TxAudio";
    case UT_MGR_RX_AUDIO:
      return "RxAudio";
    case UT_MGR_TX_ANCILLARY:
      return "TxAncillary";
    case UT_MGR_RX_ANCILLARY:
      return "RxAncillary";
  }
  return "Unknown";
}

INSTANTIATE_TEST_SUITE_P(Families, MgrUinitTest,
                         ::testing::Values(UT_MGR_TX_VIDEO, UT_MGR_RX_VIDEO,
                                           UT_MGR_TX_AUDIO, UT_MGR_RX_AUDIO,
                                           UT_MGR_TX_ANCILLARY, UT_MGR_RX_ANCILLARY),
                         FamilyName);

}  // namespace
