/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for ST22p (compressed video) TX pipeline-layer concurrency unit
 * tests. Includes the production translation unit so the file-local transport
 * callbacks (tx_st22p_next_frame / tx_st22p_frame_done) are reachable, and
 * hand-initialises the ctx in the derive path so create_transport and the
 * encoder plugin are bypassed.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define st22_tx_create ut22p_tx_capture_create
#define st22_tx_free ut22p_tx_stub_free
#undef MTL_HAS_USDT
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "st2110/pipeline/st22_pipeline_tx.h"

static void (*_Atomic ut22p_before_lock)(void* arg);
static void* ut22p_before_lock_arg;

static int ut22p_mutex_lock(pthread_mutex_t* mutex) {
  void (*hook)(void* arg) = atomic_exchange(&ut22p_before_lock, NULL);
  if (hook) hook(ut22p_before_lock_arg);
  return mt_pthread_mutex_lock(mutex);
}

#define mt_pthread_mutex_lock ut22p_mutex_lock
#include "st2110/pipeline/st22_pipeline_tx.c"
#undef mt_pthread_mutex_lock
#pragma GCC diagnostic pop
#undef st22_tx_create
#undef st22_tx_free

#include "common/ut_common.h"

struct ut22p_tx_ctx {
  struct mtl_main_impl impl;
  struct st22p_tx_ctx pipeline;
  struct st22p_tx_frame* framebuffs;
  int framebuff_cnt;
  uint64_t mock_ptp_ns;
  bool encode_blocking;
  bool blocking;
  struct st22_encode_dev_impl encode_dev;
};

#include "pipeline/st22p_tx_harness.h"

static uint64_t ut22p_ptp_time_fn(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)port;
  struct ut22p_tx_ctx* ctx = (struct ut22p_tx_ctx*)impl; /* impl is ctx's first member */
  return ctx->mock_ptp_ns;
}

int ut22p_tx_init(void) {
  return ut_eal_init();
}

ut22p_tx_ctx* ut22p_tx_ctx_create(int framebuff_cnt) {
  ut22p_tx_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->framebuff_cnt = framebuff_cnt;
  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn = ut22p_ptp_time_fn;

  ctx->framebuffs = calloc(framebuff_cnt, sizeof(struct st22p_tx_frame));
  if (!ctx->framebuffs) {
    free(ctx);
    return NULL;
  }
  for (int i = 0; i < framebuff_cnt; i++) {
    ctx->framebuffs[i].stat = ST22P_TX_FRAME_FREE;
    ctx->framebuffs[i].idx = i;
    /* derive path: tx_st22p_user_frame() returns &dst, so put_frame() recovers
     * the framebuf via dst.priv. */
    ctx->framebuffs[i].dst.priv = &ctx->framebuffs[i];
  }

  struct st22p_tx_ctx* p = &ctx->pipeline;
  p->impl = &ctx->impl;
  p->idx = 0;
  p->socket_id = rte_socket_id();
  p->type = MT_ST22_HANDLE_PIPELINE_TX;
  p->framebuff_cnt = framebuff_cnt;
  p->framebuffs = ctx->framebuffs;
  p->ready = true;
  p->derive = true; /* input_fmt == transport_fmt: put_frame -> ENCODED directly */
  p->ext_frame = false;
  p->encode_impl = NULL; /* derive skips the encoder notify path */
  p->transport = (st22_tx_handle)(uintptr_t)0x1;
  p->block_get = false;
  p->encode_block_get = false;
  /* ops.fps 0 is ST_FPS_P59_94, so cache the period create would cache for it */
  ut22p_tx_set_fps(ctx, ST_FPS_P59_94);
  /* ops.flags left 0: no DROP_WHEN_LATE / USER_PACING, so tx_st22p_if_frame_late
   * returns immediately and next_frame never touches the (absent) transport. */

  return ctx;
}

void ut22p_tx_ctx_destroy(ut22p_tx_ctx* ctx) {
  if (!ctx) return;
  if (ctx->blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.block_wake_cond);
  }
  if (ctx->encode_blocking) {
    mt_pthread_mutex_destroy(&ctx->pipeline.encode_block_wake_mutex);
    mt_pthread_cond_destroy(&ctx->pipeline.encode_block_wake_cond);
  }
  free(ctx->framebuffs);
  free(ctx);
}

