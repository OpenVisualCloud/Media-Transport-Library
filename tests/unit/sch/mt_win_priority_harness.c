/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness of mt_win_priority_test.cpp: mt_platform.h needs the include path of the
 * library.
 */

#include "sch/mt_win_priority_harness.h"

#include "mt_util.h"

static struct ut_win_priority_mock* ut_win_prio_mock;

static void* ut_win_mock_enter(const char* task_name, unsigned long* task_index) {
  ut_win_prio_mock->enter_calls++;
  if (task_name)
    snprintf(ut_win_prio_mock->task_name, sizeof(ut_win_prio_mock->task_name), "%s",
             task_name);
  if (task_index) *task_index = 1;
  return ut_win_prio_mock->enter_ret;
}

static int ut_win_mock_prio(void* handle, int priority) {
  (void)handle;
  ut_win_prio_mock->prio_calls++;
  ut_win_prio_mock->prio_arg = priority;
  return ut_win_prio_mock->prio_ret;
}

static int ut_win_mock_leave(void* handle) {
  ut_win_prio_mock->leave_calls++;
  ut_win_prio_mock->leave_arg = handle;
  return ut_win_prio_mock->leave_ret;
}

static int ut_win_mock_fallback(int high) {
  ut_win_prio_mock->fallback_calls++;
  ut_win_prio_mock->fallback_arg = high;
  return ut_win_prio_mock->fallback_ret;
}

int ut_win_priority_apply(bool high, void** handle, struct ut_win_priority_mock* mock) {
  static const struct mt_win_priority_ops ops = {
      .mmcss_enter = ut_win_mock_enter,
      .mmcss_set_priority = ut_win_mock_prio,
      .mmcss_leave = ut_win_mock_leave,
      .set_thread_priority = ut_win_mock_fallback,
  };
  ut_win_prio_mock = mock;
  return mt_win_priority_apply(high, handle, &ops);
}
