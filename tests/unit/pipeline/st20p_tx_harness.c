/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for ST20p (video) TX pipeline-layer concurrency unit tests.
 * Includes the production translation unit so the file-local transport
 * callbacks (tx_st20p_next_frame / tx_st20p_frame_done) are reachable, and
 * hand-initialises the ctx in the derive path so create_transport is bypassed.
 */

#include <stdlib.h>
#include <string.h>

#define st20_tx_create ut20p_tx_capture_create
#define st20_tx_free ut20p_tx_stub_free
#define st_frame_nt_scratch_init ut20p_tx_nt_scratch_init
#undef MTL_HAS_USDT
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "st2110/pipeline/st20_pipeline_tx.c"
#pragma GCC diagnostic pop
#undef st20_tx_create
#undef st20_tx_free
#undef st_frame_nt_scratch_init

#include "common/ut_common.h"

struct ut20p_tx_ctx {
  struct mtl_main_impl impl;
  struct st20p_tx_ctx pipeline;
  struct st20p_tx_frame* framebuffs;
  int framebuff_cnt;
  bool blocking;
  uint8_t* frames_mem;
  struct st_frame_converter converter;
  struct st_tx_video_session_handle_impl transport;
  struct st_tx_video_session_impl* transport_session;
  struct st_frame_trans* transport_frames;
  uint64_t ptp_ns;
};

#include "pipeline/st20p_tx_harness.h"

/* the real one: st_convert.h declared it under the redirected name */
int st_frame_nt_scratch_init(struct st_frame_nt_scratch* s,
                             const struct st_frame_converter* converter,
                             enum st_frame_fmt dst_fmt, uint32_t width, int socket_id);

static bool ut20p_tx_nt_scratch_fail;

int ut20p_tx_nt_scratch_init(struct st_frame_nt_scratch* s,
                             const struct st_frame_converter* converter,
                             enum st_frame_fmt dst_fmt, uint32_t width, int socket_id) {
  if (!ut20p_tx_nt_scratch_fail)
    return st_frame_nt_scratch_init(s, converter, dst_fmt, width, socket_id);
  ut20p_tx_nt_scratch_fail = false;
  memset(s, 0, sizeof(*s));
  return -ENOMEM;
}

static uint64_t ut20p_tx_ptp_time(struct mtl_main_impl* impl, enum mtl_port port) {
  MTL_MAY_UNUSED(port);
  return ((struct ut20p_tx_ctx*)impl)->ptp_ns; /* impl is the first member */
}

void ut20p_tx_fail_next_nt_scratch(void) {
  ut20p_tx_nt_scratch_fail = true;
}

int ut20p_tx_init(void) {
  return ut_eal_init();
}

ut20p_tx_ctx* ut20p_tx_ctx_create(int framebuff_cnt) {
  ut20p_tx_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->framebuff_cnt = framebuff_cnt;
  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.spr_tuning = true;

  ctx->framebuffs = calloc(framebuff_cnt, sizeof(struct st20p_tx_frame));
  if (!ctx->framebuffs) {
    free(ctx);
    return NULL;
  }
  for (int i = 0; i < framebuff_cnt; i++) {
    ctx->framebuffs[i].stat = ST20P_TX_FRAME_FREE;
    ctx->framebuffs[i].idx = i;
    /* derive path: tx_st20p_user_frame() returns &dst, so put_frame() recovers
     * the framebuf via dst.priv. */
    ctx->framebuffs[i].dst.priv = &ctx->framebuffs[i];
    /* convert_frame.priv lets ut20p_tx_convert_frame_idx() recover the slot
     * index from a st20_convert_frame_meta pointer. */
    ctx->framebuffs[i].convert_frame.src = &ctx->framebuffs[i].src;
    ctx->framebuffs[i].convert_frame.dst = &ctx->framebuffs[i].dst;
    ctx->framebuffs[i].convert_frame.priv = &ctx->framebuffs[i];
  }

  struct st20p_tx_ctx* p = &ctx->pipeline;
  p->impl = &ctx->impl;
  p->idx = 0;
  p->socket_id = rte_socket_id();
  p->type = MT_ST20_HANDLE_PIPELINE_TX;
  p->framebuff_cnt = framebuff_cnt;
  p->framebuffs = ctx->framebuffs;
  p->ready = true;
  p->derive = true; /* input_fmt == transport_fmt: put_frame -> CONVERTED directly */
  p->internal_converter = NULL;
  p->convert_impl = NULL;
  p->transport = (st20_tx_handle)(uintptr_t)0x1;
  p->block_get = false;
  /* ops.flags left 0: no DROP_WHEN_LATE / USER_PACING, so tx_st20p_if_frame_late
   * returns immediately and next_frame never touches the (absent) transport. */

  return ctx;
}

