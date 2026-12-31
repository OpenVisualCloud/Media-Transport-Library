/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for ST20p (video) pipeline-layer unit tests.
 *
 * Drives rx_st20p_frame_ready() directly with a synthetic
 * st20_rx_frame_meta, or, after ut20p_ctx_enable_pkt_convert(), takes the
 * packets of a session harness through the ops it hands to st20_rx_create().
 *
 * By default the pipeline is configured with derive=true so that the
 * converter path is bypassed and frame_ready takes the simple branch:
 *   framebuff->dst = framebuff->src; stat = ST20P_RX_FRAME_CONVERTED;
 * After ut20p_ctx_set_internal_converter() it leaves frames READY instead.
 */

#include <stdlib.h>
#include <string.h>

/*
 * Include the production pipeline .c so static rx_st20p_frame_ready()
 * is reachable and the public st20p_rx_* entry points see our private
 * struct.  Disable USDT to avoid linker references to probe semaphores.
 *
 * The pipeline calls transport-layer st20_rx_* entry points that are
 * also defined for real by st_rx_video_api.c (pulled into this same
 * binary via session/st20_harness.c). Redirect them to distinctly named
 * local stubs at compile time so the two definitions can never collide
 * as global symbols — relying on the linker's multiple-definition
 * resolution order is fragile and previously picked the real,
 * HW-backed symbol here, which dereferenced our fake transport handle
 * and crashed.
 */
#define st20_rx_put_framebuff ut20p_stub_put_framebuff
#define rv_st20_free ut20p_stub_rx_free
#define st20_rx_get_session_stats ut20p_stub_get_session_stats
#define st20_rx_reset_session_stats ut20p_stub_reset_session_stats
#define st20_rx_create ut20p_stub_rx_create
#undef MTL_HAS_USDT
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "st2110/pipeline/st20_pipeline_rx.c"
#pragma GCC diagnostic pop
#undef st20_rx_put_framebuff
#undef rv_st20_free
#undef st20_rx_get_session_stats
#undef st20_rx_reset_session_stats
#undef st20_rx_create

#undef st20_rx_get_session_stats
#undef st20_rx_put_framebuff
#undef st20_rx_reset_session_stats

#include "common/ut_common.h"
/*
 * Stubs for libmtl symbols called by the pipeline that would otherwise
 * resolve to the real library (which requires HW/hugepages or a real
 * transport session). Named distinctly from the real st20_rx_* symbols
 * and wired in via the #define redirection above.
 */

static int (*ut20p_put_framebuff)(void* arg, void* frame);
static void* ut20p_put_framebuff_arg;

int ut20p_stub_put_framebuff(st20_rx_handle handle, void* frame) {
  (void)handle;
  /* a no-op unless a test routes the release to a transport session */
  if (ut20p_put_framebuff) return ut20p_put_framebuff(ut20p_put_framebuff_arg, frame);
  return 0;
}

static struct st20_rx_ops ut20p_created_rx_ops;

st20_rx_handle ut20p_stub_rx_create(mtl_handle mt, struct st20_rx_ops* ops) {
  (void)mt;
  static struct st_rx_video_session_handle_impl created;
  ut20p_created_rx_ops = *ops;
  return &created;
}

static int ut20p_stats_ret;
static struct st20_rx_user_stats ut20p_transport_stats;

int ut20p_stub_get_session_stats(st20_rx_handle handle,
                                 struct st20_rx_user_stats* stats) {
  (void)handle;
  /* The pipeline overlays its own frame-level counters on top of these, which is
   * exactly what we want to test. */
  if (stats) *stats = ut20p_transport_stats;
  return ut20p_stats_ret;
}

int ut20p_stub_reset_session_stats(st20_rx_handle handle) {
  (void)handle;
  return ut20p_stats_ret;
}

/* ── opaque context ───────────────────────────────────────────────────── */

