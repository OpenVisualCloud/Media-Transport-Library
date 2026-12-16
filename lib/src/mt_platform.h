/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _MT_LIB_PLATFORM_HEAD_H_
#define _MT_LIB_PLATFORM_HEAD_H_

#ifdef WINDOWSENV /* Windows */
#include "win_posix.h"
#else /* Linux */
#include <arpa/inet.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/udp.h>
#include <numa.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/shm.h>
#include <sys/socket.h>

#ifdef MTL_HAS_AVX512
#include <immintrin.h>
#endif

#endif /* end of WINDOWSENV */

#ifdef CLOCK_MONOTONIC_RAW
#define MT_CLOCK_MONOTONIC_ID CLOCK_MONOTONIC_RAW
#else
#define MT_CLOCK_MONOTONIC_ID CLOCK_MONOTONIC
#endif

#ifdef WINDOWSENV
typedef unsigned long int nfds_t;
#endif

#ifndef POLLIN /* For windows */
/* There is data to read */
#define POLLIN 0x001
#endif

#ifndef MSG_DONTWAIT /* For windows */
#define MSG_DONTWAIT (0x40)
#endif

#ifdef WINDOWSENV
#define MT_THREAD_TIMEDWAIT_CLOCK_ID CLOCK_REALTIME
#else
/* use CLOCK_MONOTONIC for mt_pthread_cond_timedwait */
#define MT_THREAD_TIMEDWAIT_CLOCK_ID CLOCK_MONOTONIC
#endif

#ifdef WINDOWSENV
#define MT_FLOCK_PATH "c:/temp/kahawai_lcore.lock"
#else
#define MT_FLOCK_PATH "/tmp/kahawai_lcore.lock"
#endif

#ifndef WINDOWSENV
#define MT_ENABLE_P_SHARED /* default enable PTHREAD_PROCESS_SHARED */
#endif

/* MMCSS "Pro Audio" at this level gives priority 26; the process class stays, so other
 * threads of the process cannot starve Windows */
#define MT_WIN_AVRT_PRIORITY_CRITICAL 2

/* mt_thread_priority_high() entered MMCSS, but did not restore the lcore affinity */
#define MT_WIN_PRIORITY_NO_AFFINITY (1)

/* the GROUP_AFFINITY of a thread */
struct mt_win_affinity {
  uint64_t mask;
  uint16_t group;
};

struct mt_win_priority_ops {
  void* (*mmcss_enter)(const char* task_name, unsigned long* task_index);
  int (*mmcss_set_priority)(void* handle, int priority);
  int (*mmcss_leave)(void* handle);
  int (*set_thread_priority)(int high);
  int (*get_affinity)(struct mt_win_affinity* affinity);
  int (*set_affinity)(const struct mt_win_affinity* affinity);
};

static inline int mt_win_priority_apply(bool high, void** mmcss_handle,
                                        const struct mt_win_priority_ops* ops) {
  if (!ops) return -EINVAL;
  if (high) {
    if (mmcss_handle && ops->mmcss_enter) {
      unsigned long task_index = 0;
      struct mt_win_affinity affinity = {0};
      /* the MMCSS task replaces the lcore pin with all processors */
      bool have_affinity =
          ops->get_affinity && ops->set_affinity && ops->get_affinity(&affinity);
      void* h = ops->mmcss_enter("Pro Audio", &task_index);
      if (h) {
        if (ops->mmcss_set_priority)
          ops->mmcss_set_priority(h, MT_WIN_AVRT_PRIORITY_CRITICAL);
        *mmcss_handle = h;
        if (!have_affinity || !ops->set_affinity(&affinity))
          return MT_WIN_PRIORITY_NO_AFFINITY;
        return 0;
      }
    }
    if (ops->set_thread_priority) return ops->set_thread_priority(1) ? 0 : -EPERM;
    return -EPERM;
  }
  if (mmcss_handle && *mmcss_handle) {
    void* h = *mmcss_handle;
    *mmcss_handle = NULL;
    if (ops->mmcss_leave) return ops->mmcss_leave(h) ? 0 : -EPERM;
    return 0;
  }
  if (ops->set_thread_priority) return ops->set_thread_priority(0) ? 0 : -EPERM;
  return -EPERM;
}

#ifdef WINDOWSENV
typedef HANDLE(WINAPI* mt_avrt_enter_fn)(LPCSTR, LPDWORD);
typedef BOOL(WINAPI* mt_avrt_prio_fn)(HANDLE, int);
typedef BOOL(WINAPI* mt_avrt_leave_fn)(HANDLE);

static inline int mt_win_set_thread_prio_cb(int high) {
  int priority = high ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_NORMAL;
  return SetThreadPriority(GetCurrentThread(), priority) ? 1 : 0;
}

static inline void* mt_win_mmcss_enter_cb(const char* task_name,
                                          unsigned long* task_index) {
  HMODULE mod = GetModuleHandleA("avrt.dll");
  if (!mod) mod = LoadLibraryA("avrt.dll");
  if (!mod) return NULL;
  mt_avrt_enter_fn fn =
      (mt_avrt_enter_fn)(void*)GetProcAddress(mod, "AvSetMmThreadCharacteristicsA");
  if (!fn) return NULL;
  DWORD idx = task_index ? (DWORD)*task_index : 0;
  HANDLE h = fn(task_name, &idx);
  if (task_index) *task_index = idx;
  return (void*)h;
}

static inline int mt_win_mmcss_prio_cb(void* handle, int priority) {
  HMODULE mod = GetModuleHandleA("avrt.dll");
  if (!mod) return 0;
  mt_avrt_prio_fn fn =
      (mt_avrt_prio_fn)(void*)GetProcAddress(mod, "AvSetMmThreadPriority");
  return fn ? (fn((HANDLE)handle, priority) ? 1 : 0) : 0;
}

