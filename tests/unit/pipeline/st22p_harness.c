/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for ST22p (compressed video) RX pipeline-layer concurrency unit
 * tests. Mirrors st30p_harness in spirit: drives rx_st22p_frame_ready()
 * directly in the derive path and stubs the transport-side libmtl symbol that
 * put_frame references.
 */

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The pipeline calls transport-layer st22_rx_* entry points that st20_harness.c
 * also pulls in for real via st_rx_video_api.c. Redirect st22_rx_put_framebuff to a
 * distinctly named local stub at compile time so the two objects cannot both define it
 * as a global symbol. */
#define st22_rx_put_framebuff ut22p_stub_put_framebuff
#define rv_st22_free ut22p_stub_rx_free
#undef MTL_HAS_USDT
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "st2110/pipeline/st22_pipeline_rx.c"
#pragma GCC diagnostic pop
#undef st22_rx_put_framebuff
#undef rv_st22_free

#include "common/ut_common.h"

static uint64_t ut22p_stub_calls;

int ut22p_stub_put_framebuff(st22_rx_handle handle, void* frame) {
  (void)frame;
  if (!handle) return -EIO; /* the real one would crash */
  __atomic_fetch_add(&ut22p_stub_calls, 1, __ATOMIC_RELAXED);
  return 0;
}

uint64_t ut22p_stub_call_count(void) {
  return __atomic_load_n(&ut22p_stub_calls, __ATOMIC_RELAXED);
}

struct ut22p_ctx {
  struct mtl_main_impl impl;
  struct st22p_rx_ctx pipeline;
  struct st22p_rx_frame* framebuffs;
  int framebuff_cnt;
  bool blocking;
  bool decode_blocking;
  struct st22_decode_dev_impl decode_dev;
};

#include "pipeline/st22p_harness.h"

int ut22p_init(void) {
  return ut_eal_init();
}

ut22p_ctx* ut22p_ctx_create(int framebuff_cnt) {
  ut22p_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->framebuff_cnt = framebuff_cnt;
  ctx->impl.type = MT_HANDLE_MAIN;

  ctx->framebuffs = calloc(framebuff_cnt, sizeof(struct st22p_rx_frame));
  if (!ctx->framebuffs) {
    free(ctx);
    return NULL;
  }
  for (int i = 0; i < framebuff_cnt; i++) {
    ctx->framebuffs[i].stat = ST22P_RX_FRAME_FREE;
    ctx->framebuffs[i].idx = i;
    /* derive frame_ready() copies dst = src, so the user frame (&dst) inherits
     * src.priv; seed src.priv so put_frame() recovers the framebuf. */
    ctx->framebuffs[i].src.priv = &ctx->framebuffs[i];
    ctx->framebuffs[i].dst.priv = &ctx->framebuffs[i];
  }

  struct st22p_rx_ctx* p = &ctx->pipeline;
  p->impl = &ctx->impl;
  p->idx = 0;
  p->socket_id = rte_socket_id();
  p->type = MT_ST22_HANDLE_PIPELINE_RX;
  p->framebuff_cnt = framebuff_cnt;
  p->framebuffs = ctx->framebuffs;
  p->ready = true;
  p->derive = true; /* output_fmt == transport_fmt: frame_ready -> DECODED */
  p->ext_frame = false;
  p->transport = (st22_rx_handle)(uintptr_t)0x1;
  p->block_get = false;

  return ctx;
}

void ut22p_ctx_destroy(ut22p_ctx* ctx) {
  if (!ctx) return;
  if (ctx->blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.block_wake_cond);
  }
  if (ctx->decode_blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.decode_block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.decode_block_wake_cond);
  }
  free(ctx->framebuffs);
  free(ctx);
}

void ut22p_ctx_enable_blocking(ut22p_ctx* ctx, uint64_t timeout_ns) {
  struct st22p_rx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->block_timeout_ns = timeout_ns;
  p->block_get = true;
  ctx->blocking = true;
}

void ut22p_wake_block(ut22p_ctx* ctx) {
  st22p_rx_wake_block(&ctx->pipeline);
}

void ut22p_lock_block_mutex(ut22p_ctx* ctx) {
  mt_pthread_mutex_lock(&ctx->pipeline.block_wake_mutex);
}

void ut22p_post_wake_locked(ut22p_ctx* ctx) {
  ctx->pipeline.block_wake_pending = true;
  mt_pthread_cond_broadcast(&ctx->pipeline.block_wake_cond);
}

