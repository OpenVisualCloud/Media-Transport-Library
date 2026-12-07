/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Fault injection and resource accounting for the session attach tests: while armed,
 * the N-th fallible call a harness seam sees fails, and every resource a seam hands out
 * or takes back is counted by kind.
 */

#ifndef _UT_FAULT_H_
#define _UT_FAULT_H_

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum ut_res {
  UT_RES_MEM, /* mt_rte_zmalloc_socket() */
  UT_RES_POOL,
  UT_RES_RING,
  UT_RES_TXQ,
  UT_RES_RXQ,
  UT_RES_RTCP,
  UT_RES_PAD,
  UT_RES_DMA,
  UT_RES_MAX,
};

struct ut_res_count {
  int takes[UT_RES_MAX];
  int gives[UT_RES_MAX];
  int strays[UT_RES_MAX]; /* gives of nothing held: a double free */
  int calls;              /* the fallible calls made */
  long heap_elems;        /* DPDK heap elements left over */
  long heap_bytes;
};

/** Arms the seams; fail_at 0 fails no call. */
void ut_fault_arm(int fail_at);
/** Disarms the seams and reports what they saw since ut_fault_arm(). */
void ut_fault_disarm(struct ut_res_count* out);
bool ut_fault_on(void);
/** Counts a fallible call; true for the one that is to fail. */
bool ut_fault_hit(void);
void ut_res_take(enum ut_res kind, const void* p);
void ut_res_give(enum ut_res kind, const void* p);
/** The kind whose takes and gives differ or that has a stray give, -1 if none. */
int ut_res_unbalanced(const struct ut_res_count* c);
const char* ut_res_name(int kind);

#ifdef __cplusplus
}
#endif

#endif