struct ut20p_ctx {
  struct mtl_main_impl impl;
  struct st20p_rx_ctx pipeline;
  struct st20p_rx_frame* framebuffs;
  int framebuff_cnt;
  bool blocking;
  struct st_frame_converter converter;
  uint8_t* frames_mem;
  uint8_t* dst_storage;
};

#include "pipeline/st20p_harness.h"

/* ── init ─────────────────────────────────────────────────────────────── */

int ut20p_init(void) {
  return ut_eal_init();
}

/* ── context create / destroy ─────────────────────────────────────────── */

ut20p_ctx* ut20p_ctx_create(int framebuff_cnt) {
  ut20p_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->framebuff_cnt = framebuff_cnt;
  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.spr_tuning = true;

  ctx->framebuffs = calloc(framebuff_cnt, sizeof(struct st20p_rx_frame));
  if (!ctx->framebuffs) {
    free(ctx);
    return NULL;
  }
  for (int i = 0; i < framebuff_cnt; i++) {
    ctx->framebuffs[i].stat = ST20P_RX_FRAME_FREE;
    ctx->framebuffs[i].idx = i;
    /* mirrors production init: put_frame() reads frame->priv to recover
     * the owning st20p_rx_frame. */
    ctx->framebuffs[i].src.priv = &ctx->framebuffs[i];
    ctx->framebuffs[i].dst.priv = &ctx->framebuffs[i];
    /* convert_frame.priv lets ut20p_convert_frame_idx() recover the
     * owning slot index from a st20_convert_frame_meta pointer. */
    ctx->framebuffs[i].convert_frame.src = &ctx->framebuffs[i].src;
    ctx->framebuffs[i].convert_frame.dst = &ctx->framebuffs[i].dst;
    ctx->framebuffs[i].convert_frame.priv = &ctx->framebuffs[i];
  }

  struct st20p_rx_ctx* p = &ctx->pipeline;
  p->impl = &ctx->impl;
  p->idx = 0;
  p->socket_id = rte_socket_id();
  p->type = MT_ST20_HANDLE_PIPELINE_RX;
  p->framebuff_cnt = framebuff_cnt;
  p->framebuffs = ctx->framebuffs;
  p->parked_frames = calloc(framebuff_cnt, sizeof(*p->parked_frames));
  if (!p->parked_frames) {
    free(ctx->framebuffs);
    free(ctx);
    return NULL;
  }
  /* derive=true: skip converter; frame_ready stores src and marks
   * ST20P_RX_FRAME_CONVERTED, which get_frame() consumes directly. */
  p->derive = true;
  p->ready = true;
  /* transport handle: must be non-NULL for put_frame / overlay paths,
   * but our stubs ignore it. */
  p->transport = (st20_rx_handle)(uintptr_t)0x1;

  return ctx;
}

void ut20p_ctx_destroy(ut20p_ctx* ctx) {
  if (!ctx) return;
  if (ctx->blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.block_wake_cond);
  }
  st_frame_nt_scratch_uinit(&ctx->pipeline.nt_scratch);
  if (ctx->pipeline.pkt_stage) mt_rte_free(ctx->pipeline.pkt_stage);
  ut20p_set_put_framebuff(NULL, NULL);
  free(ctx->pipeline.parked_frames);
  free(ctx->frames_mem);
  free(ctx->dst_storage);
  free(ctx->framebuffs);
  free(ctx);
}