void ut22p_unlock_block_mutex(ut22p_ctx* ctx) {
  mt_pthread_mutex_unlock(&ctx->pipeline.block_wake_mutex);
}

void ut22p_set_frame_decoded(ut22p_ctx* ctx, int idx) {
  atomic_store_explicit(&ctx->framebuffs[idx].stat, ST22P_RX_FRAME_DECODED,
                        memory_order_release);
}

void ut22p_ctx_enable_decode_blocking(ut22p_ctx* ctx, uint64_t timeout_ns) {
  struct st22p_rx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->decode_block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->decode_block_wake_cond);
  p->decode_block_timeout_ns = timeout_ns;
  p->decode_block_get = true;
  ctx->decode_blocking = true;
}

void ut22p_ctx_set_decoder(ut22p_ctx* ctx) {
  struct st22_decode_session_impl* session = &ctx->decode_dev.sessions[0];
  session->parent = &ctx->decode_dev;
  ctx->pipeline.decode_impl = session;
  ctx->pipeline.derive = false;
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    struct st22p_rx_frame* framebuff = &ctx->framebuffs[i];
    framebuff->decode_frame.src = &framebuff->src;
    framebuff->decode_frame.dst = &framebuff->dst;
    framebuff->decode_frame.priv = framebuff;
  }
}

void ut22p_set_ready(ut22p_ctx* ctx, bool ready) {
  if (ready)
    rx_st22p_set_ready(&ctx->pipeline);
  else
    ctx->pipeline.ready = false;
}

void ut22p_decode_wake_block(ut22p_ctx* ctx) {
  rx_st22p_decode_wake_block(&ctx->pipeline);
}

void ut22p_begin_destroy(ut22p_ctx* ctx) {
  struct st22p_rx_ctx* p = &ctx->pipeline;
  mt_handle_begin_destroy(&p->lc_destroying, &p->type, MT_ST22_HANDLE_PIPELINE_RX);
  rx_st22p_block_wake_all(p);
}

int ut22p_decode_get_frame(ut22p_ctx* ctx) {
  return rx_st22p_decode_get_frame(&ctx->pipeline) ? 0 : -EBUSY;
}

struct st22_decode_frame_meta* ut22p_decode_get_meta(ut22p_ctx* ctx) {
  return rx_st22p_decode_get_frame(&ctx->pipeline);
}

int ut22p_decode_put_meta(ut22p_ctx* ctx, struct st22_decode_frame_meta* frame) {
  return rx_st22p_decode_put_frame(&ctx->pipeline, frame, 0);
}

int ut22p_framebuff_cnt(const ut22p_ctx* ctx) {
  return ctx->framebuff_cnt;
}

int ut22p_inject_frame(ut22p_ctx* ctx, enum st_frame_status status, uint32_t timestamp) {
  struct st22_rx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  meta.timestamp = timestamp;
  meta.rtp_timestamp = timestamp;
  meta.frame_total_size = 1;
  meta.status = status;

  static uint8_t dummy_frame_storage;
  return rx_st22p_frame_ready(&ctx->pipeline, &dummy_frame_storage, &meta);
}

struct st_frame* ut22p_get_frame(ut22p_ctx* ctx) {
  return st22p_rx_get_frame(&ctx->pipeline);
}

int ut22p_put_frame(ut22p_ctx* ctx, struct st_frame* frame) {
  return st22p_rx_put_frame(&ctx->pipeline, frame);
}

int ut22p_frame_idx(const struct st_frame* frame) {
  const struct st22p_rx_frame* framebuff = frame->priv;
  return framebuff->idx;
}

int ut22p_frame_stat(const ut22p_ctx* ctx, int i) {
  return (int)ctx->framebuffs[i].stat;
}

st22p_rx_handle ut22p_handle(ut22p_ctx* ctx) {
  return &ctx->pipeline;
}

void ut22p_force_destroying(ut22p_ctx* ctx) {
  atomic_store_explicit(&ctx->pipeline.lc_destroying, 1, memory_order_release);
}

bool ut22p_destroying(const ut22p_ctx* ctx) {
  return atomic_load(&ctx->pipeline.lc_destroying);
}

void ut22p_park_frame(ut22p_ctx* ctx) {
  static uint8_t frame;
  rx_st22p_park_frame(&ctx->pipeline, &frame);
}

void ut22p_set_query_ext_frame(ut22p_ctx* ctx,
                               int (*query)(void* priv, struct st_ext_frame* ext_frame,
                                            struct st22_rx_frame_meta* meta)) {
  ctx->pipeline.ext_frame = query != NULL;
  ctx->pipeline.ops.query_ext_frame = query;
}