void ut20p_tx_ctx_destroy(ut20p_tx_ctx* ctx) {
  if (!ctx) return;
  ut20p_tx_nt_scratch_fail = false;
  if (ctx->blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.block_wake_cond);
  }
  st_frame_nt_scratch_uinit(&ctx->pipeline.nt_scratch);
  free(ctx->transport_frames);
  free(ctx->transport_session);
  free(ctx->frames_mem);
  free(ctx->framebuffs);
  free(ctx);
}

void ut20p_tx_ctx_enable_blocking(ut20p_tx_ctx* ctx, uint64_t timeout_ns) {
  struct st20p_tx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->block_timeout_ns = timeout_ns;
  p->wake_on_destroy = (void (*)(void*))tx_st20p_block_wake;
  p->block_get = true;
  ctx->blocking = true;
}

bool ut20p_tx_wait_blocked(ut20p_tx_ctx* ctx, unsigned int n) {
  return ut_cond_wait_blocked(&ctx->pipeline.block_wake_cond, n);
}

void ut20p_tx_set_notify_frame_available(ut20p_tx_ctx* ctx, int (*notify)(void* priv),
                                         void* priv) {
  ctx->pipeline.ops.notify_frame_available = notify;
  ctx->pipeline.ops.priv = priv;
}

void ut20p_tx_wake_block(ut20p_tx_ctx* ctx) {
  st20p_tx_wake_block(&ctx->pipeline);
}

void ut20p_tx_frame_free_wake(ut20p_tx_ctx* ctx) {
  tx_st20p_notify_frame_available(&ctx->pipeline);
}

void ut20p_tx_force_destroying(ut20p_tx_ctx* ctx) {
  atomic_store_explicit(&ctx->pipeline.lc_destroying, 1, memory_order_release);
}

void ut20p_tx_begin_destroy(ut20p_tx_ctx* ctx) {
  struct st20p_tx_ctx* p = &ctx->pipeline;
  mt_handle_begin_destroy(&p->lc_destroying, &p->type, MT_ST20_HANDLE_PIPELINE_TX);
  tx_st20p_block_wake(p);
}

int ut20p_tx_framebuff_cnt(const ut20p_tx_ctx* ctx) {
  return ctx->framebuff_cnt;
}

struct st_frame* ut20p_tx_get_frame(ut20p_tx_ctx* ctx) {
  return st20p_tx_get_frame(&ctx->pipeline);
}

int ut20p_tx_put_frame(ut20p_tx_ctx* ctx, struct st_frame* frame) {
  return st20p_tx_put_frame(&ctx->pipeline, frame);
}

int ut20p_tx_put_frame_abort(ut20p_tx_ctx* ctx, struct st_frame* frame) {
  return st20p_tx_put_frame_abort(&ctx->pipeline, frame);
}

int ut20p_tx_next_frame(ut20p_tx_ctx* ctx, uint16_t* idx) {
  struct st20_tx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  return tx_st20p_next_frame(&ctx->pipeline, idx, &meta);
}

int ut20p_tx_frame_done(ut20p_tx_ctx* ctx, uint16_t idx) {
  return ut20p_tx_frame_done_status(ctx, idx, ST_FRAME_STATUS_COMPLETE);
}

int ut20p_tx_frame_done_status(ut20p_tx_ctx* ctx, uint16_t idx,
                               enum st_frame_status status) {
  struct st20_tx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  meta.status = status;
  return tx_st20p_frame_done(&ctx->pipeline, idx, &meta);
}

void ut20p_tx_frames_counted(ut20p_tx_ctx* ctx, uint64_t* sent, uint64_t* dropped) {
  *sent = atomic_load(&ctx->pipeline.stat_frames_sent);
  *dropped = atomic_load(&ctx->pipeline.stat_frames_dropped);
}

