/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for ST30p (audio) pipeline-layer unit tests.
 * Mirrors st20p_harness in spirit: drives rx_st30p_frame_ready() directly
 * and stubs the transport-side libmtl symbols that put_frame / overlay
 * paths reference.
 */

#include <stdlib.h>
#include <string.h>

#undef MTL_HAS_USDT
/*
 * The pipeline calls transport-layer st30_rx_* entry points that are
 * also defined for real by st_rx_audio_session.c (pulled into this same
 * binary via session/st30_harness.c). Redirect them to distinctly named
 * local stubs at compile time so the two definitions can never collide
 * as global symbols — relying on the linker's multiple-definition
 * resolution order is fragile and previously picked the real,
 * HW-backed symbol here, which dereferenced our fake transport handle
 * and crashed.
 */
#define st30_rx_put_framebuff ut30p_stub_put_framebuff
#define st30_rx_get_session_stats ut30p_stub_get_session_stats
#define st30_rx_reset_session_stats ut30p_stub_reset_session_stats
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "st2110/pipeline/st30_pipeline_rx.c"
#pragma GCC diagnostic pop
#undef st30_rx_put_framebuff
#undef st30_rx_get_session_stats
#undef st30_rx_reset_session_stats

#undef st30_rx_get_session_stats
#undef st30_rx_put_framebuff
#undef st30_rx_reset_session_stats

#include "common/ut_common.h"

/* libmtl stubs, named distinctly from the real st30_rx_* symbols and
 * wired in via the #define redirection above. */

int ut30p_stub_put_framebuff(st30_rx_handle handle, void* frame) {
  (void)handle;
  (void)frame;
  return 0;
}

int ut30p_stub_get_session_stats(st30_rx_handle handle,
                                 struct st30_rx_user_stats* stats) {
  (void)handle;
  if (stats) memset(stats, 0, sizeof(*stats));
  return 0;
}

int ut30p_stub_reset_session_stats(st30_rx_handle handle) {
  (void)handle;
  return 0;
}

struct ut30p_ctx {
  struct mtl_main_impl impl;
  struct st30p_rx_ctx pipeline;
  struct st30p_rx_frame* framebuffs;
  int framebuff_cnt;
  bool blocking;
};

#include "pipeline/st30p_harness.h"

int ut30p_init(void) {
  return ut_eal_init();
}

ut30p_ctx* ut30p_ctx_create(int framebuff_cnt) {
  ut30p_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->framebuff_cnt = framebuff_cnt;
  ctx->impl.type = MT_HANDLE_MAIN;

  ctx->framebuffs = calloc(framebuff_cnt, sizeof(struct st30p_rx_frame));
  if (!ctx->framebuffs) {
    free(ctx);
    return NULL;
  }
  for (int i = 0; i < framebuff_cnt; i++) {
    ctx->framebuffs[i].stat = ST30P_RX_FRAME_FREE;
    ctx->framebuffs[i].idx = i;
    /* mirrors production init: put_frame() recovers framebuf via frame->priv,
     * and both sizes start at framebuff_size */
    ctx->framebuffs[i].frame.priv = &ctx->framebuffs[i];
    ctx->framebuffs[i].frame.buffer_size = ctx->framebuffs[i].frame.data_size =
        UT30P_FRAMEBUFF_SIZE;
  }

  struct st30p_rx_ctx* p = &ctx->pipeline;
  p->impl = &ctx->impl;
  p->idx = 0;
  p->socket_id = rte_socket_id();
  p->type = MT_ST30_HANDLE_PIPELINE_RX;
  p->framebuff_cnt = framebuff_cnt;
  p->framebuffs = ctx->framebuffs;
  p->ops.framebuff_size = UT30P_FRAMEBUFF_SIZE;
  p->usdt_dump_fd = -1;
  p->ready = true;
  p->transport = (st30_rx_handle)(uintptr_t)0x1;

  return ctx;
}

void ut30p_ctx_destroy(ut30p_ctx* ctx) {
  if (!ctx) return;
  if (ctx->blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.block_wake_cond);
  }
  free(ctx->framebuffs);
  free(ctx);
}

void ut30p_ctx_enable_blocking(ut30p_ctx* ctx, uint64_t timeout_ns) {
  struct st30p_rx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->block_timeout_ns = timeout_ns;
  p->block_get = true;
  ctx->blocking = true;
}

