/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for ST40p (ancillary) TX pipeline-layer unit tests.
 * Includes the production translation unit so the file-local transport
 * callbacks (tx_st40p_next_frame / tx_st40p_frame_done) are reachable, and
 * hand-initialises the ctx without a transport. st40_tx_create() is a stub that
 * keeps the ops it gets, so create_transport can run alone.
 */

#include <stdlib.h>
#include <string.h>

#define st40_tx_create ut40p_tx_capture_create
#undef MTL_HAS_USDT
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "st2110/pipeline/st40_pipeline_tx.c"
#pragma GCC diagnostic pop
#undef st40_tx_create

#include "common/ut_common.h"

struct ut40p_tx_ctx {
  struct mtl_main_impl impl;
  struct st40p_tx_ctx pipeline;
  struct st40p_tx_frame* framebuffs;
  struct st40_frame* anc_frames; /* put_frame writes anc_frame->meta_num/data_size */
  int framebuff_cnt;
  bool blocking;
};

#include "pipeline/st40p_tx_harness.h"

int ut40p_tx_init(void) {
  return ut_eal_init();
}

ut40p_tx_ctx* ut40p_tx_ctx_create(int framebuff_cnt) {
  ut40p_tx_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->framebuff_cnt = framebuff_cnt;
  ctx->impl.type = MT_HANDLE_MAIN;

  ctx->framebuffs = calloc(framebuff_cnt, sizeof(struct st40p_tx_frame));
  ctx->anc_frames = calloc(framebuff_cnt, sizeof(struct st40_frame));
  if (!ctx->framebuffs || !ctx->anc_frames) {
    free(ctx->anc_frames);
    free(ctx->framebuffs);
    free(ctx);
    return NULL;
  }
  for (int i = 0; i < framebuff_cnt; i++) {
    ctx->framebuffs[i].stat = ST40P_TX_FRAME_FREE;
    ctx->framebuffs[i].idx = i;
    /* mirrors production init: put_frame() recovers framebuf via frame_info->priv */
    ctx->framebuffs[i].frame_info.priv = &ctx->framebuffs[i];
    /* put_frame() writes meta_num/data_size into the assigned anc frame */
    ctx->framebuffs[i].anc_frame = &ctx->anc_frames[i];
  }

  struct st40p_tx_ctx* p = &ctx->pipeline;
  p->impl = &ctx->impl;
  p->idx = 0;
  p->socket_id = rte_socket_id();
  p->type = MT_ST40_HANDLE_PIPELINE_TX;
  p->framebuff_cnt = framebuff_cnt;
  p->framebuffs = ctx->framebuffs;
  p->ready = true;
  p->transport = (st40_tx_handle)(uintptr_t)0x1;
  p->block_get = false;
  p->frames_per_sec = 1000;
  /* ops.flags left 0: no DROP_WHEN_LATE / USER_PACING, so tx_st40p_if_frame_late
   * returns immediately and next_frame never touches the (absent) transport. */

  return ctx;
}

void ut40p_tx_ctx_destroy(ut40p_tx_ctx* ctx) {
  if (!ctx) return;
  if (ctx->blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.block_wake_cond);
  }
  free(ctx->anc_frames);
  free(ctx->framebuffs);
  free(ctx);
}

void ut40p_tx_ctx_enable_blocking(ut40p_tx_ctx* ctx, uint64_t timeout_ns) {
  struct st40p_tx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->block_timeout_ns = timeout_ns;
  p->wake_on_destroy = (void (*)(void*))tx_st40p_block_wake;
  p->block_get = true;
  ctx->blocking = true;
}

void ut40p_tx_wake_block(ut40p_tx_ctx* ctx) {
  st40p_tx_wake_block(&ctx->pipeline);
}

void ut40p_tx_frame_free_wake(ut40p_tx_ctx* ctx) {
  tx_st40p_notify_frame_available(&ctx->pipeline);
}

void ut40p_tx_force_destroying(ut40p_tx_ctx* ctx) {
  atomic_store_explicit(&ctx->pipeline.lc_destroying, 1, memory_order_release);
}

void ut40p_tx_begin_destroy(ut40p_tx_ctx* ctx) {
  struct st40p_tx_ctx* p = &ctx->pipeline;
  mt_handle_begin_destroy(&p->lc_destroying, &p->type, MT_ST40_HANDLE_PIPELINE_TX);
  tx_st40p_block_wake(p);
}

int ut40p_tx_framebuff_cnt(const ut40p_tx_ctx* ctx) {
  return ctx->framebuff_cnt;
}

struct st40_frame_info* ut40p_tx_get_frame(ut40p_tx_ctx* ctx) {
  return st40p_tx_get_frame(&ctx->pipeline);
}

int ut40p_tx_put_frame(ut40p_tx_ctx* ctx, struct st40_frame_info* frame) {
  return st40p_tx_put_frame(&ctx->pipeline, frame);
}

int ut40p_tx_put_frame_abort(ut40p_tx_ctx* ctx, struct st40_frame_info* frame) {
  return st40p_tx_put_frame_abort(&ctx->pipeline, frame);
}

int ut40p_tx_next_frame(ut40p_tx_ctx* ctx, uint16_t* idx) {
  struct st40_tx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  return tx_st40p_next_frame(&ctx->pipeline, idx, &meta);
}

int ut40p_tx_next_frame_meta(ut40p_tx_ctx* ctx, uint16_t* idx,
                             struct st40_tx_frame_meta* meta) {
  return tx_st40p_next_frame(&ctx->pipeline, idx, meta);
}

int ut40p_tx_frame_done(ut40p_tx_ctx* ctx, uint16_t idx) {
  struct st40_tx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  return tx_st40p_frame_done(&ctx->pipeline, idx, &meta);
}