void ut20p_tx_ctx_set_manual_release(ut20p_tx_ctx* ctx) {
  ctx->pipeline.ops.flags |= ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE;
}

void ut20p_tx_ctx_set_drop_when_late(ut20p_tx_ctx* ctx, uint64_t frame_period_ns,
                                     uint64_t ptp_ns) {
  ctx->pipeline.ops.flags |= ST20P_TX_FLAG_DROP_WHEN_LATE | ST20P_TX_FLAG_USER_PACING;
  ctx->pipeline.frame_period_ns = frame_period_ns;
  ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn = ut20p_tx_ptp_time;
  ctx->ptp_ns = ptp_ns;
}

static int ut20p_tx_stub_convert(struct st_frame* src, struct st_frame* dst) {
  MTL_MAY_UNUSED(src);
  MTL_MAY_UNUSED(dst);
  return 0;
}

static struct st_frame_converter ut20p_tx_stub_converter = {
    .convert_func = ut20p_tx_stub_convert,
};

void ut20p_tx_ctx_set_internal_converter(ut20p_tx_ctx* ctx) {
  struct st20p_tx_ctx* p = &ctx->pipeline;
  const enum st_frame_fmt fmt = ST_FRAME_FMT_UYVY;
  const uint32_t width = 64, height = 2;

  p->derive = false;
  p->internal_converter = &ut20p_tx_stub_converter;
  p->ops.flags |= ST20P_TX_FLAG_EXT_FRAME;

  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    struct st20p_tx_frame* fb = &ctx->framebuffs[i];
    fb->src.priv = fb;
    fb->src.fmt = fmt;
    fb->src.width = width;
    fb->src.height = height;
    fb->src.interlaced = false;
  }
}

void ut20p_tx_ctx_set_plugin_converter(ut20p_tx_ctx* ctx) {
  ut20p_tx_ctx_set_internal_converter(ctx);
  ctx->pipeline.internal_converter = NULL;
}

int ut20p_tx_put_ext_frame(ut20p_tx_ctx* ctx, struct st_frame* frame,
                           struct st_ext_frame* ext_frame) {
  return st20p_tx_put_ext_frame(&ctx->pipeline, frame, ext_frame);
}

int ut20p_tx_notify_ext_frame_free(ut20p_tx_ctx* ctx, uint16_t idx) {
  struct st_frame* frame = tx_st20p_user_frame(&ctx->pipeline, &ctx->framebuffs[idx]);
  return st20p_tx_notify_ext_frame_free(&ctx->pipeline, frame);
}

void ut20p_tx_set_notify_frame_done(ut20p_tx_ctx* ctx,
                                    int (*cb)(void* priv, struct st_frame* frame),
                                    void* priv) {
  ctx->pipeline.ops.notify_frame_done = cb;
  ctx->pipeline.ops.priv = priv;
}

void ut20p_tx_set_frame_ready(ut20p_tx_ctx* ctx, int idx) {
  atomic_store_explicit(&ctx->framebuffs[idx].stat, ST20P_TX_FRAME_READY,
                        memory_order_release);
}

struct st20_convert_frame_meta* ut20p_tx_convert_get_frame(ut20p_tx_ctx* ctx) {
  return tx_st20p_convert_get_frame(&ctx->pipeline);
}

int ut20p_tx_convert_put_frame(ut20p_tx_ctx* ctx, struct st20_convert_frame_meta* frame,
                               int result) {
  return tx_st20p_convert_put_frame(&ctx->pipeline, frame, result);
}

int ut20p_tx_convert_frame_idx(const struct st20_convert_frame_meta* meta) {
  const struct st20p_tx_frame* framebuff = meta->priv;
  return framebuff->idx;
}

int ut20p_tx_frame_idx(const struct st_frame* frame) {
  const struct st20p_tx_frame* framebuff = frame->priv;
  return framebuff->idx;
}

int ut20p_tx_all_free(const ut20p_tx_ctx* ctx) {
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    if (ctx->framebuffs[i].stat != ST20P_TX_FRAME_FREE) return 0;
  }
  return 1;
}

int ut20p_tx_frame_stat(const ut20p_tx_ctx* ctx, int i) {
  return (int)ctx->framebuffs[i].stat;
}

uint64_t ut20p_tx_stat_frames_sent(const ut20p_tx_ctx* ctx) {
  return ctx->pipeline.stat_frames_sent;
}