int ut20p_ctx_enable_pkt_convert(ut20p_ctx* ctx, enum st_frame_fmt output_fmt,
                                 uint32_t width, uint32_t height, enum st_fps fps,
                                 uint32_t flags, struct st20_rx_ops* ops_rx) {
  struct st20p_rx_ctx* p = &ctx->pipeline;
  struct st20p_rx_ops* ops = &p->ops;

  ops->flags = ST20P_RX_FLAG_PKT_CONVERT | flags;
  ops->transport_fmt = ST20_FMT_YUV_422_10BIT;
  ops->output_fmt = output_fmt;
  ops->width = width;
  ops->height = height;
  ops->fps = fps;
  ops->framebuff_cnt = ctx->framebuff_cnt;
  p->derive = false;

  int ret = rx_st20p_create_transport(&ctx->impl, p, ops);
  if (ret < 0) return ret;
  *ops_rx = ut20p_created_rx_ops;

  size_t dst_size = st_frame_size(output_fmt, width, height, false);
  free(ctx->dst_storage);
  ctx->dst_storage = calloc(ctx->framebuff_cnt, dst_size);
  if (!ctx->dst_storage) return -ENOMEM;
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    struct st_frame* dst = &ctx->framebuffs[i].dst;
    dst->fmt = output_fmt;
    dst->width = width;
    dst->height = height;
    dst->buffer_size = dst->data_size = dst_size;
    st_frame_init_plane_single_src(dst, ctx->dst_storage + dst_size * i, 0);
  }
  return 0;
}

int ut20p_pkt_convert(ut20p_ctx* ctx, void* payload, uint16_t row, uint16_t offset,
                      uint16_t pg_cnt, uint32_t timestamp) {
  struct st20_rx_uframe_pg_meta meta = {0};

  meta.payload = payload;
  meta.row_number = row;
  meta.row_offset = offset;
  meta.row_length = pg_cnt * sizeof(struct st20_rfc4175_422_10_pg2_be);
  meta.pg_cnt = pg_cnt;
  meta.timestamp = timestamp;
  return rx_st20p_packet_convert(&ctx->pipeline, NULL, &meta);
}

struct st_frame* ut20p_pkt_convert_dst(ut20p_ctx* ctx, uint32_t timestamp) {
  struct st20p_rx_frame* f = rx_st20p_converting_framebuff(&ctx->pipeline, timestamp);
  return f ? &f->dst : NULL;
}

void* ut20p_pkt_stage(ut20p_ctx* ctx) {
  return ctx->pipeline.pkt_stage;
}

bool ut20p_pkt_stage_built(void) {
#ifdef ST20P_RX_PKT_NT_STORE
  return true;
#else
  return false;
#endif
}

void ut20p_set_put_framebuff(int (*put)(void* arg, void* frame), void* arg) {
  ut20p_put_framebuff_arg = arg;
  ut20p_put_framebuff = put;
}

void ut20p_set_ready(ut20p_ctx* ctx, bool ready) {
  if (ready)
    rx_st20p_set_ready(&ctx->pipeline);
  else
    ctx->pipeline.ready = false;
}

void ut20p_set_ready_past_flush(ut20p_ctx* ctx) {
  atomic_store_explicit(&ctx->pipeline.ready, true, memory_order_release);
}

void ut20p_ctx_enable_blocking(ut20p_ctx* ctx, uint64_t timeout_ns) {
  struct st20p_rx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->block_timeout_ns = timeout_ns;
  p->block_get = true;
  ctx->blocking = true;
}

void ut20p_wake_block(ut20p_ctx* ctx) {
  st20p_rx_wake_block(&ctx->pipeline);
}

void ut20p_notify_frame_available(ut20p_ctx* ctx) {
  rx_st20p_notify_frame_available(&ctx->pipeline);
}

void ut20p_begin_destroy(ut20p_ctx* ctx) {
  struct st20p_rx_ctx* p = &ctx->pipeline;
  mt_handle_begin_destroy(&p->lc_destroying, &p->type, MT_ST20_HANDLE_PIPELINE_RX);
  rx_st20p_block_wake(p);
}

static void (*ut20p_convert_hook)(void* arg);
static void* ut20p_convert_hook_arg;

void ut20p_set_convert_hook(void (*hook)(void* arg), void* arg) {
  ut20p_convert_hook_arg = arg;
  ut20p_convert_hook = hook;
}

