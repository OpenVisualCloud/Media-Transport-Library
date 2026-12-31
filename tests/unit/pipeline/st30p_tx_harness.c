/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for ST30p (audio) TX pipeline-layer unit tests.
 * Includes the production translation unit so the file-local transport
 * callbacks (tx_st30p_next_frame / tx_st30p_frame_done) are reachable, and
 * stubs the libmtl transport symbols the TU references. st30_tx_create is
 * redirected to a recorder that fails, so st30p_tx_create() runs up to its
 * transport step and no further.
 */

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#undef MTL_HAS_USDT
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#define st30_tx_create ut30p_tx_st30_tx_create
#include "st2110/pipeline/st30_pipeline_tx.c"
#undef st30_tx_create
#pragma GCC diagnostic pop

#include "common/ut_common.h"

/* libmtl stubs: only referenced via stats paths we never run. */

int st30_tx_get_session_stats(st30_tx_handle handle, struct st30_tx_user_stats* stats) {
  (void)handle;
  if (stats) memset(stats, 0, sizeof(*stats));
  return 0;
}

int st30_tx_reset_session_stats(st30_tx_handle handle) {
  (void)handle;
  return 0;
}

static int ut30p_tx_transport_ctx_socket;
static struct st30_tx_ops ut30p_tx_transport_ops;

/* experimental/media_time_harness.h: makes the session of the ut_tx*_ctx that mt is */
static st30_tx_handle (*ut30p_app_create)(void* session, struct st30_tx_ops* ops,
                                          int pkts);
static int ut30p_app_pkts;

/* Records the transport ops and the socket st30p_tx_create() placed its ctx on, then
 * fails the create. */
st30_tx_handle ut30p_tx_st30_tx_create(mtl_handle mt, struct st30_tx_ops* ops) {
  (void)mt;
  if (ut30p_app_create) return ut30p_app_create(mt, ops, ut30p_app_pkts);
  ut30p_tx_transport_ops = *ops;
  ut30p_tx_transport_ctx_socket = ((struct st30p_tx_ctx*)ops->priv)->socket_id;
  return NULL;
}

struct ut30p_tx_ctx {
  struct mtl_main_impl impl;
  struct st30p_tx_ctx pipeline;
  struct st30p_tx_frame* framebuffs;
  int framebuff_cnt;
  bool blocking;
};

#include "pipeline/st30p_tx_harness.h"

int ut30p_tx_init(void) {
  return ut_eal_init();
}

ut30p_tx_ctx* ut30p_tx_ctx_create(int framebuff_cnt) {
  ut30p_tx_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->framebuff_cnt = framebuff_cnt;
  ctx->impl.type = MT_HANDLE_MAIN;

  ctx->framebuffs = calloc(framebuff_cnt, sizeof(struct st30p_tx_frame));
  if (!ctx->framebuffs) {
    free(ctx);
    return NULL;
  }
  for (int i = 0; i < framebuff_cnt; i++) {
    ctx->framebuffs[i].stat = ST30P_TX_FRAME_FREE;
    ctx->framebuffs[i].idx = i;
    /* mirrors production init: put_frame() recovers framebuf via frame->priv */
    ctx->framebuffs[i].frame.priv = &ctx->framebuffs[i];
  }

  struct st30p_tx_ctx* p = &ctx->pipeline;
  p->impl = &ctx->impl;
  p->idx = 0;
  p->socket_id = rte_socket_id();
  p->type = MT_ST30_HANDLE_PIPELINE_TX;
  p->framebuff_cnt = framebuff_cnt;
  p->framebuffs = ctx->framebuffs;
  p->ready = true;
  p->transport = (st30_tx_handle)(uintptr_t)0x1;
  p->block_get = false;
  p->usdt_dump_fd = -1; /* keep usdt_dump_close() a no-op (avoid close(0)) */
  p->frames_per_sec = 1000;
  /* ops.flags left 0: no DROP_WHEN_LATE / USER_PACING, so tx_st30p_if_frame_late
   * returns immediately and next_frame never touches the (absent) transport. */

  return ctx;
}

void ut30p_tx_ctx_destroy(ut30p_tx_ctx* ctx) {
  if (!ctx) return;
  if (ctx->blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.block_wake_cond);
  }
  free(ctx->framebuffs);
  free(ctx);
}

void ut30p_tx_ctx_enable_blocking(ut30p_tx_ctx* ctx, uint64_t timeout_ns) {
  struct st30p_tx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->block_timeout_ns = timeout_ns;
  p->wake_on_destroy = (void (*)(void*))tx_st30p_block_wake;
  p->block_get = true;
  ctx->blocking = true;
}

bool ut30p_tx_wait_blocked(ut30p_tx_ctx* ctx, unsigned int n) {
  return ut_cond_wait_blocked(&ctx->pipeline.block_wake_cond, n);
}