void ut22p_tx_ctx_enable_blocking(ut22p_tx_ctx* ctx, uint64_t timeout_ns) {
  struct st22p_tx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  p->block_timeout_ns = timeout_ns;
  p->block_get = true;
  ctx->blocking = true;
}

void ut22p_tx_ctx_enable_encode_blocking(ut22p_tx_ctx* ctx, uint64_t timeout_ns) {
  struct st22p_tx_ctx* p = &ctx->pipeline;
  mt_pthread_mutex_init(&p->encode_block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->encode_block_wake_cond);
  p->encode_block_timeout_ns = timeout_ns;
  p->encode_block_get = true;
  ctx->encode_blocking = true;
}

void ut22p_tx_ctx_set_encoder(ut22p_tx_ctx* ctx) {
  struct st22_encode_session_impl* session = &ctx->encode_dev.sessions[0];
  session->parent = &ctx->encode_dev;
  ctx->pipeline.encode_impl = session;
  ctx->pipeline.derive = false;
  session->codestream_max_size = ST22_ENCODE_MIN_FRAME_SZ + 1;
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    struct st22p_tx_frame* framebuff = &ctx->framebuffs[i];
    framebuff->src.priv = framebuff;
    framebuff->encode_frame.src = &framebuff->src;
    framebuff->encode_frame.dst = &framebuff->dst;
    framebuff->encode_frame.priv = framebuff;
  }
}

void ut22p_tx_set_ready(ut22p_tx_ctx* ctx, bool ready) {
  ctx->pipeline.ready = ready;
}

void ut22p_tx_ctx_allow_frames_done_at_once(ut22p_tx_ctx* ctx) {
  pthread_mutexattr_t attr;

  mt_pthread_mutex_destroy(&ctx->pipeline.block_wake_mutex);
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  mt_pthread_mutex_init(&ctx->pipeline.block_wake_mutex, &attr);
  pthread_mutexattr_destroy(&attr);
}

bool ut22p_tx_wait_blocked(ut22p_tx_ctx* ctx, unsigned int n) {
  return ut_cond_wait_blocked(&ctx->pipeline.block_wake_cond, n);
}

void ut22p_tx_set_notify_frame_available(ut22p_tx_ctx* ctx, int (*notify)(void* priv),
                                         void* priv) {
  ctx->pipeline.ops.notify_frame_available = notify;
  ctx->pipeline.ops.priv = priv;
}

void ut22p_tx_wake_block(ut22p_tx_ctx* ctx) {
  st22p_tx_wake_block(&ctx->pipeline);
}

void ut22p_tx_before_lock(void (*hook)(void* arg), void* arg) {
  ut22p_before_lock_arg = arg;
  ut22p_before_lock = hook;
}

int ut22p_tx_set_block_timeout(ut22p_tx_ctx* ctx, uint64_t timeout_ns) {
  return st22p_tx_set_block_timeout(&ctx->pipeline, timeout_ns);
}

void ut22p_tx_encode_wake_block(ut22p_tx_ctx* ctx) {
  tx_st22p_encode_wake_block(&ctx->pipeline);
}

void ut22p_tx_begin_destroy(ut22p_tx_ctx* ctx) {
  struct st22p_tx_ctx* p = &ctx->pipeline;
  mt_handle_begin_destroy(&p->lc_destroying, &p->type, MT_ST22_HANDLE_PIPELINE_TX);
  mt_handle_begin_destroy(&p->lc_encode_destroying, &p->type, MT_ST22_HANDLE_PIPELINE_TX);
  tx_st22p_block_wake_all(p);
}

int ut22p_tx_encode_get_frame(ut22p_tx_ctx* ctx) {
  return tx_st22p_encode_get_frame(&ctx->pipeline) ? 0 : -EBUSY;
}

struct st22_encode_frame_meta* ut22p_tx_encode_get_meta(ut22p_tx_ctx* ctx) {
  return tx_st22p_encode_get_frame(&ctx->pipeline);
}

