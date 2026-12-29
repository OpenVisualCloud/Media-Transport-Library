/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for the frame slot pool of the pipelines. Includes the production
 * translation unit, so a sanitizer build instruments it too.
 */

#include "pipeline/st_frame_pool_harness.h"

#include <stdlib.h>

#include "mt_main.h"

static _Thread_local ut_fp_hook_fn ut_fp_hook;
static _Thread_local void* ut_fp_hook_arg;

static int ut_fp_mutex_lock(pthread_mutex_t* mutex) {
  if (ut_fp_hook) ut_fp_hook(UT_FP_LOCK, ut_fp_hook_arg);
  return mt_pthread_mutex_lock(mutex);
}

static int ut_fp_mutex_unlock(pthread_mutex_t* mutex) {
  int ret = mt_pthread_mutex_unlock(mutex);
  if (ut_fp_hook) ut_fp_hook(UT_FP_UNLOCK, ut_fp_hook_arg);
  return ret;
}

static int ut_fp_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex,
                                const struct timespec* time) {
  if (!ut_fp_hook) return mt_pthread_cond_timedwait(cond, mutex, time);
  ut_fp_hook(UT_FP_SLEEP, ut_fp_hook_arg);
  return ETIMEDOUT;
}

#define mt_pthread_mutex_lock ut_fp_mutex_lock
#define mt_pthread_mutex_unlock ut_fp_mutex_unlock
#define mt_pthread_cond_timedwait ut_fp_cond_timedwait
#include "st2110/pipeline/st_frame_pool.c"

struct ut_fp_frame {
  struct st_frame_slot slot;
  uint64_t payload;
};

struct ut_fp_ctx {
  struct st_frame_pool pool;
  struct st_frame_waiter waiter[2];
  _Atomic uint32_t lc_destroying;
  struct ut_fp_frame* frames;
};

ut_fp_ctx* ut_fp_create(int cnt, uint64_t timeout_ns) {
  ut_fp_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->frames = calloc(cnt, sizeof(*ctx->frames));
  if (!ctx->frames) {
    free(ctx);
    return NULL;
  }
  st_frame_pool_init(&ctx->pool, ctx->frames, sizeof(*ctx->frames), cnt);
  st_frame_waiter_init(&ctx->waiter[UT_FP_APP], true, ST_FRAME_WAKE_WAITING_ONLY);
  st_frame_waiter_init(&ctx->waiter[UT_FP_CODEC], true, ST_FRAME_WAKE_KEPT);
  ctx->waiter[UT_FP_APP].timeout_ns = timeout_ns;
  ctx->waiter[UT_FP_CODEC].timeout_ns = timeout_ns;
  return ctx;
}

void ut_fp_destroy(ut_fp_ctx* ctx) {
  st_frame_waiter_uinit(&ctx->waiter[UT_FP_APP]);
  st_frame_waiter_uinit(&ctx->waiter[UT_FP_CODEC]);
  free(ctx->frames);
  free(ctx);
}

static int ut_fp_idx(struct ut_fp_frame* frame) {
  return frame ? frame->slot.idx : -1;
}

int ut_fp_claim_wait(ut_fp_ctx* ctx, enum ut_fp_waiter w, int cursor,
                     enum ut_fp_stat from, enum ut_fp_stat to) {
  uint16_t start = cursor;
  return ut_fp_idx(st_frame_pool_claim_wait(
      &ctx->pool, &ctx->waiter[w], &ctx->lc_destroying, cursor < 0 ? NULL : &start, from,
      to, w == UT_FP_APP ? ST_FRAME_WAIT_END_GIVE_BACK : ST_FRAME_WAIT_END_CLAIM_AGAIN));
}

void ut_fp_set_hook(ut_fp_hook_fn fn, void* arg) {
  ut_fp_hook = fn;
  ut_fp_hook_arg = arg;
}

void ut_fp_pool_uinit(ut_fp_ctx* ctx) {
  st_frame_pool_uinit(&ctx->pool);
}

const void* ut_fp_slots(ut_fp_ctx* ctx) {
  return ctx->pool.slots;
}

int ut_fp_cnt(ut_fp_ctx* ctx) {
  return ctx->pool.cnt;
}

int ut_fp_find(ut_fp_ctx* ctx, int start, enum ut_fp_stat stat) {
  return ut_fp_idx(st_frame_pool_find(&ctx->pool, start, stat));
}

int ut_fp_find_oldest(ut_fp_ctx* ctx, enum ut_fp_stat stat) {
  return ut_fp_idx(st_frame_pool_find_oldest(&ctx->pool, stat));
}

int ut_fp_stat(ut_fp_ctx* ctx, int idx) {
  return (int)st_frame_slot_get(&ctx->frames[idx].slot);
}

void ut_fp_set(ut_fp_ctx* ctx, int idx, enum ut_fp_stat stat) {
  st_frame_slot_set(&ctx->frames[idx].slot, stat);
}

void ut_fp_set_seq(ut_fp_ctx* ctx, int idx, uint32_t seq_number) {
  ctx->frames[idx].slot.seq_number = seq_number;
}

void ut_fp_stat_str(ut_fp_ctx* ctx, char* str, size_t size) {
  static const char* names[UT_FP_STAT_MAX] = {"F", "U", "R", "C"};
  st_frame_pool_stat_str(&ctx->pool, names, UT_FP_STAT_MAX, str, size);
}

void ut_fp_notify(ut_fp_ctx* ctx, enum ut_fp_waiter w) {
  st_frame_waiter_notify(&ctx->waiter[w]);
}

void ut_fp_wake_block(ut_fp_ctx* ctx, enum ut_fp_waiter w) {
  st_frame_waiter_wake_block(&ctx->waiter[w]);
}

void ut_fp_force_destroying(ut_fp_ctx* ctx) {
  atomic_store_explicit(&ctx->lc_destroying, 1, memory_order_seq_cst);
}

void ut_fp_begin_destroy(ut_fp_ctx* ctx) {
  ut_fp_force_destroying(ctx);
  st_frame_waiter_wake_destroy(&ctx->waiter[UT_FP_APP]);
  st_frame_waiter_wake_destroy(&ctx->waiter[UT_FP_CODEC]);
}

uint64_t* ut_fp_payload(ut_fp_ctx* ctx, int idx) {
  return &ctx->frames[idx].payload;
}
