/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>
#include <numa.h>

#include "common/ut_common.h"
#include "main/tsc_calibrate_harness.h"

/* numa_bind() alone gave the application the isolated CPUs of the schedulers. */
class MtBindNumaTest : public ::testing::Test {
 protected:
  void SetUp() override {
    int cpus[1024];

    ASSERT_EQ(ut_eal_init(), 0);
    if (numa_available() < 0) GTEST_SKIP() << "no NUMA API";
    if (!ut_cpus_allowed(cpus, 1024)) GTEST_SKIP() << "no CPU";
    cpu_ = cpus[0];
    node_ = numa_node_of_cpu(cpu_);
    setenv("MTL_LCORE_ARGUMENT", "1", 1);
  }

  void TearDown() override {
    unsetenv("MTL_LCORE_ARGUMENT");
  }

  int Bind(int node, char* lcores = nullptr) {
    return ut_mtl_bind_numa(cpu_, node, lcores, &still_);
  }

  int cpu_ = -1;
  int node_ = -1;
  bool still_ = false;
};

TEST_F(MtBindNumaTest, TheEnvironmentCorelistKeepsTheCpusOfTheThread) {
  EXPECT_EQ(Bind(node_), 1);
  EXPECT_TRUE(still_);
}

TEST_F(MtBindNumaTest, KeepsTheCpusOfTheThreadThatAreAllOnAnotherNode) {
  if (numa_max_node() < 1) GTEST_SKIP() << "one NUMA node";
  EXPECT_EQ(Bind(node_ ? 0 : 1), 1);
  EXPECT_TRUE(still_);
}

TEST_F(MtBindNumaTest, OtherwiseTheThreadGetsTheWholeNode) {
  char lcores[] = "1";
  int cpus[1024];
  int on_node = 0;

  for (int i = ut_cpus_allowed(cpus, 1024) - 1; i >= 0; i--)
    if (numa_node_of_cpu(cpus[i]) == node_) on_node++;
  if (on_node < 2) GTEST_SKIP() << "one allowed CPU on the node";
  EXPECT_GT(Bind(node_, lcores), 1);
  unsetenv("MTL_LCORE_ARGUMENT");
  EXPECT_GT(Bind(node_), 1);
}
