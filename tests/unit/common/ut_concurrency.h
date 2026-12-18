/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The two helpers of the concurrency tests: a short dwell inside a hot loop,
 * and a pin of one worker thread to one core.
 *
 * C++ only.
 */

#ifndef _UT_CONCURRENCY_H_
#define _UT_CONCURRENCY_H_

#include <thread>

#ifdef _WIN32
// clang-format off
#include <windows.h>
#include <pthread.h>
// clang-format on
#else
#include <pthread.h>
#include <unistd.h>
#endif

/* widens the window of ownership; ++ of a volatile is deprecated in C++20, the mingw-w64
 * default */
inline void ut_dwell() {
  for (volatile int i = 0; i < 64; i = i + 1) {
  }
}

/* On a multi-socket host unpinned busy workers end up on one core, about 600 times
 * slower. Core 0 holds the EAL main thread (-c1). A failed pin only makes a race rarer.
 */
inline void ut_pin_worker(std::thread& t, int slot) {
  long nproc;
#ifdef _WIN32
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  nproc = (long)si.dwNumberOfProcessors;
  if (nproc > 64) nproc = 64; /* one mask holds 64 cores */
#else
  nproc = sysconf(_SC_NPROCESSORS_ONLN);
#endif
  if (nproc <= 1) return;

  int core = 1 + (slot % (int)(nproc - 1));
#ifdef _WIN32
  /* winpthreads: native_handle() is a pthread_t, not a Win32 handle */
  SetThreadAffinityMask((HANDLE)pthread_gethandle(t.native_handle()),
                        (DWORD_PTR)1 << core);
#else
  cpu_set_t one;
  CPU_ZERO(&one);
  CPU_SET(core, &one);
  pthread_setaffinity_np(t.native_handle(), sizeof(one), &one);
#endif
}

#endif /* _UT_CONCURRENCY_H_ */