void ut30p_tx_set_notify_frame_available(ut30p_tx_ctx* ctx, int (*notify)(void* priv),
                                         void* priv) {
  ctx->pipeline.ops.notify_frame_available = notify;
  ctx->pipeline.ops.priv = priv;
}

void ut30p_tx_wake_block(ut30p_tx_ctx* ctx) {
  st30p_tx_wake_block(&ctx->pipeline);
}

void ut30p_tx_frame_free_wake(ut30p_tx_ctx* ctx) {
  tx_st30p_notify_frame_available(&ctx->pipeline);
}

void ut30p_tx_force_destroying(ut30p_tx_ctx* ctx) {
  atomic_store_explicit(&ctx->pipeline.lc_destroying, 1, memory_order_release);
}

void ut30p_tx_begin_destroy(ut30p_tx_ctx* ctx) {
  struct st30p_tx_ctx* p = &ctx->pipeline;
  mt_handle_begin_destroy(&p->lc_destroying, &p->type, MT_ST30_HANDLE_PIPELINE_TX);
  tx_st30p_block_wake(p);
}

int ut30p_tx_framebuff_cnt(const ut30p_tx_ctx* ctx) {
  return ctx->framebuff_cnt;
}

struct st30_frame* ut30p_tx_get_frame(ut30p_tx_ctx* ctx) {
  return st30p_tx_get_frame(&ctx->pipeline);
}

int ut30p_tx_put_frame(ut30p_tx_ctx* ctx, struct st30_frame* frame) {
  return st30p_tx_put_frame(&ctx->pipeline, frame);
}

int ut30p_tx_put_frame_abort(ut30p_tx_ctx* ctx, struct st30_frame* frame) {
  return st30p_tx_put_frame_abort(&ctx->pipeline, frame);
}

int ut30p_tx_next_frame(ut30p_tx_ctx* ctx, uint16_t* idx) {
  struct st30_tx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  return tx_st30p_next_frame(&ctx->pipeline, idx, &meta);
}

int ut30p_tx_frame_done(ut30p_tx_ctx* ctx, uint16_t idx) {
  return ut30p_tx_frame_done_status(ctx, idx, ST_FRAME_STATUS_COMPLETE);
}

void ut30p_tx_frames_counted(ut30p_tx_ctx* ctx, uint64_t* sent, uint64_t* dropped) {
  *sent = atomic_load(&ctx->pipeline.stat_frames_sent);
  *dropped = atomic_load(&ctx->pipeline.stat_frames_dropped);
}

int ut30p_tx_frame_done_status(ut30p_tx_ctx* ctx, uint16_t idx,
                               enum st_frame_status status) {
  struct st30_tx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  meta.status = status;
  return tx_st30p_frame_done(&ctx->pipeline, idx, &meta);
}

void ut30p_tx_set_frame_ready(ut30p_tx_ctx* ctx, int idx) {
  atomic_store_explicit(&ctx->framebuffs[idx].stat, ST30P_TX_FRAME_READY,
                        memory_order_release);
}

int ut30p_tx_frame_idx(const struct st30_frame* frame) {
  const struct st30p_tx_frame* framebuff = frame->priv;
  return framebuff->idx;
}

int ut30p_tx_all_free(const ut30p_tx_ctx* ctx) {
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    if (ctx->framebuffs[i].stat != ST30P_TX_FRAME_FREE) return 0;
  }
  return 1;
}

int ut30p_tx_frame_stat(const ut30p_tx_ctx* ctx, int i) {
  return (int)ctx->framebuffs[i].stat;
}

uint64_t ut30p_tx_stat_frames_sent(const ut30p_tx_ctx* ctx) {
  return ctx->pipeline.stat_frames_sent;
}