static struct st20_tx_ops ut20p_tx_transport_ops;

/* experimental/media_time_harness.h: makes the session of the ut_tx*_ctx that mt is */
static st20_tx_handle (*ut20p_app_create)(void* session, struct st20_tx_ops* ops,
                                          int pkts);
static int ut20p_app_pkts;

st20_tx_handle ut20p_tx_capture_create(mtl_handle mt, struct st20_tx_ops* ops) {
  (void)mt;
  if (ut20p_app_create) return ut20p_app_create(mt, ops, ut20p_app_pkts);
  ut20p_tx_transport_ops = *ops;
  return NULL;
}

void ut20p_tx_set_notify_frame_late(ut20p_tx_ctx* ctx,
                                    int (*cb)(void* priv, uint64_t epoch_skipped),
                                    void* priv) {
  ctx->pipeline.ops.notify_frame_late = cb;
  ctx->pipeline.ops.priv = priv;
}

int ut20p_tx_transport_report_late(ut20p_tx_ctx* ctx, uint64_t epoch_skipped) {
  memset(&ut20p_tx_transport_ops, 0, sizeof(ut20p_tx_transport_ops));
  tx_st20p_create_transport(&ctx->impl, &ctx->pipeline, &ctx->pipeline.ops);
  if (!ut20p_tx_transport_ops.notify_frame_late) return -ENOENT;
  return ut20p_tx_transport_ops.notify_frame_late(ut20p_tx_transport_ops.priv,
                                                  epoch_skipped);
}

int ut20p_tx_ctx_set_wire_frames(ut20p_tx_ctx* ctx, const struct st20p_tx_ops* ops) {
  struct st20p_tx_ctx* p = &ctx->pipeline;
  const enum st_frame_fmt fmt = st_frame_fmt_from_transport(ops->transport_fmt);
  const size_t linesize = RTE_MAX((size_t)ops->transport_linesize,
                                  st_frame_least_linesize(fmt, ops->width, 0));
  const uint32_t lines = ops->interlaced ? ops->height / 2 : ops->height;
  size_t size =
      RTE_ALIGN_CEIL(RTE_MAX(st_frame_size(fmt, ops->width, ops->height, ops->interlaced),
                             linesize * lines),
                     64);
  size_t src_size = 0;

  free(ctx->transport_frames);
  free(ctx->transport_session);
  free(ctx->frames_mem);
  ctx->transport_frames = NULL;
  ctx->transport_session = NULL;
  ctx->frames_mem = NULL;

  p->ops.input_fmt = ops->input_fmt;
  p->ops.transport_fmt = ops->transport_fmt;
  p->ops.width = ops->width;
  p->ops.height = ops->height;
  p->ops.interlaced = ops->interlaced;
  p->ops.transport_linesize = ops->transport_linesize;
  p->ops.flags = ops->flags;
  p->derive = st_frame_fmt_equal_transport(ops->input_fmt, ops->transport_fmt);
  if (!p->derive && !st_frame_get_converter(ops->input_fmt, fmt, &ctx->converter)) {
    p->internal_converter = &ctx->converter;
    src_size = RTE_ALIGN_CEIL(
        st_frame_size(ops->input_fmt, ops->width, ops->height, ops->interlaced), 64);
  }

  ctx->frames_mem = aligned_alloc(64, (size + src_size) * ctx->framebuff_cnt);
  if (!ctx->frames_mem) return -ENOMEM;
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    struct st20p_tx_frame* fb = &ctx->framebuffs[i];
    struct st_frame* dst = &fb->dst;
    uint8_t* mem = ctx->frames_mem + (size + src_size) * i;
    dst->fmt = fmt;
    dst->width = ops->width;
    dst->height = ops->height;
    dst->interlaced = ops->interlaced;
    dst->addr[0] = mem;
    dst->linesize[0] = linesize;
    dst->buffer_size = dst->data_size =
        st_frame_size(fmt, ops->width, ops->height, ops->interlaced);
    if (!src_size) continue;
    fb->src.priv = fb;
    fb->src.fmt = ops->input_fmt;
    fb->src.width = ops->width;
    fb->src.height = ops->height;
    fb->src.interlaced = ops->interlaced;
    st_frame_init_plane_single_src(&fb->src, mem + size, 0);
  }
  /* what st20_tx_get_framebuffer() reads: the transport owns the wire frames */
  ctx->transport_session = calloc(1, sizeof(*ctx->transport_session));
  ctx->transport_frames = calloc(ctx->framebuff_cnt, sizeof(*ctx->transport_frames));
  if (!ctx->transport_session || !ctx->transport_frames) return -ENOMEM;
  for (int i = 0; i < ctx->framebuff_cnt; i++)
    ctx->transport_frames[i].addr = ctx->framebuffs[i].dst.addr[0];
  ctx->transport_session->st20_frames = ctx->transport_frames;
  ctx->transport_session->st20_frames_cnt = ctx->framebuff_cnt;
  ctx->transport.type = MT_HANDLE_TX_VIDEO;
  ctx->transport.impl = ctx->transport_session;
  p->transport = &ctx->transport;
  return tx_st20p_init_nt_scratch(p, &p->ops);
}

