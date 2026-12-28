/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C API of the st_frame_pool harness: one pool with the two waiters of a TX pipeline.
 * Threads wait for a free slot on `app` and for a ready one on `codec`.
 */

#ifndef _UT_ST_FRAME_POOL_HARNESS_H_
#define _UT_ST_FRAME_POOL_HARNESS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum ut_fp_stat {
  UT_FP_FREE = 0,
  UT_FP_IN_USER,
  UT_FP_READY,
  UT_FP_IN_CODEC,
  UT_FP_STAT_MAX,
};

/* The two mixes of enum st_frame_wake and enum st_frame_wait_end that most pipelines use.
 */
enum ut_fp_waiter {
  UT_FP_APP = 0, /* WAKE_WAITING_ONLY and END_GIVE_BACK, as the get_frame of st30p TX */
  UT_FP_CODEC,   /* WAKE_KEPT and END_CLAIM_AGAIN, as a codec and the get_frame of RX */
};

/* The steps of a wait where another thread can come between. */
enum ut_fp_step {
  UT_FP_LOCK,
  UT_FP_SLEEP,
  UT_FP_UNLOCK,
};
typedef void (*ut_fp_hook_fn)(enum ut_fp_step step, void* arg);

typedef struct ut_fp_ctx ut_fp_ctx;

/** A pool of `cnt` free slots; both waiters block up to timeout_ns. */
ut_fp_ctx* ut_fp_create(int cnt, uint64_t timeout_ns);
void ut_fp_destroy(ut_fp_ctx* ctx);

/** Index of the claimed slot, -1 if none. Scans from `cursor`; -1 passes no cursor. */
int ut_fp_claim_wait(ut_fp_ctx* ctx, enum ut_fp_waiter w, int cursor,
                     enum ut_fp_stat from, enum ut_fp_stat to);
/** What a pipeline does before it frees its frame array. */
void ut_fp_pool_uinit(ut_fp_ctx* ctx);
/** What the pool holds: the frame array and its length. */
const void* ut_fp_slots(ut_fp_ctx* ctx);
int ut_fp_cnt(ut_fp_ctx* ctx);
int ut_fp_find(ut_fp_ctx* ctx, int start, enum ut_fp_stat stat);
int ut_fp_find_oldest(ut_fp_ctx* ctx, enum ut_fp_stat stat);
int ut_fp_stat(ut_fp_ctx* ctx, int idx);
void ut_fp_set(ut_fp_ctx* ctx, int idx, enum ut_fp_stat stat);
void ut_fp_set_seq(ut_fp_ctx* ctx, int idx, uint32_t seq_number);
void ut_fp_stat_str(ut_fp_ctx* ctx, char* str, size_t size);

void ut_fp_notify(ut_fp_ctx* ctx, enum ut_fp_waiter w);
void ut_fp_wake_block(ut_fp_ctx* ctx, enum ut_fp_waiter w);
/** Calls fn before a wait of this thread locks its mutex, in place of its sleep (which
 * then ends as a timeout) and after it unlocked. NULL removes it. */
void ut_fp_set_hook(ut_fp_hook_fn fn, void* arg);

/** Set lc_destroying and wake no waiter. */
void ut_fp_force_destroying(ut_fp_ctx* ctx);
/** What the pipelines' free does first: set lc_destroying, then wake every waiter. */
void ut_fp_begin_destroy(ut_fp_ctx* ctx);

/** The frame behind the slot. Plain memory: only the owner of the slot may touch it. */
uint64_t* ut_fp_payload(ut_fp_ctx* ctx, int idx);

#ifdef __cplusplus
}
#endif

#endif
