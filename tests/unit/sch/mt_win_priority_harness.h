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
  bool aff_get_fail;       /* get_affinity fails */
  bool aff_set_fail;       /* set_affinity fails */
  unsigned long long mask; /* the affinity get_affinity reads */
  unsigned short group;
  int aff_set_calls;
  unsigned long long set_mask;
  unsigned short set_group;
  char order[64]; /* the ops in order: g(et) e(nter) p(rio) s(et) l(eave) */
};
/* Exercise mt_win_priority_apply() against mocked Win32 MMCSS + fallback callbacks. */
int ut_win_priority_apply(bool high, void** handle, struct ut_win_priority_mock* mock);
/* MT_WIN_PRIORITY_NO_AFFINITY */
int ut_win_priority_no_affinity(void);

#ifdef __cplusplus
}
#endif

#endif