void ut20p_tx_ctx_set_spr_tuning(ut20p_tx_ctx* ctx, bool spr_tuning) {
  ctx->impl.spr_tuning = spr_tuning;
}

size_t ut20p_tx_nt_scratch_size(const ut20p_tx_ctx* ctx) {
  return ctx->pipeline.nt_scratch.size;
}

void* ut20p_tx_nt_scratch(ut20p_tx_ctx* ctx) {
  return ctx->pipeline.nt_scratch.buf;
}

void ut20p_tx_hold_nt_scratch(ut20p_tx_ctx* ctx, bool hold) {
  atomic_store_explicit(&ctx->pipeline.nt_scratch.busy, hold ? 1 : 0,
                        memory_order_relaxed);
}

bool ut20p_tx_nt_scratch_held(const ut20p_tx_ctx* ctx) {
  return atomic_load_explicit(&ctx->pipeline.nt_scratch.busy, memory_order_relaxed);
}

struct st_frame* ut20p_tx_wire_frame(ut20p_tx_ctx* ctx, int idx) {
  return &ctx->framebuffs[idx].dst;
}

st20p_tx_handle ut20p_tx_handle(ut20p_tx_ctx* ctx) {
  return &ctx->pipeline;
}

int ut20p_tx_free_in_callback(ut20p_tx_ctx* ctx, bool* destroying) {
  struct st20p_tx_ctx* p = &ctx->pipeline;
  struct st_tx_video_session_handle_impl transport = {
      .type = MT_HANDLE_TX_VIDEO,
      .sch = mt_sch_instance(&ctx->impl, 0),
  };
  st20_tx_handle stub = p->transport;

  transport.sch->t_pid = rte_gettid(); /* the caller plays the transport's scheduler */
  p->transport = &transport;
  int ret = st20p_tx_free(p);
  *destroying = atomic_load(&p->lc_destroying);
  p->transport = stub;
  transport.sch->t_pid = 0;
  return ret;
}

#include "experimental/media_time_harness.h"

static void* ut20p_app_session;
static uint64_t ut20p_app_until;

int ut20p_tx_app_open(ut20p_tx_ctx* ctx, void* session, bool media, uint64_t delay_ns,
                      enum st_fps fps, bool interlaced, int pkts) {
  static _Atomic uint64_t ended[MTL_CAUSE_SLOTS];
  struct st20p_tx_ctx* p = &ctx->pipeline;
  p->impl = session;
  ut20p_app_session = session;
  p->ops.flags = media ? ST20P_TX_FLAG_USER_PACING | ST20P_TX_FLAG_USER_TIMESTAMP
                       : ST20P_TX_FLAG_RTP_TIMESTAMP_EPOCH;
  p->ops.framebuff_cnt = ctx->framebuff_cnt;
  p->ops.fps = fps;
  p->ops.interlaced = interlaced;
  st_frame_period_ns(fps, &p->frame_period_ns);
  if (media) {
    struct st_fps_timing tm;
    st_get_fps_timing(fps, &tm);
    st_tx_media_init(&p->media, tm.mul, tm.den, interlaced, delay_ns);
    static _Atomic uint64_t taken;
    p->media.ended = ended;
    p->media.taken = &taken;
  }
  ut20p_app_create = ut_txv_app_create_st20;
  ut20p_app_pkts = pkts;
  int ret = tx_st20p_create_transport(session, p, &p->ops);
  ut20p_app_create = NULL;
  return ret;
}