int ut30p_tx_create_ctx_socket(int nic_socket, uint32_t flags, int socket_id) {
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  if (!impl) return INT_MIN;
  impl->type = MT_HANDLE_MAIN;
  impl->user_para.num_ports = 1;
  snprintf(impl->user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut30p_tx_port");
  impl->inf[MTL_PORT_P].socket_id = nic_socket;

  struct st30p_tx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.name = "ut30p_tx_create";
  ops.port.num_port = 1;
  snprintf(ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut30p_tx_port");
  ops.fmt = ST30_FMT_PCM16;
  ops.channel = 1;
  ops.sampling = ST30_SAMPLING_48K;
  ops.ptime = ST30_PTIME_1MS;
  ops.framebuff_cnt = 1;
  ops.framebuff_size = 96;
  ops.flags = flags;
  ops.socket_id = socket_id;

  ut30p_tx_transport_ctx_socket = INT_MIN;
  st30p_tx_create(impl, &ops);
  free(impl);
  return ut30p_tx_transport_ctx_socket;
}

void ut30p_tx_set_notify_frame_late(ut30p_tx_ctx* ctx,
                                    int (*cb)(void* priv, uint64_t epoch_skipped),
                                    void* priv) {
  ctx->pipeline.ops.notify_frame_late = cb;
  ctx->pipeline.ops.priv = priv;
}

int ut30p_tx_transport_event(ut30p_tx_ctx* ctx, bool flag,
                             int (*cb)(void* priv, enum st_event event, void* args),
                             void* priv, enum st_event event) {
  ctx->pipeline.ops.notify_event = cb;
  if (flag)
    ctx->pipeline.ops.flags |= ST30P_TX_FLAG_NOTIFY_EVENT;
  else
    ctx->pipeline.ops.flags &= ~ST30P_TX_FLAG_NOTIFY_EVENT;
  ctx->pipeline.ops.priv = priv;
  memset(&ut30p_tx_transport_ops, 0, sizeof(ut30p_tx_transport_ops));
  tx_st30p_create_transport(&ctx->impl, &ctx->pipeline, &ctx->pipeline.ops);
  if (!(ut30p_tx_transport_ops.flags & ST30_TX_FLAG_NOTIFY_EVENT) ||
      !ut30p_tx_transport_ops.notify_event)
    return -ENOENT;
  return ut30p_tx_transport_ops.notify_event(ut30p_tx_transport_ops.priv, event, NULL);
}

int ut30p_tx_transport_report_late(ut30p_tx_ctx* ctx, uint64_t epoch_skipped) {
  memset(&ut30p_tx_transport_ops, 0, sizeof(ut30p_tx_transport_ops));
  tx_st30p_create_transport(&ctx->impl, &ctx->pipeline, &ctx->pipeline.ops);
  if (!ut30p_tx_transport_ops.notify_frame_late) return -ENOENT;
  return ut30p_tx_transport_ops.notify_frame_late(ut30p_tx_transport_ops.priv,
                                                  epoch_skipped);
}

st30p_tx_handle ut30p_tx_handle(ut30p_tx_ctx* ctx) {
  return &ctx->pipeline;
}

void ut30p_tx_set_notify_frame_done(ut30p_tx_ctx* ctx,
                                    int (*cb)(void* priv, struct st30_frame* frame),
                                    void* priv) {
  ctx->pipeline.ops.notify_frame_done = cb;
  ctx->pipeline.ops.priv = priv;
}

#include "experimental/media_time_harness.h"

int ut30p_tx_app_open(ut30p_tx_ctx* ctx, void* session, bool media, uint64_t delay_ns,
                      enum st30_sampling sampling, enum st30_ptime ptime, int pkts) {
  static _Atomic uint64_t ended[MTL_CAUSE_SLOTS];
  struct st30p_tx_ctx* p = &ctx->pipeline;
  p->impl = session;
  p->ops.flags = media ? ST30P_TX_FLAG_USER_PACING : 0;
  p->ops.framebuff_cnt = ctx->framebuff_cnt;
  p->ops.sampling = sampling;
  p->ops.ptime = ptime;
  if (media) {
    uint32_t samples = st30_get_sample_num(ptime, sampling);
    st_tx_media_init_audio(&p->media, st30_get_sample_rate(sampling), samples,
                           samples * pkts, delay_ns);
    static _Atomic uint64_t taken;
    p->media.ended = ended;
    p->media.taken = &taken;
  }
  ut30p_app_create = ut_txa30_app_create;
  ut30p_app_pkts = pkts;
  int ret = tx_st30p_create_transport(session, p, &p->ops);
  ut30p_app_create = NULL;
  return ret;
}

void ut30p_tx_app_submit(ut30p_tx_ctx* ctx, void* frame, uint64_t media_time) {
  st_tx_media_set(&ctx->pipeline.media, st30p_tx_media_frame(frame), media_time);
}

void ut30p_tx_app_result(ut30p_tx_ctx* ctx, int idx, struct ut_app_result* r) {
  struct st_tx_media_frame* f = &ctx->framebuffs[idx].media;
  *r = (struct ut_app_result){f->news, f->cause, f->index, f->margin_ns, f->start};
  f->news = false;
}

#include "experimental/media_status_harness.h"

UT_MEDIA_NUMBERS(ut30p_tx_media_numbers, ut30p_tx_ctx, st30p_tx_media_status,
                 struct st_tx_audio_session_handle_impl, struct st_tx_audio_session_impl,
                 {
                   ut_numbers_tx(&s->port_user_stats.common);
                   s->tx_pacing_way =
                       special ? ST30_TX_PACING_WAY_RL : ST30_TX_PACING_WAY_TSC;
                   s->st30_pkt_size = UT_NUM_PKT_SIZE;
                   for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
                     s->port_user_stats.common.port[i].build = UT_NUM_BUILT + i;
                 })
