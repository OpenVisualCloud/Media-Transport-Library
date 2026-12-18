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
