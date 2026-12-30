/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>
#include <mtl_api.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "sch/mt_sch_harness.h"

namespace {

constexpr unsigned int kThreads = 4;
constexpr int kRounds = 2000;

/* ut_eal_init() pins the process to core 0, where the workers would barely interleave. */
void pin_worker(std::thread& t, unsigned int slot) {
  long nproc = sysconf(_SC_NPROCESSORS_ONLN);
  if (nproc <= 1) return;
  cpu_set_t one;
  CPU_ZERO(&one);
  CPU_SET(1 + (slot % (nproc - 1)), &one);
  pthread_setaffinity_np(t.native_handle(), sizeof(one), &one);
}

constexpr int kNodeWithNoLcore = 1000;
std::string g_errors;

void KeepErrors(enum mtl_log_level level, const char* format, ...) {
  char line[256];
  va_list args;

  if (level != MTL_LOG_LEVEL_ERR) return;
  va_start(args, format);
  (void)vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  g_errors += line;
}

class MtSchLcoreNodeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    unsetenv("MTL_LCORE_ARGUMENT");
    ASSERT_EQ(ut_sch_init(), 0);
    mt_ = ut_sch_create_lcore_main(1);
    ASSERT_NE(mt_, nullptr);
    g_errors.clear();
    mtl_set_log_printer(KeepErrors);
  }

  void TearDown() override {
    mtl_set_log_printer(nullptr);
    unsetenv("MTL_LCORE_ARGUMENT");
    ut_sch_destroy_lcore_main(mt_);
  }

  mtl_handle mt_ = nullptr;
};

}  // namespace

/* Threads of one instance without MtlManager take and return lcores at once. Each holds
 * one at a time and there are as many lcores as threads, so no get may fail, no lcore
 * may reach two threads, and all are free once the threads are done. */
TEST(MtSchLcoreTest, ConcurrentGetPutHandsEachLcoreToOneThread) {
  ASSERT_EQ(ut_sch_init(), 0);
  mtl_handle mt = ut_sch_create_lcore_main(kThreads);
  ASSERT_NE(mt, nullptr);

  std::array<std::atomic<bool>, kThreads + 1> held{};
  std::atomic<unsigned int> ready{0};
  std::atomic<int> failures{0};
  std::atomic<int> shared{0};
  std::vector<std::thread> workers;
  for (unsigned int t = 0; t < kThreads; t++) {
    workers.emplace_back([&] {
      ready++;
      while (ready.load() < kThreads) std::this_thread::yield();
      for (int r = 0; r < kRounds; r++) {
        unsigned int lcore = 0;
        if (mtl_get_lcore(mt, &lcore) < 0 || lcore < 1 || lcore > kThreads) {
          failures++;
          return;
        }
        if (held[lcore].exchange(true)) shared++;
        std::this_thread::yield();
        held[lcore].store(false);
        if (mtl_put_lcore(mt, lcore) < 0) {
          failures++;
          return;
        }
      }
    });
    pin_worker(workers.back(), t);
  }
  for (auto& w : workers) w.join();

  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(shared.load(), 0);
  EXPECT_EQ(ut_sch_lcore_shm_used(mt), 0);
  EXPECT_EQ(ut_sch_lcore_cnt(mt), 0);
  ut_sch_destroy_lcore_main(mt);
}

/* kernel:lo has no NUMA node and counts as node 0, where the list can have no CPU. */
TEST_F(MtSchLcoreNodeTest, TheEnvironmentCorelistGivesAKernelPortAnLcoreOfAnotherNode) {
  EXPECT_LT(ut_sch_get_lcore_of_port(mt_, "kernel:lo", kNodeWithNoLcore), 0);
  setenv("MTL_LCORE_ARGUMENT", "1", 1);
  EXPECT_EQ(ut_sch_get_lcore_of_port(mt_, "kernel:lo", kNodeWithNoLcore), 0);
}

TEST_F(MtSchLcoreNodeTest, ADpdkPortRefusesTheEnvironmentCorelistOfAnotherNode) {
  setenv("MTL_LCORE_ARGUMENT", "1", 1);
  EXPECT_LT(ut_sch_get_lcore_of_port(mt_, "0000:c9:01.0", kNodeWithNoLcore), 0);
  EXPECT_NE(g_errors.find("MTL_LCORE_ARGUMENT has no free CPU on NUMA node 1000 of port "
                          "0000:c9:01.0, CPU 1 is on node 0"),
            std::string::npos)
      << g_errors;
}

/* A manager that gives no answer is not asked for each other lcore. */
TEST(MtSchLcoreManagerTest, ALostManagerIsAskedOnce) {
  int asked = 0;
  ASSERT_EQ(ut_sch_init(), 0);
  mtl_handle mt = ut_sch_create_lcore_main(kThreads);
  ASSERT_NE(mt, nullptr);

  for (int lost : {-ETIMEDOUT, -ENOTCONN}) {
    EXPECT_EQ(ut_sch_get_lcore_of_manager(mt, lost, &asked), lost);
    EXPECT_EQ(asked, 1);
  }
  EXPECT_LT(ut_sch_get_lcore_of_manager(mt, -1, &asked), 0) << "each lcore is taken";
  EXPECT_EQ(asked, (int)kThreads);
  EXPECT_EQ(ut_sch_get_lcore_of_manager(mt, 0, &asked), 0);
  ut_sch_destroy_lcore_main(mt);
}
