/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C shim for mt_platform_test.cpp: mt_platform.h needs the include path of the library.
 */

#include "mt_util.h"

void ut_timespec_add_ns(int64_t* sec, int64_t* nsec, uint64_t ns) {
  struct timespec time = {.tv_sec = (time_t)*sec, .tv_nsec = (long)*nsec};
  timespec_add_ns(&time, ns);
  *sec = time.tv_sec;
  *nsec = time.tv_nsec;
}