void ut30p_begin_destroy(ut30p_ctx* ctx) {
  struct st30p_rx_ctx* p = &ctx->pipeline;
  mt_handle_begin_destroy(&p->lc_destroying, &p->type, MT_ST30_HANDLE_PIPELINE_RX);
  rx_st30p_block_wake(p);
}

int ut30p_inject_frame(ut30p_ctx* ctx, enum st_frame_status status, uint32_t timestamp) {
  struct st30_rx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  meta.timestamp = timestamp;
  meta.rtp_timestamp = timestamp;
  meta.frame_recv_size = 1;
  meta.status = status;

  static uint8_t dummy_frame_storage;
  return rx_st30p_frame_ready(&ctx->pipeline, &dummy_frame_storage, &meta);
}

struct st30_frame* ut30p_get_frame(ut30p_ctx* ctx) {
  return st30p_rx_get_frame(&ctx->pipeline);
}

int ut30p_put_frame(ut30p_ctx* ctx, struct st30_frame* frame) {
  return st30p_rx_put_frame(&ctx->pipeline, frame);
}

int ut30p_frame_idx(const struct st30_frame* frame) {
  const struct st30p_rx_frame* framebuff = frame->priv;
  return framebuff->idx;
}

int ut30p_framebuff_cnt(const ut30p_ctx* ctx) {
  return ctx->framebuff_cnt;
}

int ut30p_frame_stat(const ut30p_ctx* ctx, int i) {
  return (int)ctx->framebuffs[i].stat;
}

uint64_t ut30p_stat_frames_received(const ut30p_ctx* ctx) {
  return ctx->pipeline.stat_frames_received;
}

uint64_t ut30p_stat_frames_dropped(const ut30p_ctx* ctx) {
  return ctx->pipeline.stat_frames_dropped;
}

uint64_t ut30p_stat_frames_corrupted(const ut30p_ctx* ctx) {
  return ctx->pipeline.stat_frames_corrupted;
}

uint32_t ut30p_stat_busy(const ut30p_ctx* ctx) {
  return ctx->pipeline.stat_busy;
}

int ut30p_get_session_stats(ut30p_ctx* ctx, struct st30_rx_user_stats* stats) {
  return st30p_rx_get_session_stats(&ctx->pipeline, stats);
}

int ut30p_reset_session_stats(ut30p_ctx* ctx) {
  return st30p_rx_reset_session_stats(&ctx->pipeline);
}

st30p_rx_handle ut30p_handle(ut30p_ctx* ctx) {
  return &ctx->pipeline;
}

void ut30p_force_destroying(ut30p_ctx* ctx) {
  atomic_store_explicit(&ctx->pipeline.lc_destroying, 1, memory_order_release);
}

int ut30p_get_queue_meta(ut30p_ctx* ctx, struct st_queue_meta* meta) {
  return st30p_rx_get_queue_meta(&ctx->pipeline, meta);
}

void ut30p_lock_block_mutex(ut30p_ctx* ctx) {
  mt_pthread_mutex_lock(&ctx->pipeline.block_wake_mutex);
}

void ut30p_post_wake_locked(ut30p_ctx* ctx) {
  ctx->pipeline.block_wake_pending = true;
  mt_pthread_cond_broadcast(&ctx->pipeline.block_wake_cond);
}

void ut30p_unlock_block_mutex(ut30p_ctx* ctx) {
  mt_pthread_mutex_unlock(&ctx->pipeline.block_wake_mutex);
}

void ut30p_set_ready_no_notify(ut30p_ctx* ctx, int idx) {
  atomic_store_explicit(&ctx->framebuffs[idx].stat, ST30P_RX_FRAME_READY,
                        memory_order_release);
}

#include "experimental/media_status_harness.h"

UT_MEDIA_NUMBERS(ut30p_media_numbers, ut30p_ctx, st30p_rx_media_status,
                 struct st_rx_audio_session_handle_impl, struct st_rx_audio_session_impl,
                 {
                   ut_numbers_rx(&s->port_user_stats.common);
                   ut_numbers_misfits(s->misfits);
                   s->port_user_stats.stat_slot_get_frame_fail = UT_NUM_NO_FRAME;
                   s->port_user_stats.stat_frames_incomplete = UT_NUM_INCOMPLETE;
                 })
