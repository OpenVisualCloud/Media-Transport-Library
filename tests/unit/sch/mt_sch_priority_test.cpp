/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "sch/mt_sch_harness.h"
#include "sch/mt_win_priority_harness.h"

class MtSchPriorityTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_sch_init(), 0);
  }
  ut_sch_priority_calls calls_ = {};
};

TEST_F(MtSchPriorityTest, AnLcoreRaisesItsThreadAndRestoresItAtTheEnd) {
  ASSERT_EQ(ut_sch_run_priority(false, 0, &calls_), 0);
  EXPECT_EQ(calls_.calls, 2);
  EXPECT_FALSE(calls_.last_high);
  EXPECT_EQ(calls_.warns, 0);
}

TEST_F(MtSchPriorityTest, AThreadModeSchedulerKeepsThePriority) {
  ASSERT_EQ(ut_sch_run_priority(true, 0, &calls_), 0);
  EXPECT_EQ(calls_.calls, 0);
  EXPECT_EQ(calls_.warns, 0);
}

TEST_F(MtSchPriorityTest, AFailedRaiseWarnsAndTheSchedulerRuns) {
  ASSERT_EQ(ut_sch_run_priority(false, -EPERM, &calls_), 0);
  EXPECT_EQ(calls_.calls, 1);
  EXPECT_EQ(calls_.warns, 1);
}

TEST_F(MtSchPriorityTest, APlatformWithNoThreadPriorityKeepsItWithNoWarning) {
  ASSERT_EQ(ut_sch_run_priority(false, -ENOTSUP, &calls_), 0);
  EXPECT_EQ(calls_.calls, 1);
  EXPECT_EQ(calls_.warns, 0);
}

/* MMCSS raised the thread but left it on all processors: the pin line no longer holds */
TEST_F(MtSchPriorityTest, AnLcoreThatLostItsAffinityWarnsAndKeepsThePriority) {
  ASSERT_EQ(ut_sch_run_priority(false, ut_win_priority_no_affinity(), &calls_), 0);
  EXPECT_EQ(calls_.calls, 2);
  EXPECT_FALSE(calls_.last_high);
  EXPECT_EQ(calls_.warns, 1);
}