void ut22p_set_transport(ut22p_ctx* ctx, st22_rx_handle transport) {
  ctx->pipeline.transport = transport;
}

static struct mtl_main_impl ut22p_rx_create_impl;

st22p_rx_handle ut22p_rx_create(struct st22p_rx_ops* ops) {
  struct mtl_main_impl* impl = &ut22p_rx_create_impl;
  impl->type = MT_HANDLE_MAIN;
  impl->user_para.num_ports = 1;
  snprintf(impl->user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut22p_port");
  impl->inf[MTL_PORT_P].socket_id = rte_socket_id();
  snprintf(ops->port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut22p_port");
  return st22p_rx_create(impl, ops);
}

#include "experimental/media_status_harness.h"

UT_MEDIA_NUMBERS(ut22p_media_numbers, ut22p_ctx, st22p_rx_media_status,
                 struct st22_rx_video_session_handle_impl,
                 struct st_rx_video_session_impl, {
                   ut_numbers_rx(&s->port_user_stats.common);
                   ut_numbers_misfits(s->misfits);
                   s->port_user_stats.stat_slot_get_frame_fail = UT_NUM_NO_FRAME;
                   s->port_user_stats.stat_frames_incomplete = UT_NUM_INCOMPLETE;
                   s->has_pkt_lcore = special;
                 })

int ut22p_decode(ut22p_ctx* ctx, int result) {
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    ctx->framebuffs[i].decode_frame.src = &ctx->framebuffs[i].src;
    ctx->framebuffs[i].decode_frame.dst = &ctx->framebuffs[i].dst;
    ctx->framebuffs[i].decode_frame.priv = &ctx->framebuffs[i];
  }
  struct st22_decode_frame_meta* frame = rx_st22p_decode_get_frame(&ctx->pipeline);
  return frame ? rx_st22p_decode_put_frame(&ctx->pipeline, frame, result) : -EBUSY;
}

static struct ut_rx_free_hooks ut22p_free_hooks;

int ut22p_stub_rx_free(st22_rx_handle handle) {
  (void)handle;
  if (ut22p_free_hooks.transport_free)
    ut22p_free_hooks.transport_free(ut22p_free_hooks.arg);
  return 0;
}

static int ut22p_plugin_notify(st22_decode_priv priv) {
  (void)priv;
  ut22p_free_hooks.notify(ut22p_free_hooks.arg);
  return 0;
}

static int ut22p_plugin_free(void* priv, st22_decode_priv session) {
  (void)priv;
  (void)session;
  ut22p_free_hooks.plugin_free(ut22p_free_hooks.arg);
  return 0;
}

st22p_rx_handle ut22p_plugin_session(const struct ut_rx_free_hooks* hooks) {
  static struct mtl_main_impl impl;
  static struct st22_decode_dev_impl dev;
  static struct mtl_sch_impl sch;
  static struct st22_rx_video_session_handle_impl transport;
  const uint16_t cnt = 4;
  struct st22p_rx_ctx* p = mt_rte_zmalloc_socket(sizeof(*p), SOCKET_ID_ANY);
  struct st22p_rx_frame* frames =
      mt_rte_zmalloc_socket(sizeof(*frames) * cnt, SOCKET_ID_ANY);

  if (!p || !frames) {
    mt_rte_free(p);
    mt_rte_free(frames);
    return NULL;
  }
  ut22p_free_hooks = *hooks;
  impl.type = MT_HANDLE_MAIN;
  dev.dev.notify_frame_available = ut22p_plugin_notify;
  dev.dev.free_session = ut22p_plugin_free;
  dev.sessions[0].parent = &dev;
  for (uint16_t i = 0; i < cnt; i++) frames[i].idx = i;
  p->impl = &impl;
  p->type = MT_ST22_HANDLE_PIPELINE_RX;
  p->framebuffs = frames;
  p->framebuff_cnt = cnt;
  p->decode_impl = &dev.sessions[0];
  transport.sch = &sch;
  p->transport = &transport;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  mt_pthread_mutex_init(&p->decode_block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->decode_block_wake_cond);
  p->ready = true;
  return p;
}

int ut22p_session_frame_ready(st22p_rx_handle handle) {
  static uint8_t frame;
  struct st22_rx_frame_meta meta = {.status = ST_FRAME_STATUS_COMPLETE};

  return rx_st22p_frame_ready(handle, &frame, &meta);
}
