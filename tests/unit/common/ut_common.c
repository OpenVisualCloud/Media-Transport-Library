/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * Shared infrastructure for unit test harnesses.
 */

#define _GNU_SOURCE /* sched_getaffinity(), pthread_setaffinity_np() */
#include "ut_common.h"

#include <pthread.h>
#include <rte_malloc.h>
#include <rte_mbuf_dyn.h>
#include <rte_memory.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* ── globals ──────────────────────────────────────────────────────────── */

static bool g_eal_ready;
static struct rte_mempool* g_pool;
static cpu_set_t g_cpus_allowed;

/* ── EAL init ─────────────────────────────────────────────────────────── */

int ut_eal_init(void) {
  if (g_eal_ready && g_pool) return 0;

  if (!g_eal_ready) {
    static char a0[] = "unit_test";
    static char a1[] = "--no-huge";
    static char a2[] = "--no-shconf";
    static char a3[32];
    static char a4[] = "-n1";
    static char a5[] = "--no-pci";
    static char* args[] = {a0, a1, a2, a3, a4, a5};
    if (sched_getaffinity(0, sizeof(g_cpus_allowed), &g_cpus_allowed))
      CPU_ZERO(&g_cpus_allowed);
    int cpu = 0;
    ut_cpus_allowed(&cpu, 1);
    snprintf(a3, sizeof(a3), "--lcores=0@%d", cpu);
    if (rte_eal_init(RTE_DIM(args), args) < 0) return -1;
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

void ut_pin_worker(pthread_t thread, int slot) {
  int cpus[CPU_SETSIZE];
  int n = ut_cpus_allowed(cpus, CPU_SETSIZE);
  cpu_set_t one;

  if (n <= 1) return;
  CPU_ZERO(&one);
  CPU_SET(cpus[1 + slot % (n - 1)], &one); /* cpus[0] is the EAL main lcore */
  pthread_setaffinity_np(thread, sizeof(one), &one);
}

/* ── pool accessor ────────────────────────────────────────────────────── */

struct rte_mempool* ut_pool(void) {
  return g_pool;
}

/* ── guard page ───────────────────────────────────────────────────────── */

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

/* ── memory with split IOVAs ──────────────────────────────────────────── */

uint8_t* ut_split_pages_alloc(unsigned int n) {
  static rte_iova_t next_iova = 0x40000000;
  rte_iova_t iovas[UT_SPLIT_PAGES_MAX];
  size_t len = (size_t)n * UT_SPLIT_PAGE;

  if (!n || n > UT_SPLIT_PAGES_MAX) return NULL;
  uint8_t* va =
      mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (va == MAP_FAILED) return NULL;
  /* descending, with a hole after each */
  for (unsigned int i = 0; i < n; i++)
    iovas[i] = next_iova + (rte_iova_t)(n - 1 - i) * 2 * UT_SPLIT_PAGE;
  if (rte_extmem_register(va, len, iovas, n, UT_SPLIT_PAGE) < 0) {
    munmap(va, len);
    return NULL;
  }
  next_iova += (rte_iova_t)n * 2 * UT_SPLIT_PAGE;
  return va;
}

void ut_split_pages_free(uint8_t* va, unsigned int n) {
  if (!va) return;
  rte_extmem_unregister(va, (size_t)n * UT_SPLIT_PAGE);
  munmap(va, (size_t)n * UT_SPLIT_PAGE);
}

uint8_t* ut_split_pages_at(uint8_t* va, unsigned int n, rte_iova_t iova, size_t len) {
  for (unsigned int i = 0; i < n; i++) {
    uint8_t* page = va + (size_t)i * UT_SPLIT_PAGE;
    rte_iova_t start = rte_mem_virt2memseg(page, NULL)->iova;
    if (iova >= start && iova + len <= start + UT_SPLIT_PAGE)
      return page + (iova - start);
  }
  return NULL;
}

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

bool ut_cond_wait_blocked(pthread_cond_t* cond, unsigned int n) {
  for (int ms = 0; ms < 10000; ms++) {
    /* glibc counts the waiters of a condition variable in the bits above its flags */
    if (__atomic_load_n(&cond->__data.__wrefs, __ATOMIC_ACQUIRE) >> 3 >= n) return true;
    rte_delay_us_sleep(1000);
  }
  return false;
}
