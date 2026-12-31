/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* An event count: threads wait until it moves. No lock, so a tasklet and a signal handler
 * can move it, and it is no system call if nobody waits. */

#ifndef _MT_LIB_FUTEX_HEAD_H_
#define _MT_LIB_FUTEX_HEAD_H_

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#ifdef WINDOWSENV
#include <synchapi.h>
#else
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

struct mt_event {
  _Atomic uint32_t count;
  _Atomic uint32_t waiters;
};

/* Before the look for what one waits for. */
static inline uint32_t mt_event_read(struct mt_event* e) {
  return atomic_load(&e->count);
}

/* Returns when the event moved since the read, after ns, or for no reason. */
static inline void mt_event_wait(struct mt_event* e, uint32_t read, uint64_t ns) {
  atomic_fetch_add(&e->waiters, 1);
#ifdef WINDOWSENV
  uint64_t ms = ns / 1000000 + 1;
  WaitOnAddress((volatile VOID*)&e->count, &read, sizeof(read),
                ms < INFINITE ? (DWORD)ms : INFINITE);
#else
  uint64_t s = ns / 1000000000;
  struct timespec ts = {.tv_sec = s < INT_MAX ? s : INT_MAX, .tv_nsec = ns % 1000000000};
  (void)syscall(SYS_futex, &e->count, FUTEX_WAIT_PRIVATE, read, &ts, NULL, 0);
#endif
  atomic_fetch_sub(&e->waiters, 1);
}

/* All that is new must be stored before. A waiter counts itself before it compares, and
 * this moves the count before it looks for waiters: one of both sees the other. */
static inline void mt_event_wake(struct mt_event* e, bool all) {
  atomic_fetch_add(&e->count, 1);
  if (!atomic_load(&e->waiters)) return;
#ifdef WINDOWSENV
  if (all)
    WakeByAddressAll((PVOID)&e->count);
  else
    WakeByAddressSingle((PVOID)&e->count);
#else
  (void)syscall(SYS_futex, &e->count, FUTEX_WAKE_PRIVATE, all ? INT_MAX : 1, NULL, NULL,
                0);
#endif
}

#endif