static inline int mt_win_get_affinity_cb(struct mt_win_affinity* affinity) {
  GROUP_AFFINITY ga = {0};

  if (!GetThreadGroupAffinity(GetCurrentThread(), &ga)) return 0;
  affinity->mask = ga.Mask;
  affinity->group = ga.Group;
  return 1;
}

static inline int mt_win_set_affinity_cb(const struct mt_win_affinity* affinity) {
  GROUP_AFFINITY ga = {0};

  ga.Mask = (KAFFINITY)affinity->mask;
  ga.Group = affinity->group;
  return SetThreadGroupAffinity(GetCurrentThread(), &ga, NULL) ? 1 : 0;
}

static inline int mt_win_mmcss_leave_cb(void* handle) {
  HMODULE mod = GetModuleHandleA("avrt.dll");
  if (!mod) return 0;
  mt_avrt_leave_fn fn =
      (mt_avrt_leave_fn)(void*)GetProcAddress(mod, "AvRevertMmThreadCharacteristics");
  return fn ? (fn((HANDLE)handle) ? 1 : 0) : 0;
}
#endif

static inline int mt_thread_priority_high(bool high) {
#ifdef WINDOWSENV
  static __thread void* mt_mmcss_handle = NULL;
  static const struct mt_win_priority_ops ops = {
      .mmcss_enter = mt_win_mmcss_enter_cb,
      .mmcss_set_priority = mt_win_mmcss_prio_cb,
      .mmcss_leave = mt_win_mmcss_leave_cb,
      .set_thread_priority = mt_win_set_thread_prio_cb,
      .get_affinity = mt_win_get_affinity_cb,
      .set_affinity = mt_win_set_affinity_cb,
  };
  return mt_win_priority_apply(high, &mt_mmcss_handle, &ops);
#else
  (void)high;
  return -ENOTSUP;
#endif
}

/* not exported from libmtl.so, so calls to it inside the library stay direct */
#ifdef WINDOWSENV
#define MT_PRIVATE
#else
#define MT_PRIVATE __attribute__((visibility("hidden")))
#endif

static inline int mt_pthread_mutex_init(pthread_mutex_t* mutex,
                                        pthread_mutexattr_t* p_attr) {
#ifdef MT_ENABLE_P_SHARED
  pthread_mutexattr_t attr;
  if (p_attr) {
    pthread_mutexattr_setpshared(p_attr, PTHREAD_PROCESS_SHARED);
  } else {
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    p_attr = &attr;
  }
#endif

  return pthread_mutex_init(mutex, p_attr);
}

static inline int mt_pthread_mutex_lock(pthread_mutex_t* mutex) {
  return pthread_mutex_lock(mutex);
}

static inline int mt_pthread_mutex_try_lock(pthread_mutex_t* mutex) {
  return pthread_mutex_trylock(mutex);
}

static inline int mt_pthread_mutex_unlock(pthread_mutex_t* mutex) {
  return pthread_mutex_unlock(mutex);
}

static inline int mt_pthread_mutex_destroy(pthread_mutex_t* mutex) {
  return pthread_mutex_destroy(mutex);
}

static inline int mt_pthread_cond_init(pthread_cond_t* cond,
                                       pthread_condattr_t* cond_attr) {
  return pthread_cond_init(cond, cond_attr);
}

static inline int mt_pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex) {
  return pthread_cond_wait(cond, mutex);
}

static inline int mt_pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                                            const struct timespec* time) {
  return pthread_cond_timedwait(cond, mutex, time);
}

static inline int mt_pthread_cond_destroy(pthread_cond_t* cond) {
  return pthread_cond_destroy(cond);
}

static inline int mt_pthread_cond_wait_init(pthread_cond_t* cond) {
#if MT_THREAD_TIMEDWAIT_CLOCK_ID != CLOCK_REALTIME
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, MT_THREAD_TIMEDWAIT_CLOCK_ID);
  return mt_pthread_cond_init(cond, &attr);
#else
  return mt_pthread_cond_init(cond, NULL);
#endif
}

/* tv_nsec is a 32-bit long on Windows: add only the sub-second part to it */
static inline void timespec_add_ns(struct timespec* time, uint64_t ns) {
  time->tv_sec += ns / 1000000000UL;
  time->tv_nsec += ns % 1000000000UL;
  if (time->tv_nsec >= 1000000000L) {
    time->tv_nsec -= 1000000000L;
    time->tv_sec++;
  }
}

static inline int mt_pthread_cond_timedwait_ns(pthread_cond_t* cond,
                                               pthread_mutex_t* mutex,
                                               uint64_t timedwait_ns) {
  struct timespec time;
  clock_gettime(MT_THREAD_TIMEDWAIT_CLOCK_ID, &time);
  timespec_add_ns(&time, timedwait_ns);
  return mt_pthread_cond_timedwait(cond, mutex, &time);
}

static inline int mt_pthread_cond_signal(pthread_cond_t* cond) {
  return pthread_cond_signal(cond);
}

static inline int mt_pthread_cond_broadcast(pthread_cond_t* cond) {
  return pthread_cond_broadcast(cond);
}

static inline bool mt_socket_match(int cpu_socket, int dev_socket) {
#ifdef WINDOWSENV
  MTL_MAY_UNUSED(cpu_socket);
  MTL_MAY_UNUSED(dev_socket);
  return true;  // windows cpu socket always 0
#else
  return (cpu_socket == dev_socket);
#endif
}
#endif