int ut22p_tx_encode_put_meta(ut22p_tx_ctx* ctx, struct st22_encode_frame_meta* frame) {
  frame->dst->data_size = ctx->pipeline.encode_impl->codestream_max_size;
  return tx_st22p_encode_put_frame(&ctx->pipeline, frame, 0);
}

int ut22p_tx_framebuff_cnt(const ut22p_tx_ctx* ctx) {
  return ctx->framebuff_cnt;
}

void ut22p_tx_set_ptp_ns(ut22p_tx_ctx* ctx, uint64_t ns) {
  ctx->mock_ptp_ns = ns;
}

void ut22p_tx_set_flags(ut22p_tx_ctx* ctx, uint32_t flags) {
  ctx->pipeline.ops.flags |= flags;
}

void ut22p_tx_set_fps(ut22p_tx_ctx* ctx, enum st_fps fps) {
  ctx->pipeline.ops.fps = fps;
  /* mirror the period st22p_tx_create() caches for ops.fps. Zero it on an
   * out-of-table fps rather than leaving the previous value: a future caller
   * that passes one then fails the window assertions instead of passing on a
   * stale period. */
  if (st_frame_period_ns(fps, &ctx->pipeline.frame_period_ns) < 0)
    ctx->pipeline.frame_period_ns = 0;
}

void ut22p_tx_set_fps_mismatch(ut22p_tx_ctx* ctx, enum st_fps cached_fps,
                               enum st_fps ops_fps) {
  ut22p_tx_set_fps(ctx, cached_fps);
  ctx->pipeline.ops.fps = ops_fps;
}

void ut22p_tx_set_notify_frame_done(ut22p_tx_ctx* ctx,
                                    int (*cb)(void* priv, struct st_frame* frame),
                                    void* priv) {
  ctx->pipeline.ops.notify_frame_done = cb;
  ctx->pipeline.ops.priv = priv;
}

void ut22p_tx_set_notify_frame_late(ut22p_tx_ctx* ctx,
                                    int (*cb)(void* priv, uint64_t epoch_skipped),
                                    void* priv) {
  ctx->pipeline.ops.notify_frame_late = cb;
  ctx->pipeline.ops.priv = priv;
}

struct st_frame* ut22p_tx_get_frame(ut22p_tx_ctx* ctx) {
  return st22p_tx_get_frame(&ctx->pipeline);
}

int ut22p_tx_put_frame(ut22p_tx_ctx* ctx, struct st_frame* frame) {
  return st22p_tx_put_frame(&ctx->pipeline, frame);
}

int ut22p_tx_put_frame_abort(ut22p_tx_ctx* ctx, struct st_frame* frame) {
  return st22p_tx_put_frame_abort(&ctx->pipeline, frame);
}

int ut22p_tx_next_frame(ut22p_tx_ctx* ctx, uint16_t* idx) {
  struct st22_tx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  return tx_st22p_next_frame(&ctx->pipeline, idx, &meta);
}

int ut22p_tx_frame_done(ut22p_tx_ctx* ctx, uint16_t idx) {
  return ut22p_tx_frame_done_status(ctx, idx, ST_FRAME_STATUS_COMPLETE);
}

int ut22p_tx_frame_done_status(ut22p_tx_ctx* ctx, uint16_t idx,
                               enum st_frame_status status) {
  struct st22_tx_frame_meta meta;
  memset(&meta, 0, sizeof(meta));
  meta.status = status;
  return tx_st22p_frame_done(&ctx->pipeline, idx, &meta);
}

int ut22p_tx_frames_done_at_once(ut22p_tx_ctx* ctx, const uint16_t* idx, int n) {
  int ret = 0;

  mt_pthread_mutex_lock(&ctx->pipeline.block_wake_mutex);
  for (int i = 0; i < n && ret >= 0; i++) ret = ut22p_tx_frame_done(ctx, idx[i]);
  mt_pthread_mutex_unlock(&ctx->pipeline.block_wake_mutex);
  return ret;
}

int ut22p_tx_frame_idx(const struct st_frame* frame) {
  const struct st22p_tx_frame* framebuff = frame->priv;
  return framebuff->idx;
}

int ut22p_tx_all_free(const ut22p_tx_ctx* ctx) {
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    if (ctx->framebuffs[i].stat != ST22P_TX_FRAME_FREE) return 0;
  }
  return 1;
}

