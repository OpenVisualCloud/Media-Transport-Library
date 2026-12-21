/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * Shared infrastructure for unit test harnesses.
 */

#define _GNU_SOURCE /* sched_getaffinity() */
#include "ut_common.h"

#include <rte_lcore.h>
#include <rte_malloc.h>
#include <rte_mbuf_dyn.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#ifdef WINDOWSENV
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#ifdef WINDOWSENV
/* The EAL TLS is in libmtl.dll, and native Windows TLS cannot be read from another
 * module, so this binary keeps its own copy. As on Linux, a thread that is not the main
 * lcore is LCORE_ID_ANY, so it takes no mempool cache of lcore 0. */
RTE_DEFINE_PER_LCORE(unsigned, _lcore_id) = LCORE_ID_ANY;
/* rte_errno for the same reason: a harness that compiles mt_main.c in place
 * reads it, so the binary keeps the copy that its own code writes and reads. */
RTE_DEFINE_PER_LCORE(int, _rte_errno);
/* rte_gettid() of the quiescent wait of mt_sch.c, for the same reason. -1, as
 * in the EAL: the first call of each thread stores the id of that thread. */
RTE_DEFINE_PER_LCORE(int, _thread_id) = -1;
#endif

/* ── globals ──────────────────────────────────────────────────────────── */

static bool g_eal_ready;
static struct rte_mempool* g_pool;
static rte_cpuset_t g_cpus_allowed;

/* ── EAL init ─────────────────────────────────────────────────────────── */

#ifdef WINDOWSENV
/* one mask holds 64 cores */
static void ut_get_cpus_allowed(rte_cpuset_t* set) {
  DWORD_PTR process_mask, system_mask;

  CPU_ZERO(set);
  if (!GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask)) return;
  for (int cpu = 0; cpu < 64 && cpu < CPU_SETSIZE; cpu++)
    if (process_mask & ((DWORD_PTR)1 << cpu)) CPU_SET(cpu, set);
}
#else
static void ut_get_cpus_allowed(rte_cpuset_t* set) {
  if (sched_getaffinity(0, sizeof(*set), set)) CPU_ZERO(set);
}
#endif

int ut_eal_init(void) {
  if (g_eal_ready && g_pool) return 0;

  if (!g_eal_ready) {
    static char a0[] = "unit_test";
    static char a1[] = "--no-huge";
    static char a2[] = "--no-shconf";
    static char a3[] = "-c1";
    static char a4[] = "-n1";
    static char a5[] = "--no-pci";
    static char a6[] = "-m";
    static char a7[] = "128";
    static char* args[] = {a0, a1, a2, a3, a4, a5, a6, a7};
    ut_get_cpus_allowed(&g_cpus_allowed);
    if (rte_eal_init(RTE_DIM(args), args) < 0) return -1;
#ifdef WINDOWSENV
    RTE_PER_LCORE(_lcore_id) = 0; /* the main lcore of -c1 */
#endif
    g_eal_ready = true;
  }

  if (!g_pool) {
    g_pool = rte_pktmbuf_pool_create("ut_pool", UT_POOL_SIZE, 0, 0,
                                     RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
    if (!g_pool) return -1;
  }

  return 0;
}

int ut_cpus_allowed(int* cpus, int max) {
  int n = 0;

  for (int cpu = 0; cpu < CPU_SETSIZE && n < max; cpu++)
    if (CPU_ISSET(cpu, &g_cpus_allowed)) cpus[n++] = cpu;
  return n;
}

/* ── pool accessor ────────────────────────────────────────────────────── */

struct rte_mempool* ut_pool(void) {
  return g_pool;
}

/* ── guard page ───────────────────────────────────────────────────────── */

#ifdef WINDOWSENV
static size_t ut_page_size(void) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  return si.dwPageSize;
}

uint8_t* ut_guarded_copy(const void* bytes, size_t len) {
  size_t page = ut_page_size();
  DWORD old_protect;
  if (len > page) abort();
  uint8_t* map = VirtualAlloc(NULL, 2 * page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!map || !VirtualProtect(map + page, page, PAGE_NOACCESS, &old_protect)) abort();
  uint8_t* copy = map + page - len;
  if (len) memcpy(copy, bytes, len);
  return copy;
}

void ut_guarded_free(uint8_t* copy, size_t len) {
  VirtualFree(copy + len - ut_page_size(), 0, MEM_RELEASE);
}
#else
uint8_t* ut_guarded_copy(const void* bytes, size_t len) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  if (len > page) abort();
  uint8_t* map =
      mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (map == MAP_FAILED || mprotect(map + page, page, PROT_NONE) < 0) abort();
  uint8_t* copy = map + page - len;
  if (len) memcpy(copy, bytes, len);
  return copy;
}

void ut_guarded_free(uint8_t* copy, size_t len) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  munmap(copy + len - page, 2 * page);
}
#endif

/* ── ring factory ─────────────────────────────────────────────────────── */

struct rte_ring* ut_ring_create(const char* name, unsigned int size) {
  return rte_ring_create(name, size, rte_socket_id(), RING_F_SP_ENQ | RING_F_SC_DEQ);
}

/* ── drain helper ─────────────────────────────────────────────────────── */

void ut_ring_drain(struct rte_ring* ring) {
  if (!ring) return;
  struct rte_mbuf* pkt = NULL;
  while (rte_ring_sc_dequeue(ring, (void**)&pkt) == 0) rte_pktmbuf_free(pkt);
}

/* ── HW RX timestamp mock ─────────────────────────────────────────────── */

static int g_rx_timestamp_offset = -1;
static uint64_t g_rx_timestamp_flag;

int ut_register_hw_rx_timestamp(void) {
  if (g_rx_timestamp_offset < 0 && rte_mbuf_dyn_rx_timestamp_register(
                                       &g_rx_timestamp_offset, &g_rx_timestamp_flag) < 0)
    return -1;
  return g_rx_timestamp_offset;
}

uint64_t ut_hw_rx_timestamp_flag(void) {
  if (ut_register_hw_rx_timestamp() < 0) return 0;
  return g_rx_timestamp_flag;
}

void ut_mbuf_set_hw_timestamp(struct rte_mbuf* mbuf, int dynfield_offset,
                              uint64_t raw_ns) {
  *RTE_MBUF_DYNFIELD(mbuf, dynfield_offset, rte_mbuf_timestamp_t*) = raw_ns;
  mbuf->ol_flags |= ut_hw_rx_timestamp_flag();
}

uint64_t ut_rte_alloc_count(void) {
  uint64_t count = 0;
  for (unsigned int i = 0; i < rte_socket_count(); i++) {
    struct rte_malloc_socket_stats stats;
    if (rte_malloc_get_socket_stats(rte_socket_id_by_idx(i), &stats) == 0)
      count += stats.alloc_count;
  }
  return count;
}

/* ── fake clock ───────────────────────────────────────────────────────── */

static bool g_clock_on;
static uint64_t g_clock_ns;
static uint64_t g_clock_step_ns;

void ut_clock_start(uint64_t now_ns, uint64_t step_ns) {
  g_clock_on = true;
  g_clock_ns = now_ns;
  g_clock_step_ns = step_ns;
}

void ut_clock_stop(void) {
  g_clock_on = false;
}

bool ut_clock_on(void) {
  return g_clock_on;
}

uint64_t ut_clock_tick(void) {
  uint64_t now = g_clock_ns;
  g_clock_ns += g_clock_step_ns;
  return now;
}

uint64_t ut_clock_ns(void) {
  return g_clock_ns;
}
