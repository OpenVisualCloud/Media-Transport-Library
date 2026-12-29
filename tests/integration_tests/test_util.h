/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2023 Intel Corporation
 */

#pragma once

#include <arpa/inet.h>
#include <openssl/sha.h>
#include <unistd.h>

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <queue>

#include "test_platform.h"

#ifndef NS_PER_S
#define NS_PER_S (1000000000)
#endif

#ifndef NS_PER_US
#define NS_PER_US (1000)
#endif

#ifndef NS_PER_MS
#define NS_PER_MS (1000 * 1000)
#endif

static inline void* st_test_zmalloc(size_t sz) {
  void* p = malloc(sz);
  if (p) memset(p, 0x0, sz);
  return p;
}

static inline void st_test_free(void* p) {
  free(p);
}

/* Monotonic time (in nanoseconds) since some unspecified starting point. */
static inline uint64_t st_test_get_monotonic_time() {
  struct timespec ts;

  clock_gettime(ST_CLOCK_MONOTONIC_ID, &ts);
  return (static_cast<uint64_t>(ts.tv_sec) * NS_PER_S) + ts.tv_nsec;
}

/* Wall-clock time (in nanoseconds) for user PTP callbacks and clock checks. */
static inline uint64_t st_test_get_realtime_ns() {
  struct timespec spec;
#ifndef WINDOWSENV
  clock_gettime(CLOCK_REALTIME, &spec);
  return (static_cast<uint64_t>(spec.tv_sec) * NS_PER_S) + spec.tv_nsec;
#else
  unsigned __int64 t;
  union {
    unsigned __int64 u64;
    FILETIME ft;
  } ct;
  GetSystemTimePreciseAsFileTime(&ct.ft);
  t = ct.u64 - INT64_C(116444736000000000);
  spec.tv_sec = t / 10000000;
  spec.tv_nsec = static_cast<int>(t % 10000000) * 100;
  return (static_cast<uint64_t>(spec.tv_sec) * NS_PER_S) + spec.tv_nsec;
#endif
}

/* Writes address host of range "a.b.c.d/len" to ip. False when the range is not valid or
 * not of the wanted kind, or when host is its first or last address, or outside it. */
static inline bool st_test_range_ip(const char* range, bool multicast, uint32_t host,
                                    uint8_t* ip) {
  char net[INET_ADDRSTRLEN], end;
  unsigned int len;
  struct in_addr addr;
  if (sscanf(range, "%15[0-9.]/%2u%c", net, &len, &end) != 2 || len < 1 || len > 32 ||
      inet_pton(AF_INET, net, &addr) != 1)
    return false;
  const uint32_t first = ntohl(addr.s_addr), last_host = 0xFFFFFFFFu >> len;
  if (first & last_host || IN_MULTICAST(first) != multicast || host < 1 ||
      host >= last_host)
    return false;
  addr.s_addr = htonl(first + host);
  memcpy(ip, &addr, sizeof(addr));
  return true;
}

static inline void st_test_rand_data(uint8_t* p, size_t sz, uint8_t base) {
  /* Thread-local xorshift64* PRNG: lock-free, and the same data in each run. */
  static thread_local uint64_t tls_state = []() {
    const char* env = getenv("MTL_TEST_SEED");
    return env ? strtoull(env, nullptr, 0) : 0x2545f4914f6cdd1dULL;
  }();
  uint64_t s = tls_state ^ (static_cast<uint64_t>(base + 1) * 0x9e3779b97f4a7c15ULL);
  if (!s) s = 0x2545f4914f6cdd1dULL;
  size_t i = 0;
  for (; i + sizeof(uint64_t) <= sz; i += sizeof(uint64_t)) {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    uint64_t v = s * 0x2545f4914f6cdd1dULL;
    memcpy(p + i, &v, sizeof(v));
  }
  for (; i < sz; i++) {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    p[i] = static_cast<uint8_t>((s * 0x2545f4914f6cdd1dULL) >> 56);
  }
  tls_state = s;
}

/* Not rand(): the library seeds that one with the time. */
static inline int st_test_rand() {
  uint16_t value;
  st_test_rand_data(reinterpret_cast<uint8_t*>(&value), sizeof(value), 0);
  return value;
}

static inline void test_sha_dump(const char* tag, const unsigned char* sha) {
#ifdef DEBUG
  for (size_t i = 0; i < SHA256_DIGEST_LENGTH; i++) {
    printf("0x%02x ", sha[i]);
  }
  printf(", %s done\n", tag);
#else
  (void)tag;
  (void)sha;
#endif
}