void ut40p_tx_set_frame_ready(ut40p_tx_ctx* ctx, int idx) {
  atomic_store_explicit(&ctx->framebuffs[idx].stat, ST40P_TX_FRAME_READY,
                        memory_order_release);
}

int ut40p_tx_frame_idx(const struct st40_frame_info* frame) {
  const struct st40p_tx_frame* framebuff = frame->priv;
  return framebuff->idx;
}

int ut40p_tx_all_free(const ut40p_tx_ctx* ctx) {
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    if (ctx->framebuffs[i].stat != ST40P_TX_FRAME_FREE) return 0;
  }
  return 1;
}

int ut40p_tx_frame_stat(const ut40p_tx_ctx* ctx, int i) {
  return (int)ctx->framebuffs[i].stat;
}

uint64_t ut40p_tx_stat_frames_sent(const ut40p_tx_ctx* ctx) {
  return ctx->pipeline.stat_frames_sent;
}

static struct st40_tx_ops ut40p_tx_transport_ops;

st40_tx_handle ut40p_tx_capture_create(mtl_handle mt, struct st40_tx_ops* ops) {
  (void)mt;
  ut40p_tx_transport_ops = *ops;
  return NULL;
}

void ut40p_tx_set_notify_frame_late(ut40p_tx_ctx* ctx,
                                    int (*cb)(void* priv, uint64_t epoch_skipped),
                                    void* priv) {
  ctx->pipeline.ops.notify_frame_late = cb;
  ctx->pipeline.ops.priv = priv;
}

int ut40p_tx_transport_report_late(ut40p_tx_ctx* ctx, uint64_t epoch_skipped) {
  memset(&ut40p_tx_transport_ops, 0, sizeof(ut40p_tx_transport_ops));
  st40_tx_handle transport = ctx->pipeline.transport;
  tx_st40p_create_transport(&ctx->impl, &ctx->pipeline, &ctx->pipeline.ops);
  ctx->pipeline.transport = transport;
  if (!ut40p_tx_transport_ops.notify_frame_late) return -ENOENT;
  return ut40p_tx_transport_ops.notify_frame_late(ut40p_tx_transport_ops.priv,
                                                  epoch_skipped);
}

void ut40p_tx_transport_ops_of(ut40p_tx_ctx* ctx, const struct st40p_tx_ops* ops,
                               struct st40_tx_ops* out) {
  struct st40p_tx_ops copy = *ops;
  memset(&ut40p_tx_transport_ops, 0, sizeof(ut40p_tx_transport_ops));
  st40_tx_handle transport = ctx->pipeline.transport;
  tx_st40p_create_transport(&ctx->impl, &ctx->pipeline, &copy);
  ctx->pipeline.transport = transport;
  *out = ut40p_tx_transport_ops;
}

void ut40p_tx_ctx_set_flags(ut40p_tx_ctx* ctx, uint32_t flags) {
  ctx->pipeline.ops.flags = flags;
}

void ut40p_tx_set_max_udw_buff_size(ut40p_tx_ctx* ctx, uint32_t size) {
  ctx->pipeline.ops.max_udw_buff_size = size;
  for (int i = 0; i < ctx->framebuff_cnt; i++)
    ctx->framebuffs[i].frame_info.udw_buffer_size = size;
}

const struct st40_frame* ut40p_tx_anc_frame(const ut40p_tx_ctx* ctx, int idx) {
  return &ctx->anc_frames[idx];
}

st40p_tx_handle ut40p_tx_handle(ut40p_tx_ctx* ctx) {
  return &ctx->pipeline;
}

int ut40p_tx_fbs_init_uinit(uint16_t framebuff_cnt, uint32_t max_udw_buff_size) {
  struct st40p_tx_ctx* p = calloc(1, sizeof(*p));
  if (!p) return -ENOMEM;
  p->socket_id = rte_socket_id();
  p->framebuff_cnt = framebuff_cnt;
  p->ops.max_udw_buff_size = max_udw_buff_size;

  int ret = tx_st40p_init_fbs(p, &p->ops);
  tx_st40p_uinit_fbs(p);
  free(p);
  return ret;
}

void ut40p_tx_set_notify_frame_done(ut40p_tx_ctx* ctx,
                                    int (*cb)(void* priv, struct st40_frame_info* frame),
                                    void* priv) {
  ctx->pipeline.ops.notify_frame_done = cb;
  ctx->pipeline.ops.priv = priv;
}

static int ut40p_tx_warns;

static void ut40p_tx_count_warns(enum mtl_log_level level, const char* format, ...) {
  MTL_MAY_UNUSED(format);
  if (level == MTL_LOG_LEVEL_WARNING) ut40p_tx_warns++;
}

int ut40p_tx_uinit_warns(ut40p_tx_ctx* ctx) {
  struct st40p_tx_ctx* p = &ctx->pipeline;
  size_t size = sizeof(*ctx->framebuffs) * ctx->framebuff_cnt;
  enum mtl_log_level level = mt_get_log_global_level();

  /* the uinit rte_frees the array, the harness one is from calloc */
  p->framebuffs = mt_rte_zmalloc_socket(size, p->socket_id);
  if (!p->framebuffs) {
    p->framebuffs = ctx->framebuffs;
    return -ENOMEM;
  }
  memcpy(p->framebuffs, ctx->framebuffs, size);
  ut40p_tx_warns = 0;
  mt_set_log_global_level(MTL_LOG_LEVEL_WARNING);
  mtl_set_log_printer(ut40p_tx_count_warns);
  tx_st40p_uinit_fbs(p);
  mtl_set_log_printer(NULL);
  mt_set_log_global_level(level);
  p->framebuffs = ctx->framebuffs;
  return ut40p_tx_warns;
}
