/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * Shared infrastructure for unit test harnesses.
 * Provides idempotent EAL init, mempool, ring factory, and PTP stubs.
 *
 * This header is safe to include from any C translation unit — it does
 * NOT include internal MTL headers.
 */

#ifndef _UT_COMMON_H_
#define _UT_COMMON_H_

#include <pthread.h>
#include <rte_eal.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_ring.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UT_POOL_SIZE 2048
#define UT_RING_SIZE 512

/** Initialise DPDK EAL (idempotent — safe to call from multiple harnesses). */
int ut_eal_init(void);

/** The first max CPUs the process may run on, as before ut_eal_init() pinned the caller
 * to its main lcore, in cpus. Returns how many it wrote. */
int ut_cpus_allowed(int* cpus, int max);

/** Pin a busy-spin thread to an allowed CPU of its own: every thread starts on the one
 * CPU of the EAL main lcore, where spinning threads starve each other. Best-effort:
 * threads share CPUs when slot exceeds the spare ones. */
void ut_pin_worker(pthread_t thread, int slot);

/** Return the shared mempool (created on first call after ut_eal_init). */
struct rte_mempool* ut_pool(void);

/** Create an SP/SC ring with the given name and size.  Caller owns the ring. */
struct rte_ring* ut_ring_create(const char* name, unsigned int size);

/** Drain all mbufs from a ring and free them. */
void ut_ring_drain(struct rte_ring* ring);

/** Register (once) the real DPDK RX-timestamp mbuf dynfield used by
 *  mt_mbuf_time_stamp()'s HW path. Returns the dynfield offset. */
int ut_register_hw_rx_timestamp(void);

/** Return the validity flag registered with the HW RX timestamp dynfield. */
uint64_t ut_hw_rx_timestamp_flag(void);

/** Stamp mbuf's HW RX-timestamp dynfield with a raw nanosecond value. */
void ut_mbuf_set_hw_timestamp(struct rte_mbuf* mbuf, int dynfield_offset,
                              uint64_t raw_ns);

/** Copy len bytes, at most a page, so that the last one is the last byte before a
 *  PROT_NONE page and a read past them faults; abort() on failure. Free the copy
 *  with ut_guarded_free(). */
uint8_t* ut_guarded_copy(const void* bytes, size_t len);
void ut_guarded_free(uint8_t* copy, size_t len);

/** Wait until n threads are blocked on cond. A test that signals before the thread it
 *  wakes waits proves nothing, and a sleep cannot tell. False after 10 s. */
bool ut_cond_wait_blocked(pthread_cond_t* cond, unsigned int n);

/** n zeroed pages of UT_SPLIT_PAGE bytes, adjacent in VA and known to EAL as memory whose
 *  IOVAs are not contiguous: what mtl_hp_malloc() gives in IOVA PA mode across hugepages.
 *  NULL on failure. */
#define UT_SPLIT_PAGE 4096
#define UT_SPLIT_PAGES_MAX 16
uint8_t* ut_split_pages_alloc(unsigned int n);
void ut_split_pages_free(uint8_t* va, unsigned int n);
/** What a device reaches at iova: the address of its len bytes in the n pages at va, NULL
 *  when they are not all in one of them. */
uint8_t* ut_split_pages_at(uint8_t* va, unsigned int n, rte_iova_t iova, size_t len);

/** Number of live rte_malloc allocations, summed over all sockets. */
uint64_t ut_rte_alloc_count(void);

/* Fake TSC for the mt_get_tsc() seams of the harnesses, off until started: each
 * ut_clock_tick() then returns the time and advances it by step_ns. */
void ut_clock_start(uint64_t now_ns, uint64_t step_ns);
void ut_clock_stop(void);
bool ut_clock_on(void);
uint64_t ut_clock_tick(void);
uint64_t ut_clock_ns(void);

#ifdef __cplusplus
}
#endif

#endif /* _UT_COMMON_H_ */
