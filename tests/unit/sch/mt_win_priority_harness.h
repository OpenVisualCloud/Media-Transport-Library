/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness of mt_win_priority_test.cpp: mt_platform.h needs the include path of the
 * library.
 */

#ifndef TESTS_UNIT_SCH_MT_WIN_PRIORITY_HARNESS_H
#define TESTS_UNIT_SCH_MT_WIN_PRIORITY_HARNESS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ut_win_priority_mock {
  void* enter_ret;  /* handle returned by mmcss_enter (NULL = MMCSS unavailable) */
  int prio_ret;     /* return of mmcss_set_priority */
  int leave_ret;    /* return of mmcss_leave */
  int fallback_ret; /* return of set_thread_priority */
  int enter_calls;
  int prio_calls;
  int prio_arg;
  int leave_calls;
  void* leave_arg;
  int fallback_calls;
  int fallback_arg;
  char task_name[32];
};
/* Exercise mt_win_priority_apply() against mocked Win32 MMCSS + fallback callbacks. */
int ut_win_priority_apply(bool high, void** handle, struct ut_win_priority_mock* mock);

#ifdef __cplusplus
}
#endif

#endif