void ut20p_lock_block_mutex(ut20p_ctx* ctx) {
  mt_pthread_mutex_lock(&ctx->pipeline.block_wake_mutex);
}

void ut20p_unlock_block_mutex(ut20p_ctx* ctx) {
  mt_pthread_mutex_unlock(&ctx->pipeline.block_wake_mutex);
}

void ut20p_post_wake_locked(ut20p_ctx* ctx) {
  ctx->pipeline.block_wake_pending = true;
  mt_pthread_cond_broadcast(&ctx->pipeline.block_wake_cond);
}

static int ut20p_stub_convert(struct st_frame* src, struct st_frame* dst) {
  MTL_MAY_UNUSED(src);
  MTL_MAY_UNUSED(dst);
  if (ut20p_convert_hook) ut20p_convert_hook(ut20p_convert_hook_arg);
  return 0;
}

static struct st_frame_converter ut20p_stub_converter = {
    .convert_func = ut20p_stub_convert,
};

void ut20p_ctx_set_internal_converter(ut20p_ctx* ctx) {
  ctx->pipeline.derive = false;
  ctx->pipeline.internal_converter = &ut20p_stub_converter;
}

void ut20p_ctx_set_plugin_converter(ut20p_ctx* ctx) {
  ctx->pipeline.derive = false;
}

int ut20p_ctx_set_converting_frames(ut20p_ctx* ctx, enum st_frame_fmt output_fmt,
                                    uint32_t width, uint32_t height, uint32_t flags) {
  struct st20p_rx_ctx* p = &ctx->pipeline;
  const enum st_frame_fmt t_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  size_t src_size = RTE_ALIGN_CEIL(st_frame_size(t_fmt, width, height, false), 64);
  size_t dst_size = RTE_ALIGN_CEIL(st_frame_size(output_fmt, width, height, false), 64);
  int ret;

  p->ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
  p->ops.output_fmt = output_fmt;
  p->ops.width = width;
  p->ops.height = height;
  p->ops.flags = flags;
  p->derive = false;
  ret = st_frame_get_converter(t_fmt, output_fmt, &ctx->converter);
  if (ret < 0) return ret;
  p->internal_converter = &ctx->converter;

  ctx->frames_mem = aligned_alloc(64, (src_size + dst_size) * ctx->framebuff_cnt);
  if (!ctx->frames_mem) return -ENOMEM;
  memset(ctx->frames_mem, 0, (src_size + dst_size) * ctx->framebuff_cnt);
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    struct st20p_rx_frame* fb = &ctx->framebuffs[i];
    uint8_t* mem = ctx->frames_mem + (src_size + dst_size) * i;
    fb->src.fmt = t_fmt;
    fb->dst.fmt = output_fmt;
    fb->src.width = fb->dst.width = width;
    fb->src.height = fb->dst.height = height;
    st_frame_init_plane_single_src(&fb->src, mem, 0);
    st_frame_init_plane_single_src(&fb->dst, mem + src_size, 0);
  }
  return rx_st20p_init_nt_scratch(p, &p->ops);
}

void ut20p_ctx_set_spr_tuning(ut20p_ctx* ctx, bool spr_tuning) {
  ctx->impl.spr_tuning = spr_tuning;
}

size_t ut20p_nt_scratch_size(const ut20p_ctx* ctx) {
  return ctx->pipeline.nt_scratch.size;
}

void* ut20p_nt_scratch(ut20p_ctx* ctx) {
  return ctx->pipeline.nt_scratch.buf;
}

struct st_frame* ut20p_wire_frame(ut20p_ctx* ctx, int idx) {
  return &ctx->framebuffs[idx].src;
}

/* ── inject one frame via rx_st20p_frame_ready ────────────────────────── */

