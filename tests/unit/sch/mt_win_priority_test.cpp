/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "sch/mt_win_priority_harness.h"

TEST(MtWinPriorityTest, MmcssRaisesToRealTimeCriticalAndReverts) {
  void* fake_handle = reinterpret_cast<void*>(0x1234);
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = fake_handle;
  mock.prio_ret = 1;
  mock.leave_ret = 1;

  ASSERT_EQ(ut_win_priority_apply(true, &handle, &mock), 0);
  EXPECT_EQ(handle, fake_handle);
  EXPECT_STREQ(mock.task_name, "Pro Audio");
  EXPECT_EQ(mock.enter_calls, 1);
  EXPECT_EQ(mock.prio_calls, 1);
  EXPECT_EQ(mock.prio_arg, 2);
  EXPECT_EQ(mock.fallback_calls, 0);

  ASSERT_EQ(ut_win_priority_apply(false, &handle, &mock), 0);
  EXPECT_EQ(handle, nullptr);
  EXPECT_EQ(mock.leave_calls, 1);
  EXPECT_EQ(mock.leave_arg, fake_handle);
  EXPECT_EQ(mock.fallback_calls, 0);
}

TEST(MtWinPriorityTest, MmcssUnavailableFallsBackToThreadPriorityHighestAndNormal) {
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = nullptr;
  mock.fallback_ret = 1;

  ASSERT_EQ(ut_win_priority_apply(true, &handle, &mock), 0);
  EXPECT_EQ(handle, nullptr);
  EXPECT_EQ(mock.enter_calls, 1);
  EXPECT_EQ(mock.prio_calls, 0);
  EXPECT_EQ(mock.fallback_calls, 1);
  EXPECT_EQ(mock.fallback_arg, 1);

  ASSERT_EQ(ut_win_priority_apply(false, &handle, &mock), 0);
  EXPECT_EQ(mock.leave_calls, 0);
  EXPECT_EQ(mock.fallback_calls, 2);
  EXPECT_EQ(mock.fallback_arg, 0);
}

TEST(MtWinPriorityTest, MmcssAndFallbackBothFailReturnsEperm) {
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = nullptr;
  mock.fallback_ret = 0;

  EXPECT_EQ(ut_win_priority_apply(true, &handle, &mock), -EPERM);
  EXPECT_EQ(handle, nullptr);
}

TEST(MtWinPriorityTest, MmcssCriticalPrioFailureStillKeepsHandleAndReverts) {
  void* fake_handle = reinterpret_cast<void*>(0x5678);
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = fake_handle;
  mock.prio_ret = 0;
  mock.leave_ret = 1;

  ASSERT_EQ(ut_win_priority_apply(true, &handle, &mock), 0);
  EXPECT_EQ(handle, fake_handle);
  EXPECT_EQ(mock.prio_calls, 1);
  ASSERT_EQ(ut_win_priority_apply(false, &handle, &mock), 0);
  EXPECT_EQ(handle, nullptr);
  EXPECT_EQ(mock.leave_calls, 1);
}

/* the MMCSS task, Affinity 0, replaces the lcore pin of the thread with all processors */
TEST(MtWinPriorityTest, MmcssEnterKeepsTheThreadAffinity) {
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = reinterpret_cast<void*>(0x1234);
  mock.prio_ret = 1;
  mock.mask = 0x4;
  mock.group = 2;

  ASSERT_EQ(ut_win_priority_apply(true, &handle, &mock), 0);
  EXPECT_STREQ(mock.order, "geps");
  EXPECT_EQ(mock.aff_set_calls, 1);
  EXPECT_EQ(mock.set_mask, 0x4u);
  EXPECT_EQ(mock.set_group, 2);
}

TEST(MtWinPriorityTest, MmcssPriorityFailureStillRestoresTheAffinity) {
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = reinterpret_cast<void*>(0x1234);
  mock.prio_ret = 0;
  mock.mask = 0x4;
  mock.group = 2;

  ASSERT_EQ(ut_win_priority_apply(true, &handle, &mock), 0);
  EXPECT_STREQ(mock.order, "geps");
  EXPECT_EQ(mock.set_mask, 0x4u);
}

TEST(MtWinPriorityTest, NoMmcssSetsNoAffinity) {
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = nullptr;
  mock.fallback_ret = 1;

  ASSERT_EQ(ut_win_priority_apply(true, &handle, &mock), 0);
  EXPECT_EQ(mock.aff_set_calls, 0);
}

/* the caller logs a thread that MMCSS left on all processors */
TEST(MtWinPriorityTest, FailedAffinityReadKeepsMmcssAndReportsTheLostAffinity) {
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = reinterpret_cast<void*>(0x1234);
  mock.prio_ret = 1;
  mock.aff_get_fail = true;

  EXPECT_EQ(ut_win_priority_apply(true, &handle, &mock), ut_win_priority_no_affinity());
  EXPECT_EQ(handle, mock.enter_ret);
  EXPECT_EQ(mock.aff_set_calls, 0);
}

TEST(MtWinPriorityTest, FailedAffinityRestoreKeepsMmcssAndReportsTheLostAffinity) {
  void* handle = nullptr;
  ut_win_priority_mock mock = {};
  mock.enter_ret = reinterpret_cast<void*>(0x1234);
  mock.prio_ret = 1;
  mock.aff_set_fail = true;

  EXPECT_EQ(ut_win_priority_apply(true, &handle, &mock), ut_win_priority_no_affinity());
  EXPECT_EQ(handle, mock.enter_ret);
  EXPECT_EQ(mock.aff_set_calls, 1);
}

TEST(MtWinPriorityTest, MmcssLeaveSetsNoAffinity) {
  void* handle = reinterpret_cast<void*>(0x1234);
  ut_win_priority_mock mock = {};
  mock.leave_ret = 1;

  ASSERT_EQ(ut_win_priority_apply(false, &handle, &mock), 0);
  EXPECT_EQ(mock.leave_calls, 1);
  EXPECT_STREQ(mock.order, "l");
}
