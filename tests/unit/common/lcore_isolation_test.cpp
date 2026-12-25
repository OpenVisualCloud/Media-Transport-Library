/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * lcore_isolation_error(): the gate of the isolated_cpus cases of KahawaiTest for an
 * account that is not root.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='LcoreIsolationTest.*'
 */

#include "../../integration_tests/harness/lcore_isolation.hpp"

#include <gtest/gtest.h>
#include <stdlib.h>
#include <unistd.h>

namespace {

class LcoreIsolationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char dir[] = "/tmp/mtl_lcore_isolation_XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    dir_ = dir;
  }
  void TearDown() override {
    unlink((dir_ + "/isolated").c_str());
    unlink((dir_ + "/nohz_full").c_str());
    rmdir(dir_.c_str());
    unsetenv("MTL_LCORE_ARGUMENT");
  }
  std::string error(const char* lcores, const char* isolated, const char* nohz_full) {
    setenv("MTL_LCORE_ARGUMENT", lcores, 1);
    std::ofstream(dir_ + "/isolated") << isolated << "\n";
    std::ofstream(dir_ + "/nohz_full") << nohz_full << "\n";
    return mtl_test::lcore_isolation_error(dir_);
  }
  std::string dir_;
};

TEST_F(LcoreIsolationTest, AcceptsLcoresInBothLists) {
  EXPECT_EQ(error("54-58,118", "54-63,118-127", "54-63,118-127"), "");
}

TEST_F(LcoreIsolationTest, RefusesAnLcoreThatOneListLacks) {
  EXPECT_NE(error("53-58", "54-63", "50-63").find("CPU 53"), std::string::npos);
  EXPECT_NE(error("54-58", "54-63", "54-57").find("nohz_full"), std::string::npos);
  /* what the kernel prints for an empty nohz_full */
  EXPECT_NE(error("54-58", "54-63", "(null)").find("(null)"), std::string::npos);
}

TEST_F(LcoreIsolationTest, RefusesNoPlainList) {
  EXPECT_NE(error("", "0-63", "0-63"), "");
  EXPECT_NE(error("(0-3)@4", "0-63", "0-63"), "");
  unsetenv("MTL_LCORE_ARGUMENT");
  EXPECT_NE(mtl_test::lcore_isolation_error(dir_), "");
}

}  // namespace