int ut20p_inject_frame(ut20p_ctx* ctx, enum st_frame_status status, uint32_t timestamp) {
  /* Stack-allocated synthetic meta — frame_ready copies what it needs
   * into the framebuf.  The frame addr only needs to be a stable
   * non-NULL pointer; with derive=true it is never dereferenced by the
   * pipeline before delivery, and our st20_rx_put_framebuff stub
   * ignores it on release. */
  struct st20_rx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  meta.status = status;
  meta.timestamp = timestamp;
  meta.rtp_timestamp = timestamp;
  meta.frame_total_size = 1;
  meta.frame_recv_size = 1;
  meta.pkts_total = 1;

  static uint8_t dummy_frame_storage; /* address-stable sentinel */
  return rx_st20p_frame_ready(&ctx->pipeline, &dummy_frame_storage, &meta);
}

/* ── frame get/put ────────────────────────────────────────────────────── */

struct st_frame* ut20p_get_frame(ut20p_ctx* ctx) {
  return st20p_rx_get_frame(&ctx->pipeline);
}

int ut20p_put_frame(ut20p_ctx* ctx, struct st_frame* frame) {
  return st20p_rx_put_frame(&ctx->pipeline, frame);
}
void ut20p_set_frame_ready(ut20p_ctx* ctx, int idx) {
  atomic_store_explicit(&ctx->framebuffs[idx].stat, ST20P_RX_FRAME_READY,
                        memory_order_release);
}

void ut20p_set_frame_converted(ut20p_ctx* ctx, int idx) {
  atomic_store_explicit(&ctx->framebuffs[idx].stat, ST20P_RX_FRAME_CONVERTED,
                        memory_order_release);
}

struct st20_convert_frame_meta* ut20p_convert_get_frame(ut20p_ctx* ctx) {
  return rx_st20p_convert_get_frame(&ctx->pipeline);
}

int ut20p_convert_put_frame(ut20p_ctx* ctx, struct st20_convert_frame_meta* frame,
                            int result) {
  return rx_st20p_convert_put_frame(&ctx->pipeline, frame, result);
}

int ut20p_convert_frame_idx(const struct st20_convert_frame_meta* meta) {
  const struct st20p_rx_frame* framebuff = meta->priv;
  return framebuff->idx;
}
/* ── concurrency-test helpers ─────────────────────────────────────────── */

int ut20p_frame_idx(const struct st_frame* frame) {
  const struct st20p_rx_frame* framebuff = frame->priv;
  return framebuff->idx;
}

int ut20p_framebuff_cnt(const ut20p_ctx* ctx) {
  return ctx->framebuff_cnt;
}

int ut20p_frame_stat(const ut20p_ctx* ctx, int i) {
  return (int)ctx->framebuffs[i].stat;
}

/* ── stat accessors ───────────────────────────────────────────────────── */

uint64_t ut20p_stat_frames_received(const ut20p_ctx* ctx) {
  return ctx->pipeline.stat_frames_received;
}

uint64_t ut20p_stat_frames_dropped(const ut20p_ctx* ctx) {
  return ctx->pipeline.stat_frames_dropped;
}

uint64_t ut20p_stat_frames_corrupted(const ut20p_ctx* ctx) {
  return ctx->pipeline.stat_frames_corrupted;
}

uint32_t ut20p_stat_busy(const ut20p_ctx* ctx) {
  return rte_atomic32_read(&ctx->pipeline.stat_busy);
}

/* ── public-API wrappers ─────────────────────────────────────────────── */

int ut20p_get_session_stats(ut20p_ctx* ctx, struct st20_rx_user_stats* stats) {
  return st20p_rx_get_session_stats(&ctx->pipeline, stats);
}

int ut20p_reset_session_stats(ut20p_ctx* ctx) {
  return st20p_rx_reset_session_stats(&ctx->pipeline);
}

st20p_rx_handle ut20p_handle(ut20p_ctx* ctx) {
  return &ctx->pipeline;
}

void ut20p_force_destroying(ut20p_ctx* ctx) {
  atomic_store_explicit(&ctx->pipeline.lc_destroying, 1, memory_order_release);
}