int ut22p_tx_frame_stat(const ut22p_tx_ctx* ctx, int i) {
  return (int)ctx->framebuffs[i].stat;
}

static struct st22_tx_ops ut22p_tx_transport_ops;

/* experimental/media_time_harness.h: makes the session of the ut_tx*_ctx that mt is */
static st22_tx_handle (*ut22p_app_create)(void* session, struct st22_tx_ops* ops,
                                          int pkts);
static int ut22p_app_pkts;

st22_tx_handle ut22p_tx_capture_create(mtl_handle mt, struct st22_tx_ops* ops) {
  (void)mt;
  if (ut22p_app_create) return ut22p_app_create(mt, ops, ut22p_app_pkts);
  ut22p_tx_transport_ops = *ops;
  return NULL;
}

int ut22p_tx_transport_report_late(ut22p_tx_ctx* ctx, uint64_t epoch_skipped) {
  memset(&ut22p_tx_transport_ops, 0, sizeof(ut22p_tx_transport_ops));
  tx_st22p_create_transport(&ctx->impl, &ctx->pipeline, &ctx->pipeline.ops);
  if (!ut22p_tx_transport_ops.notify_frame_late) return -ENOENT;
  return ut22p_tx_transport_ops.notify_frame_late(ut22p_tx_transport_ops.priv,
                                                  epoch_skipped);
}

static struct mtl_main_impl ut22p_tx_create_impl;

