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
  struct bitmask* node_cpus = numa_allocate_cpumask();

  numa_node_to_cpus(node_, node_cpus);
  unsigned int cpus = numa_bitmask_weight(node_cpus);
  numa_free_cpumask(node_cpus);
  if (cpus < 2) GTEST_SKIP() << "one CPU on the node";
  EXPECT_GT(Bind(node_, lcores), 1);
  unsetenv("MTL_LCORE_ARGUMENT");
  EXPECT_GT(Bind(node_), 1);
}