bool ut20p_destroying(const ut20p_ctx* ctx) {
  return atomic_load(&ctx->pipeline.lc_destroying);
}

void ut20p_set_transport(ut20p_ctx* ctx, st20_rx_handle transport) {
  ctx->pipeline.transport = transport;
}

void ut20p_set_transport_stats(const struct st20_rx_user_stats* stats) {
  ut20p_transport_stats = stats ? *stats : (struct st20_rx_user_stats){0};
}

void ut20p_set_transport_stats_ret(int ret) {
  ut20p_stats_ret = ret;
}

#include "experimental/media_status_harness.h"

UT_MEDIA_NUMBERS(ut20p_media_numbers, ut20p_ctx, st20p_rx_media_status,
                 struct st_rx_video_session_handle_impl, struct st_rx_video_session_impl,
                 {
                   ut_numbers_rx(&s->port_user_stats.common);
                   ut_numbers_misfits(s->misfits);
                   s->port_user_stats.stat_slot_get_frame_fail = UT_NUM_NO_FRAME;
                   s->port_user_stats.stat_frames_incomplete = UT_NUM_INCOMPLETE;
                   s->has_pkt_lcore = special;
                 })

static struct ut_rx_free_hooks ut20p_free_hooks;

int ut20p_stub_rx_free(st20_rx_handle handle) {
  (void)handle;
  if (ut20p_free_hooks.transport_free)
    ut20p_free_hooks.transport_free(ut20p_free_hooks.arg);
  return 0;
}

static int ut20p_plugin_notify(st20_convert_priv priv) {
  (void)priv;
  ut20p_free_hooks.notify(ut20p_free_hooks.arg);
  return 0;
}

static int ut20p_plugin_free(void* priv, st20_convert_priv session) {
  (void)priv;
  (void)session;
  ut20p_free_hooks.plugin_free(ut20p_free_hooks.arg);
  return 0;
}

st20p_rx_handle ut20p_plugin_session(const struct ut_rx_free_hooks* hooks) {
  static struct mtl_main_impl impl;
  static struct st20_convert_dev_impl dev;
  static struct mtl_sch_impl sch;
  static struct st_rx_video_session_handle_impl transport;
  const uint16_t cnt = 4;
  struct st20p_rx_ctx* p = mt_rte_zmalloc_socket(sizeof(*p), SOCKET_ID_ANY);
  struct st20p_rx_frame* frames =
      mt_rte_zmalloc_socket(sizeof(*frames) * cnt, SOCKET_ID_ANY);

  if (p)
    p->parked_frames =
        mt_rte_zmalloc_socket(sizeof(*p->parked_frames) * cnt, SOCKET_ID_ANY);
  if (!p || !p->parked_frames || !frames) {
    if (p) mt_rte_free(p->parked_frames);
    mt_rte_free(p);
    mt_rte_free(frames);
    return NULL;
  }
  ut20p_free_hooks = *hooks;
  impl.type = MT_HANDLE_MAIN;
  dev.dev.notify_frame_available = ut20p_plugin_notify;
  dev.dev.free_session = ut20p_plugin_free;
  dev.sessions[0].parent = &dev;
  for (uint16_t i = 0; i < cnt; i++) frames[i].idx = i;
  p->impl = &impl;
  p->type = MT_ST20_HANDLE_PIPELINE_RX;
  p->framebuffs = frames;
  p->framebuff_cnt = cnt;
  p->convert_impl = &dev.sessions[0];
  transport.sch = &sch;
  p->transport = &transport;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->ready = true;
  return p;
}

int ut20p_session_frame_ready(st20p_rx_handle handle) {
  static uint8_t frame;
  struct st20_rx_frame_meta meta = {.status = ST_FRAME_STATUS_COMPLETE};

  return rx_st20p_frame_ready(handle, &frame, &meta);
}