st22p_tx_handle ut22p_tx_create(struct st22p_tx_ops* ops) {
  struct mtl_main_impl* impl = &ut22p_tx_create_impl;
  impl->type = MT_HANDLE_MAIN;
  impl->user_para.num_ports = 1;
  snprintf(impl->user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut22p_port");
  impl->inf[MTL_PORT_P].socket_id = rte_socket_id();
  snprintf(ops->port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut22p_port");
  return st22p_tx_create(impl, ops);
}

#include "experimental/media_time_harness.h"

int ut22p_tx_app_open(ut22p_tx_ctx* ctx, void* session, bool media, uint64_t delay_ns,
                      enum st_fps fps, bool interlaced, int pkts) {
  static _Atomic uint64_t ended[MTL_CAUSE_SLOTS];
  struct st22p_tx_ctx* p = &ctx->pipeline;
  p->impl = session;
  p->ops.flags = media ? ST22P_TX_FLAG_USER_PACING | ST22P_TX_FLAG_USER_TIMESTAMP : 0;
  p->ops.framebuff_cnt = ctx->framebuff_cnt;
  p->ops.fps = fps;
  p->ops.interlaced = interlaced;
  st_frame_period_ns(fps, &p->frame_period_ns);
  p->src_size = 4; /* the codestream */
  if (media) {
    struct st_fps_timing tm;
    st_get_fps_timing(fps, &tm);
    st_tx_media_init(&p->media, tm.mul, tm.den, interlaced, delay_ns);
    static _Atomic uint64_t taken;
    p->media.ended = ended;
    p->media.taken = &taken;
  }
  ut22p_app_create = ut_txv_app_create_st22;
  ut22p_app_pkts = pkts;
  int ret = tx_st22p_create_transport(session, p, &p->ops);
  ut22p_app_create = NULL;
  return ret;
}

void ut22p_tx_app_submit(ut22p_tx_ctx* ctx, void* frame, uint64_t media_time) {
  st_tx_media_set(&ctx->pipeline.media, st22p_tx_media_frame(frame), media_time);
}

void ut22p_tx_app_result(ut22p_tx_ctx* ctx, int idx, struct ut_app_result* r) {
  struct st_tx_media_frame* f = &ctx->framebuffs[idx].media;
  *r = (struct ut_app_result){f->news, f->cause, f->index, f->margin_ns, f->start};
  f->news = false;
}

#include "experimental/media_status_harness.h"

UT_MEDIA_NUMBERS(ut22p_tx_media_numbers, ut22p_tx_ctx, st22p_tx_media_status,
                 struct st22_tx_video_session_handle_impl,
                 struct st_tx_video_session_impl,
                 ut_numbers_tx(&s->port_user_stats.common))

void ut22p_tx_count_ends(ut22p_tx_ctx* ctx) {
  static _Atomic uint64_t ended[MTL_CAUSE_SLOTS];
  for (int i = 0; i < MTL_CAUSE_SLOTS; i++) ended[i] = 0;
  ctx->pipeline.media.on = true;
  static _Atomic uint64_t taken;
  ctx->pipeline.media.ended = ended;
  ctx->pipeline.media.taken = &taken;
}

uint64_t ut22p_tx_ended(const ut22p_tx_ctx* ctx, enum mtl_cause cause) {
  return ctx->pipeline.media.ended[cause];
}

int ut22p_tx_encode(ut22p_tx_ctx* ctx, int result) {
  for (int i = 0; i < ctx->framebuff_cnt; i++) {
    ctx->framebuffs[i].encode_frame.src = &ctx->framebuffs[i].src;
    ctx->framebuffs[i].encode_frame.dst = &ctx->framebuffs[i].dst;
    ctx->framebuffs[i].encode_frame.priv = &ctx->framebuffs[i];
  }
  ctx->pipeline.encode_impl->codestream_max_size = 1 << 20;
  struct st22_encode_frame_meta* frame = tx_st22p_encode_get_frame(&ctx->pipeline);
  if (frame) frame->dst->data_size = 1 << 19;
  int ret = frame ? tx_st22p_encode_put_frame(&ctx->pipeline, frame, result) : -EBUSY;
  if (frame) frame->dst->data_size = 4; /* all that the session of the harness takes */
  return ret;
}

/* the encoder's thread and the transport's tasklet */
static _Atomic bool ut22p_tx_plugin_stop;
static int ut22p_tx_plugin_sent;
static pthread_t ut22p_tx_plugin_tid;
static _Atomic uint32_t* ut22p_tx_plugin_refcnt;

int st22_tx_free(st22_tx_handle handle); /* declared above under the redirected name */

int ut22p_tx_stub_free(st22_tx_handle handle) {
  struct st22_tx_video_session_handle_impl* h = handle;

  /* a session of tx_free_harness.c, the transports of this harness have no parent */
  return h->parent ? st22_tx_free(handle) : 0;
}

static int ut22p_tx_plugin_free(void* priv, st22_encode_priv session) {
  (void)session;
  if (priv) *(uint32_t*)priv = atomic_load(ut22p_tx_plugin_refcnt);
  atomic_store(&ut22p_tx_plugin_stop, true);
  pthread_join(ut22p_tx_plugin_tid, NULL);
  return 0;
}

static bool ut22p_tx_plugin_fails; /* no frame gets through the plugin */
static struct st22p_tx_ctx* ut22p_tx_plugin_ctx;
static int ut22p_tx_plugin_reads, ut22p_tx_plugin_bad_reads;

/* the app reads the handle in a callback on the plugin's thread */
static int ut22p_tx_plugin_app_callback(void* priv) {
  struct st22p_tx_ctx* p = ut22p_tx_plugin_ctx;

  (void)priv;
  if (!atomic_load(&p->lc_destroying)) return 0;
  ut22p_tx_plugin_reads++;
  if (!st22p_tx_get_fb_addr(p, 0)) ut22p_tx_plugin_bad_reads++;
  return 0;
}

int ut22p_tx_free_plugin_reads(bool fails, int* bad_reads) {
  ut22p_tx_plugin_fails = fails;
  int ret = ut22p_tx_free_with_plugin(3);
  ut22p_tx_plugin_fails = false;
  *bad_reads = ut22p_tx_plugin_bad_reads;
  return ret < 0 ? ret : ut22p_tx_plugin_reads;
}

static void* ut22p_tx_plugin_thread(void* arg) {
  while (!atomic_load(&ut22p_tx_plugin_stop)) {
    struct st22_tx_frame_meta meta = {0};
    uint16_t idx;
    struct st22_encode_frame_meta* frame = tx_st22p_encode_get_frame(arg);

    if (frame) {
      mt_sleep_ms(5);
      frame->dst->data_size = ST22_ENCODE_MIN_FRAME_SZ + 1;
      tx_st22p_encode_put_frame(arg, frame, ut22p_tx_plugin_fails ? -EIO : 0);
    }
    if (tx_st22p_next_frame(arg, &idx, &meta) == 0) ut22p_tx_plugin_sent++;
  }
  /* no call of the plugin may leave the mark of a callback */
  if (RTE_PER_LCORE(mt_callback_depth)) ut22p_tx_plugin_bad_reads++;
  return NULL;
}

/* a worker that waits in get_frame until the encoder's calls are refused */
static void* ut22p_tx_blocked_thread(void* arg) {
  struct st22p_tx_ctx* p = arg;

  while (!atomic_load(&p->lc_encode_destroying)) tx_st22p_encode_get_frame(p);
  return NULL;
}

static int ut22p_tx_free_run(int frame_cnt, bool blocked, uint32_t* calls_left) {
  static struct mtl_main_impl impl;
  static struct st22_encode_dev_impl dev;
  static struct st22_tx_video_session_handle_impl transport;
  static struct st_tx_video_session_impl session;
  struct st22p_tx_ctx* p = mt_rte_zmalloc_socket(sizeof(*p), SOCKET_ID_ANY);
  struct st22p_tx_frame* frames =
      mt_rte_zmalloc_socket(sizeof(*frames) * frame_cnt, SOCKET_ID_ANY);

  if (!p || !frames) {
    mt_rte_free(p);
    mt_rte_free(frames);
    return -ENOMEM;
  }
  impl.type = MT_HANDLE_MAIN;
  rte_atomic32_set(&impl.instance_started, 1);
  dev.dev.free_session = ut22p_tx_plugin_free;
  dev.dev.priv = calls_left;
  dev.sessions[0].parent = &dev;
  dev.sessions[0].codestream_max_size = ST22_ENCODE_MIN_FRAME_SZ + 1;
  for (int i = 0; i < frame_cnt; i++) {
    frames[i].idx = i;
    frames[i].src.addr[0] = mt_rte_zmalloc_socket(64, SOCKET_ID_ANY);
    frames[i].stat = blocked ? ST22P_TX_FRAME_FREE : ST22P_TX_FRAME_READY;
    frames[i].encode_frame.src = &frames[i].src;
    frames[i].encode_frame.dst = &frames[i].dst;
    frames[i].encode_frame.priv = &frames[i];
  }
  transport.sch = mt_sch_instance(&impl, 0);
  transport.impl = &session;
  session.free_deadline_ns = 0;
  p->impl = &impl;
  p->type = MT_ST22_HANDLE_PIPELINE_TX;
  p->framebuffs = frames;
  p->framebuff_cnt = frame_cnt;
  p->encode_impl = &dev.sessions[0];
  p->transport = &transport;
  mt_pthread_mutex_init(&p->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->block_wake_cond);
  mt_pthread_mutex_init(&p->encode_block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&p->encode_block_wake_cond);
  p->encode_block_get = blocked;
  p->encode_block_timeout_ns = (uint64_t)10 * NS_PER_S;
  p->ops.notify_frame_available = ut22p_tx_plugin_app_callback;
  ut22p_tx_plugin_ctx = p;
  ut22p_tx_plugin_reads = ut22p_tx_plugin_bad_reads = 0;
  p->ready = true;
  ut22p_tx_plugin_refcnt = &p->lc_encode_refcnt;

  ut22p_tx_plugin_sent = 0;
  atomic_store(&ut22p_tx_plugin_stop, false);
  int ret =
      -pthread_create(&ut22p_tx_plugin_tid, NULL,
                      blocked ? ut22p_tx_blocked_thread : ut22p_tx_plugin_thread, p);
  if (ret < 0) return ret;
  if (blocked) mt_sleep_ms(50); /* it waits by then */
  st22p_tx_free(p);
  return ut22p_tx_plugin_sent;
}

int ut22p_tx_free_with_plugin(int frame_cnt) {
  return ut22p_tx_free_run(frame_cnt, false, NULL);
}

int ut22p_tx_free_with_blocked_encoder(uint32_t* calls_left) {
  uint64_t start = mt_get_monotonic_time();
  int ret = ut22p_tx_free_run(1, true, calls_left);

  return ret < 0 ? ret : (int)((mt_get_monotonic_time() - start) / (uint64_t)NS_PER_MS);
}