static int ut20p_app_convert(struct st_frame* src, struct st_frame* dst) {
  MTL_MAY_UNUSED(src);
  MTL_MAY_UNUSED(dst);
  ut_txv_set_mock_ptp_time(ut20p_app_session, ut20p_app_until);
  return 0;
}

static int ut20p_app_converter_notify(void* priv) {
  MTL_MAY_UNUSED(priv);
  return 0;
}

void ut20p_tx_app_converter(ut20p_tx_ctx* ctx, bool plugin, uint64_t until) {
  static struct st_frame_converter slow = {.convert_func = ut20p_app_convert};
  static struct st20_convert_dev_impl dev;
  ut20p_tx_ctx_set_plugin_converter(ctx);
  ctx->pipeline.ops.flags &= ~ST20P_TX_FLAG_EXT_FRAME;
  ut20p_app_until = until;
  dev.dev.notify_frame_available = ut20p_app_converter_notify;
  dev.sessions[0].parent = &dev;
  ctx->pipeline.convert_impl = &dev.sessions[0];
  if (!plugin) ctx->pipeline.internal_converter = &slow;
  for (int i = 0; i < ctx->framebuff_cnt; i++) ctx->framebuffs[i].dst.data_size = 1;
}

int ut20p_tx_app_convert(ut20p_tx_ctx* ctx, int result) {
  struct st20_convert_frame_meta* frame = tx_st20p_convert_get_frame(&ctx->pipeline);
  return frame ? tx_st20p_convert_put_frame(&ctx->pipeline, frame, result) : -EBUSY;
}

void ut20p_tx_app_submit(ut20p_tx_ctx* ctx, void* frame, uint64_t media_time) {
  st_tx_media_set(&ctx->pipeline.media, st20p_tx_media_frame(frame), media_time);
}

void ut20p_tx_app_result(ut20p_tx_ctx* ctx, int idx, struct ut_app_result* r) {
  struct st_tx_media_frame* f = &ctx->framebuffs[idx].media;
  *r = (struct ut_app_result){f->news, f->cause, f->index, f->margin_ns, f->start};
  f->news = false;
}

#include "experimental/media_status_harness.h"

UT_MEDIA_NUMBERS(ut20p_tx_media_numbers, ut20p_tx_ctx, st20p_tx_media_status,
                 struct st_tx_video_session_handle_impl, struct st_tx_video_session_impl,
                 ut_numbers_tx(&s->port_user_stats.common))

void ut20p_tx_count_ends(ut20p_tx_ctx* ctx) {
  static _Atomic uint64_t ended[MTL_CAUSE_SLOTS];
  for (int i = 0; i < MTL_CAUSE_SLOTS; i++) ended[i] = 0;
  ctx->pipeline.media.on = true;
  static _Atomic uint64_t taken;
  ctx->pipeline.media.ended = ended;
  ctx->pipeline.media.taken = &taken;
}

uint64_t ut20p_tx_ended(const ut20p_tx_ctx* ctx, enum mtl_cause cause) {
  return ctx->pipeline.media.ended[cause];
}

/* the converter's thread and the transport's tasklet */
static _Atomic bool ut20p_tx_plugin_stop;
static int ut20p_tx_plugin_sent;
static pthread_t ut20p_tx_plugin_tid;

int st20_tx_free(st20_tx_handle handle); /* declared above under the redirected name */

int ut20p_tx_stub_free(st20_tx_handle handle) {
  struct st_tx_video_session_handle_impl* h = handle;

  /* a session of tx_free_harness.c, the transports of this harness have no parent */
  return h->parent ? st20_tx_free(handle) : 0;
}

static int ut20p_tx_plugin_free(void* priv, st20_convert_priv session) {
  (void)priv;
  (void)session;
  atomic_store(&ut20p_tx_plugin_stop, true);
  pthread_join(ut20p_tx_plugin_tid, NULL);
  return 0;
}

static bool ut20p_tx_plugin_fails; /* no frame gets through the plugin */
static struct st20p_tx_ctx* ut20p_tx_plugin_ctx;
static int ut20p_tx_plugin_reads, ut20p_tx_plugin_bad_reads;

/* the app reads the handle in a callback on the plugin's thread */
static int ut20p_tx_plugin_app_callback(void* priv) {
  struct st20p_tx_ctx* p = ut20p_tx_plugin_ctx;

  (void)priv;
  if (!atomic_load(&p->lc_destroying)) return 0;
  ut20p_tx_plugin_reads++;
  if (!st20p_tx_get_fb_addr(p, 0)) ut20p_tx_plugin_bad_reads++;
  return 0;
}

static int ut20p_tx_plugin_app_done(void* priv, struct st_frame* frame) {
  (void)frame;
  return ut20p_tx_plugin_app_callback(priv);
}

int ut20p_tx_free_plugin_reads(bool fails, int* bad_reads) {
  ut20p_tx_plugin_fails = fails;
  int ret = ut20p_tx_free_with_plugin(3);
  ut20p_tx_plugin_fails = false;
  *bad_reads = ut20p_tx_plugin_bad_reads;
  return ret < 0 ? ret : ut20p_tx_plugin_reads;
}

static void* ut20p_tx_plugin_thread(void* arg) {
  while (!atomic_load(&ut20p_tx_plugin_stop)) {
    struct st20_tx_frame_meta meta = {0};
    uint16_t idx;
    struct st20_convert_frame_meta* frame = tx_st20p_convert_get_frame(arg);

    if (frame) {
      mt_sleep_ms(5);
      tx_st20p_convert_put_frame(arg, frame, ut20p_tx_plugin_fails ? -EIO : 0);
    }
    if (tx_st20p_next_frame(arg, &idx, &meta) == 0) ut20p_tx_plugin_sent++;
  }
  /* no call of the plugin may leave the mark of a callback */
  if (RTE_PER_LCORE(mt_callback_depth)) ut20p_tx_plugin_bad_reads++;
  return NULL;
}

int ut20p_tx_free_with_plugin(int frame_cnt) {
  static struct mtl_main_impl impl;
  static struct st20_convert_dev_impl dev;
  static struct st_tx_video_session_handle_impl transport;
  static struct st_tx_video_session_impl session;
  struct st20p_tx_ctx* p = mt_rte_zmalloc_socket(sizeof(*p), SOCKET_ID_ANY);
  struct st20p_tx_frame* frames =
      mt_rte_zmalloc_socket(sizeof(*frames) * frame_cnt, SOCKET_ID_ANY);

  if (!p || !frames) {
    mt_rte_free(p);
    mt_rte_free(frames);
    return -ENOMEM;
  }
  impl.type = MT_HANDLE_MAIN;
  rte_atomic32_set(&impl.instance_started, 1);
  dev.dev.free_session = ut20p_tx_plugin_free;
  dev.sessions[0].parent = &dev;
  for (int i = 0; i < frame_cnt; i++) {
    frames[i].idx = i;
    frames[i].src.addr[0] = mt_rte_zmalloc_socket(64, SOCKET_ID_ANY);
    frames[i].stat = ST20P_TX_FRAME_READY;
    frames[i].dst.data_size = 1;
    frames[i].convert_frame.src = &frames[i].src;
    frames[i].convert_frame.dst = &frames[i].dst;
    frames[i].convert_frame.priv = &frames[i];
  }
  transport.sch = mt_sch_instance(&impl, 0);
  transport.impl = &session;
  session.free_deadline_ns = 0;
  p->impl = &impl;
  p->type = MT_ST20_HANDLE_PIPELINE_TX;
  p->framebuffs = frames;
  p->framebuff_cnt = frame_cnt;
  p->convert_impl = &dev.sessions[0];
  p->transport = &transport;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->ops.notify_frame_available = ut20p_tx_plugin_app_callback;
  p->ops.notify_frame_done = ut20p_tx_plugin_app_done;
  ut20p_tx_plugin_ctx = p;
  ut20p_tx_plugin_reads = ut20p_tx_plugin_bad_reads = 0;
  p->ready = true;

  ut20p_tx_plugin_sent = 0;
  atomic_store(&ut20p_tx_plugin_stop, false);
  int ret = -pthread_create(&ut20p_tx_plugin_tid, NULL, ut20p_tx_plugin_thread, p);
  if (ret < 0) return ret;
  st20p_tx_free(p);
  return ut20p_tx_plugin_sent;
}
