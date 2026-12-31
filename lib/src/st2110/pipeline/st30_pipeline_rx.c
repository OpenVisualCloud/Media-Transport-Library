/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 3024 Intel Corporation
 */

#include "st30_pipeline_rx.h"

#include "../../mt_handle_guard.h"
#include "../../mt_log.h"
#include "../../mt_stat.h"

static const char* st30p_rx_frame_stat_name[ST30P_RX_FRAME_STATUS_MAX] = {
    "free",
    "ready",
    "in_user",
};

static const char* rx_st30p_stat_name(enum st30p_rx_frame_status stat) {
  return st30p_rx_frame_stat_name[stat];
}

static uint16_t rx_st30p_next_idx(struct st30p_rx_ctx* ctx, uint16_t idx) {
  /* point to next */
  uint16_t next_idx = idx;
  next_idx++;
  if (next_idx >= ctx->framebuff_cnt) next_idx = 0;
  return next_idx;
}

static void rx_st30p_block_wake(struct st30p_rx_ctx* ctx) {
  /* notify block */
  mt_pthread_mutex_lock(&ctx->block_wake_mutex);
  ctx->block_wake_pending = true;
  mt_pthread_cond_broadcast(&ctx->block_wake_cond);
  mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
}

static void rx_st30p_notify_frame_available(struct st30p_rx_ctx* ctx) {
  if (ctx->ops.notify_frame_available) { /* notify app */
    ctx->ops.notify_frame_available(ctx->ops.priv);
  }

  if (ctx->block_get) {
    /* signal only, the waiter claims the frame itself */
    mt_pthread_mutex_lock(&ctx->block_wake_mutex);
    mt_pthread_cond_signal(&ctx->block_wake_cond);
    mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
  }
}

static struct st30p_rx_frame* rx_st30p_next_available(
    struct st30p_rx_ctx* ctx, uint16_t idx_start, enum st30p_rx_frame_status desired) {
  uint16_t idx = idx_start;
  struct st30p_rx_frame* framebuff;

  /* check ready frame from idx_start */
  while (1) {
    framebuff = &ctx->framebuffs[idx];
    if (desired == atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
      /* find one desired */
      return framebuff;
    }
    idx = rx_st30p_next_idx(ctx, idx);
    if (idx == idx_start) {
      /* loop all frames end */
      break;
    }
  }

  /* no any desired frame */
  return NULL;
}

/* Scan for the oldest framebuff in state `desired` and atomically claim it by
 * transitioning it to `claimed`. A concurrent thread can win the race on
 * the scanned candidate between the scan and the claim; on a lost race this
 * keeps scanning instead of giving up, so the caller only sees NULL once every
 * slot has genuinely been checked and found unavailable. */
static struct st30p_rx_frame* rx_st30p_claim_oldest(struct st30p_rx_ctx* ctx,
                                                    enum st30p_rx_frame_status desired,
                                                    enum st30p_rx_frame_status claimed) {
  struct st30p_rx_frame* framebuff;

  while ((framebuff = ST_OLDEST_FRAMEBUFF(ctx, desired))) {
    uint32_t expected = desired;
    if (atomic_compare_exchange_strong_explicit(&framebuff->stat, &expected, claimed,
                                                memory_order_acq_rel,
                                                memory_order_relaxed))
      return framebuff;
  }

  return NULL;
}

/* For mtl_session.h: what is missing before this frame, and when it came. */
static void rx_st30p_note_media(struct st30p_rx_ctx* ctx,
                                const struct st30_rx_frame_meta* meta,
                                struct st30p_rx_frame* framebuff) {
  if (!ctx->media.clock) return;

  const struct st30_rx_user_stats* stats = &ctx->transport->impl->port_user_stats;
  struct st_rx_media_news news = {
      .rtp = meta->rtp_timestamp,
      .known = atomic_load_explicit(&ctx->media.no_buffer, memory_order_relaxed),
      .no_room = stats->stat_slot_get_frame_fail,
  };
  if (!(ctx->ops.flags & ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME))
    news.known += stats->stat_frames_incomplete;
  st_rx_media_take(ctx->impl, &ctx->media, &news, &framebuff->media);
}

static int rx_st30p_frame_ready(void* priv, void* addr, struct st30_rx_frame_meta* meta) {
  struct st30p_rx_ctx* ctx = priv;
  struct st30p_rx_frame* framebuff;

  if (!ctx->ready) return -EBUSY; /* not ready */

  framebuff =
      rx_st30p_next_available(ctx, ctx->framebuff_producer_idx, ST30P_RX_FRAME_FREE);

  /* not any free frame */
  if (!framebuff) {
    ctx->stat_busy++;
    /* relaxed atomic: written from tasklet, read from any thread via
     * st30p_rx_get_session_stats(); no ordering vs other state required. */
    atomic_fetch_add_explicit(&ctx->stat_frames_dropped, 1, memory_order_relaxed);
    st_rx_media_count(&ctx->media.no_buffer);
    return -EBUSY;
  }

  struct st30_frame* frame = &framebuff->frame;
  framebuff->seq_number = ctx->framebuff_sequence_number++;
  frame->addr = addr;
  /* whole frame, like st20p: an incomplete frame's gaps read as silence */
  frame->data_size = ctx->ops.framebuff_size;
  frame->tfmt = meta->tfmt;
  frame->timestamp = meta->timestamp;
  frame->receive_timestamp = meta->timestamp_first_pkt;
  frame->rtp_timestamp = meta->rtp_timestamp;
  frame->status = meta->status;
  rx_st30p_note_media(ctx, meta, framebuff);
  st_rx_media_count(&ctx->media.ready);
  atomic_store_explicit(&framebuff->stat, ST30P_RX_FRAME_READY, memory_order_release);
  /* point to next */
  ctx->framebuff_producer_idx = rx_st30p_next_idx(ctx, framebuff->idx);

  dbg("%s(%d), frame %u(%p) succ\n", __func__, ctx->idx, framebuff->idx, frame->addr);
  /* notify app to a ready frame */
  rx_st30p_notify_frame_available(ctx);

  MT_USDT_ST30P_RX_FRAME_AVAILABLE(ctx->idx, framebuff->idx, frame->addr,
                                   meta->rtp_timestamp, meta->frame_recv_size);
  return 0;
}

static int rx_st30p_create_transport(struct mtl_main_impl* impl, struct st30p_rx_ctx* ctx,
                                     struct st30p_rx_ops* ops) {
  int idx = ctx->idx;
  struct st30_rx_ops ops_rx;
  st30_rx_handle transport;

  memset(&ops_rx, 0, sizeof(ops_rx));
  ops_rx.name = ops->name;
  ops_rx.priv = ctx;
  ops_rx.num_port = RTE_MIN(ops->port.num_port, MTL_SESSION_PORT_MAX);
  ops_rx.payload_type = ops->port.payload_type;
  ops_rx.ssrc = ops->port.ssrc;
  for (int i = 0; i < ops_rx.num_port; i++) {
    memcpy(ops_rx.ip_addr[i], ops->port.ip_addr[i], MTL_IP_ADDR_LEN);
    memcpy(ops_rx.mcast_sip_addr[i], ops->port.mcast_sip_addr[i], MTL_IP_ADDR_LEN);
    snprintf(ops_rx.port[i], MTL_PORT_MAX_LEN, "%s", ops->port.port[i]);
    ops_rx.udp_port[i] = ops->port.udp_port[i];
  }

  ops_rx.fmt = ops->fmt;
  ops_rx.channel = ops->channel;
  ops_rx.sampling = ops->sampling;
  ops_rx.ptime = ops->ptime;
  ops_rx.framebuff_cnt = ops->framebuff_cnt;
  ops_rx.framebuff_size = ops->framebuff_size;
  ops_rx.type = ST30_TYPE_FRAME_LEVEL;
  ops_rx.notify_frame_ready = rx_st30p_frame_ready;

  if (ops->flags & ST30P_RX_FLAG_DATA_PATH_ONLY)
    ops_rx.flags |= ST30_RX_FLAG_DATA_PATH_ONLY;
  if (ops->flags & ST30P_RX_FLAG_FORCE_NUMA) {
    ops_rx.socket_id = ops->socket_id;
    ops_rx.flags |= ST30_RX_FLAG_FORCE_NUMA;
  }
  if (ops->flags & ST30P_RX_FLAG_SIMULATE_PKT_LOSS)
    ops_rx.flags |= ST30_RX_FLAG_SIMULATE_PKT_LOSS;
  if (ops->flags & ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME)
    ops_rx.flags |= ST30_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;

  transport = st30_rx_create(impl, &ops_rx);
  if (!transport) {
    err("%s(%d), transport create fail\n", __func__, idx);
    return -EIO;
  }
  ctx->transport = transport;
  if (ctx->media.clock) transport->impl->media = &ctx->media;
  ctx->frames_per_sec = transport->impl->frames_per_sec;

  return 0;
}

static int rx_st30p_uinit_fbs(struct st30p_rx_ctx* ctx) {
  if (ctx->framebuffs) {
    mt_rte_free(ctx->framebuffs);
    ctx->framebuffs = NULL;
  }

  return 0;
}

static int rx_st30p_init_fbs(struct st30p_rx_ctx* ctx, struct st30p_rx_ops* ops) {
  int idx = ctx->idx;
  int soc_id = ctx->socket_id;
  struct st30p_rx_frame* frames;

  frames = mt_rte_zmalloc_socket(sizeof(*frames) * ctx->framebuff_cnt, soc_id);
  if (!frames) {
    err("%s(%d), frames malloc fail\n", __func__, idx);
    return -ENOMEM;
  }
  ctx->framebuffs = frames;

  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    struct st30p_rx_frame* framebuff = &frames[i];
    struct st30_frame* frame = &framebuff->frame;

    atomic_store_explicit(&framebuff->stat, ST30P_RX_FRAME_FREE, memory_order_relaxed);
    framebuff->idx = i;

    /* addr will be resolved later in rx_st30p_frame_ready */
    frame->priv = framebuff;
    frame->fmt = ops->fmt;
    frame->channel = ops->channel;
    frame->sampling = ops->sampling;
    frame->ptime = ops->ptime;
    /* same to framebuffer size */
    frame->buffer_size = frame->data_size = ops->framebuff_size;
    frame->receive_timestamp = 0;
    dbg("%s(%d), init fb %u\n", __func__, idx, i);
  }

  return 0;
}

static int rx_st30p_stat(void* priv) {
  struct st30p_rx_ctx* ctx = priv;
  struct st30p_rx_frame* framebuff = ctx->framebuffs;
  uint16_t producer_idx;
  uint16_t consumer_idx;
  enum st30p_rx_frame_status producer_stat;
  enum st30p_rx_frame_status consumer_stat;

  if (!ctx->ready) return -EBUSY; /* not ready */

  producer_idx = ctx->framebuff_producer_idx;
  consumer_idx = ctx->framebuff_consumer_idx;
  producer_stat = framebuff[producer_idx].stat;
  consumer_stat = framebuff[consumer_idx].stat;

  notice("RX_st30p(%d,%s), p(%d:%s) c(%d:%s)\n", ctx->idx, ctx->ops_name, producer_idx,
         rx_st30p_stat_name(producer_stat), consumer_idx,
         rx_st30p_stat_name(consumer_stat));

  notice("RX_st30p(%d), frame get try %d succ %d, put %d\n", ctx->idx,
         ctx->stat_get_frame_try, ctx->stat_get_frame_succ, ctx->stat_put_frame);
  ctx->stat_get_frame_try = 0;
  ctx->stat_get_frame_succ = 0;
  ctx->stat_put_frame = 0;

  if (ctx->stat_busy) {
    warn("RX_st30p(%d), stat_busy %d in rx frame ready\n", ctx->idx, ctx->stat_busy);
    ctx->stat_busy = 0;
  }

  return 0;
}

/* rx_st30p_get_block_wait inlined into st30p_rx_get_frame; see mt_handle_guard.h */

static int rx_st30p_usdt_dump_close(struct st30p_rx_ctx* ctx) {
  int idx = ctx->idx;

  if (ctx->usdt_dump_fd >= 0) {
    info("%s(%d), close fd %d, dumped frames %d\n", __func__, idx, ctx->usdt_dump_fd,
         ctx->usdt_dumped_frames);
    close(ctx->usdt_dump_fd);
    ctx->usdt_dump_fd = -1;
  }
  return 0;
}

static int rx_st30p_usdt_dump_frame(struct st30p_rx_ctx* ctx, struct st30_frame* frame) {
  int idx = ctx->idx;
  int ret;

  if (ctx->usdt_dump_fd < 0) {
    struct st30p_rx_ops* ops = &ctx->ops;
    snprintf(ctx->usdt_dump_path, sizeof(ctx->usdt_dump_path),
             "imtl_usdt_st30prx_s%d_%d_%d_c%u_XXXXXX.pcm", idx,
             st30_get_sample_rate(ops->sampling), st30_get_sample_size(ops->fmt) * 8,
             ops->channel);
    ret = mt_mkstemps(ctx->usdt_dump_path, strlen(".pcm"));
    if (ret < 0) {
      err("%s(%d), mkstemps %s fail %d\n", __func__, idx, ctx->usdt_dump_path, ret);
      return ret;
    }
    ctx->usdt_dump_fd = ret;
    info("%s(%d), mkstemps succ on %s fd %d\n", __func__, idx, ctx->usdt_dump_path,
         ctx->usdt_dump_fd);
  }

  /* write frame to dump file */
  ssize_t n = write(ctx->usdt_dump_fd, frame->addr, frame->data_size);
  if ((size_t)n != frame->data_size) {
    warn("%s(%d), write fail %" PRIu64 "\n", __func__, idx, n);
  } else {
    ctx->usdt_dumped_frames++;
    /* logging every 1 sec */
    if ((ctx->usdt_dumped_frames % (ctx->frames_per_sec * 1)) == 0) {
      MT_USDT_ST30P_RX_FRAME_DUMP(idx, ctx->usdt_dump_path, ctx->usdt_dumped_frames);
    }
  }

  return 0;
}

struct st30_frame* st30p_rx_get_frame(st30p_rx_handle handle) {
  struct st30p_rx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st30p_rx_frame* framebuff;
  struct st30_frame* frame = NULL;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, NULL);

  if (!ctx->ready) goto out; /* not ready */

  ctx->stat_get_frame_try++;

  /* Claim READY->IN_USER. rx_st30p_claim_oldest() retries across the ring
   * on a lost CAS race, so it only returns NULL once every slot has actually
   * been checked -- unlike a scan-then-single-CAS-attempt, which could give up
   * even while other READY frames remain (spurious failure under contention). */
  framebuff = rx_st30p_claim_oldest(ctx, ST30P_RX_FRAME_READY, ST30P_RX_FRAME_IN_USER);
  if (!framebuff && ctx->block_get) { /* wait here */
    struct timespec deadline;
    clock_gettime(MT_THREAD_TIMEDWAIT_CLOCK_ID, &deadline);
    timespec_add_ns(&deadline,
                    atomic_load_explicit(&ctx->block_timeout_ns, memory_order_relaxed));
    mt_pthread_mutex_lock(&ctx->block_wake_mutex);
    while (!ctx->block_wake_pending &&
           !atomic_load_explicit(&ctx->lc_destroying, memory_order_acquire)) {
      framebuff =
          rx_st30p_claim_oldest(ctx, ST30P_RX_FRAME_READY, ST30P_RX_FRAME_IN_USER);
      if (framebuff) break;
      int _ret = mt_pthread_cond_timedwait(&ctx->block_wake_cond, &ctx->block_wake_mutex,
                                           &deadline);
      if (_ret) break;
    }
    ctx->block_wake_pending = false;
    mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
    if (!framebuff) {
      if (atomic_load_explicit(&ctx->lc_destroying, memory_order_acquire)) goto out;
      /* get again */
      framebuff =
          rx_st30p_claim_oldest(ctx, ST30P_RX_FRAME_READY, ST30P_RX_FRAME_IN_USER);
    }
  }
  /* not any converted frame */
  if (!framebuff) {
    goto out;
  }
  /* only for the dump */
  ctx->framebuff_consumer_idx = rx_st30p_next_idx(ctx, framebuff->idx);

  frame = &framebuff->frame;
  ctx->stat_get_frame_succ++;
  atomic_fetch_add_explicit(&ctx->stat_frames_received, 1, memory_order_relaxed);
  if (frame->status == ST_FRAME_STATUS_CORRUPTED)
    atomic_fetch_add_explicit(&ctx->stat_frames_corrupted, 1, memory_order_relaxed);
  MT_USDT_ST30P_RX_FRAME_GET(idx, framebuff->idx, frame->addr);
  dbg("%s(%d), frame %u(%p) succ\n", __func__, idx, framebuff->idx, frame->addr);
  /* check if dump USDT enabled */
  if (MT_USDT_ST30P_RX_FRAME_DUMP_ENABLED()) {
    rx_st30p_usdt_dump_frame(ctx, frame);
  } else {
    rx_st30p_usdt_dump_close(ctx);
  }
out:
  MT_HANDLE_RELEASE(ctx);
  return frame;
}

int st30p_rx_put_frame(st30p_rx_handle handle, struct st30_frame* frame) {
  struct st30p_rx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st30p_rx_frame* framebuff = frame->priv;
  uint16_t consumer_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  if (ST30P_RX_FRAME_IN_USER !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, consumer_idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
    ret = -EIO;
    goto out;
  }

  /* free the frame */
  st30_rx_put_framebuff(ctx->transport, frame->addr);
  atomic_store_explicit(&framebuff->stat, ST30P_RX_FRAME_FREE, memory_order_release);
  ctx->stat_put_frame++;

  MT_USDT_ST30P_RX_FRAME_PUT(idx, framebuff->idx, frame->addr);
  dbg("%s(%d), frame %u(%p) succ\n", __func__, idx, consumer_idx, frame->addr);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_rx_put_frame_abort(st30p_rx_handle handle, struct st30_frame* frame) {
  struct st30p_rx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st30p_rx_frame* framebuff = frame->priv;
  uint16_t consumer_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  if (ST30P_RX_FRAME_IN_USER !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, consumer_idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
    ret = -EIO;
    goto out;
  }

  /* free the frame without processing */
  st30_rx_put_framebuff(ctx->transport, frame->addr);
  atomic_store_explicit(&framebuff->stat, ST30P_RX_FRAME_FREE, memory_order_release);
  dbg("%s(%d), frame %u aborted\n", __func__, idx, consumer_idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

void st30p_rx_media_status(st30p_rx_handle pipe, struct st_media_status* m) {
  struct st30p_rx_ctx* ctx = pipe;
  const struct st_rx_audio_session_impl* s = ctx->transport->impl;

  st_rx_media_ports(&s->port_user_stats.common, s->misfits, m);
  st_rx_media_frames(&ctx->media, m);
  m->frames_incomplete = ST_MEDIA_READ(s->port_user_stats.stat_frames_incomplete);
  m->no_room = ST_MEDIA_READ(s->port_user_stats.stat_slot_get_frame_fail);
}

int st30p_rx_free(st30p_rx_handle handle) {
  struct st30p_rx_ctx* ctx = handle;
  struct mtl_main_impl* impl;

  if (!handle) {
    err("%s, NULL handle\n", __func__);
    return -EINVAL;
  }

  int _gd = mt_handle_begin_destroy(&ctx->lc_destroying, &ctx->type,
                                    MT_ST30_HANDLE_PIPELINE_RX);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s(%d), invalid type %d\n", __func__, ctx->idx, ctx->type);
    return _gd;
  }
  if (ctx->wake_on_destroy) ctx->wake_on_destroy(ctx);
  mt_handle_drain(&ctx->lc_refcnt);

  impl = ctx->impl;

  notice("%s(%d), start\n", __func__, ctx->idx);

  if (ctx->ready) {
    mt_stat_unregister(impl, rx_st30p_stat, ctx);
  }

  if (ctx->transport) {
    st30_rx_free(ctx->transport);
    ctx->transport = NULL;
  }
  rx_st30p_uinit_fbs(ctx);
  rx_st30p_usdt_dump_close(ctx);

  mt_pthread_mutex_destroy(&ctx->block_wake_mutex);
  mt_pthread_cond_destroy(&ctx->block_wake_cond);
  notice("%s(%d), succ\n", __func__, ctx->idx);
  mt_rte_free(ctx);

  return 0;
}

st30p_rx_handle st30p_rx_create_media(mtl_handle mt, struct st30p_rx_ops* ops,
                                      const struct st_rx_media* media) {
  const char* const func = "st30p_rx_create"; /* in the log: what programs call */
  static int st30p_rx_idx;
  struct mtl_main_impl* impl = mt;
  struct st30p_rx_ctx* ctx;
  int ret;
  int idx = st30p_rx_idx;

  /* validate the input parameters */
  if (!mt || !ops) {
    err("%s(%d), NULL input parameters \n", func, idx);
    return NULL;
  }

  notice("%s, start for %s\n", func, mt_string_safe(ops->name));

  if (impl->type != MT_HANDLE_MAIN) {
    err("%s, invalid type %d\n", func, impl->type);
    return NULL;
  }

  enum mtl_port port = mt_port_by_name(impl, ops->port.port[MTL_SESSION_PORT_P]);
  if (port >= MTL_PORT_MAX) return NULL;
  int socket = mt_socket_id(impl, port);

  if (ops->flags & ST30P_RX_FLAG_FORCE_NUMA) {
    socket = ops->socket_id;
    info("%s, ST30P_RX_FLAG_FORCE_NUMA to socket %d\n", func, socket);
  }

  ctx = mt_rte_zmalloc_socket(sizeof(*ctx), socket);
  if (!ctx) {
    err("%s, ctx malloc fail on socket %d\n", func, socket);
    return NULL;
  }

  ctx->idx = idx;
  ctx->socket_id = socket;
  ctx->ready = false;
  ctx->impl = impl;
  ctx->type = MT_ST30_HANDLE_PIPELINE_RX;
  ctx->wake_on_destroy = (void (*)(void*))rx_st30p_block_wake;
  ctx->usdt_dump_fd = -1;

  mt_pthread_mutex_init(&ctx->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&ctx->block_wake_cond);
  ctx->block_timeout_ns = NS_PER_S;
  ctx->block_wake_pending = false;
  if (ops->flags & ST30P_RX_FLAG_BLOCK_GET) ctx->block_get = true;

  /* copy ops */
  if (ops->name) {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "%s", ops->name);
  } else {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "ST30P_RX_%d", idx);
  }
  ctx->ops = *ops;
  if (media) ctx->media = *media;

  ctx->framebuff_cnt = ops->framebuff_cnt;
  /* init fbs */
  ret = rx_st30p_init_fbs(ctx, ops);
  if (ret < 0) {
    err("%s(%d), init fbs fail %d\n", func, idx, ret);
    st30p_rx_free(ctx);
    return NULL;
  }

  /* crete transport handle */
  ret = rx_st30p_create_transport(impl, ctx, ops);
  if (ret < 0) {
    err("%s(%d), create transport fail\n", func, idx);
    st30p_rx_free(ctx);
    return NULL;
  }

  /* all ready now */
  ctx->ready = true;
  notice("%s(%d), flags 0x%x\n", func, idx, ops->flags);
  st30p_rx_idx++;

  if (!ctx->block_get) rx_st30p_notify_frame_available(ctx);

  mt_stat_register(impl, rx_st30p_stat, ctx, ctx->ops_name);

  return ctx;
}

st30p_rx_handle st30p_rx_create(mtl_handle mt, struct st30p_rx_ops* ops) {
  return st30p_rx_create_media(mt, ops, NULL);
}

struct st_rx_media* st30p_rx_media(void* pipe) {
  return &((struct st30p_rx_ctx*)pipe)->media;
}

struct st_rx_media_frame* st30p_rx_media_frame(void* pipe_frame) {
  struct st30p_rx_frame* framebuff = ((struct st30_frame*)pipe_frame)->priv;
  return &framebuff->media;
}

size_t st30p_rx_frame_size(st30p_rx_handle handle) {
  struct st30p_rx_ctx* ctx = handle;
  size_t ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, 0);

  ret = ctx->ops.framebuff_size;
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_rx_get_queue_meta(st30p_rx_handle handle, struct st_queue_meta* meta) {
  struct st30p_rx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  ret = st30_rx_get_queue_meta(ctx->transport, meta);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_rx_get_session_stats(st30p_rx_handle handle, struct st30_rx_user_stats* stats) {
  struct st30p_rx_ctx* ctx = handle;
  int ret;

  if (!handle || !stats) {
    err("%s, invalid handle %p or stats %p\n", __func__, handle, stats);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  ret = st30_rx_get_session_stats(ctx->transport, stats);
  if (ret < 0) goto out;
  /* Overlay pipeline-tracked frame-level counters; transport never sets these. */
  stats->common.stat_frames_received =
      atomic_load_explicit(&ctx->stat_frames_received, memory_order_relaxed);
  stats->common.stat_frames_dropped =
      atomic_load_explicit(&ctx->stat_frames_dropped, memory_order_relaxed);
  stats->common.stat_frames_corrupted =
      atomic_load_explicit(&ctx->stat_frames_corrupted, memory_order_relaxed);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_rx_reset_session_stats(st30p_rx_handle handle) {
  struct st30p_rx_ctx* ctx = handle;
  int ret;

  if (!handle) {
    err("%s, invalid handle %p\n", __func__, handle);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  atomic_store_explicit(&ctx->stat_frames_received, 0, memory_order_relaxed);
  atomic_store_explicit(&ctx->stat_frames_dropped, 0, memory_order_relaxed);
  atomic_store_explicit(&ctx->stat_frames_corrupted, 0, memory_order_relaxed);
  ret = st30_rx_reset_session_stats(ctx->transport);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_rx_update_source(st30p_rx_handle handle, struct st_rx_source_info* src) {
  struct st30p_rx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  ret = st30_rx_update_source(ctx->transport, src);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_rx_wake_block(st30p_rx_handle handle) {
  struct st30p_rx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  if (ctx->block_get) rx_st30p_block_wake(ctx);

  MT_HANDLE_RELEASE(ctx);
  return 0;
}

int st30p_rx_set_block_timeout(st30p_rx_handle handle, uint64_t timedwait_ns) {
  struct st30p_rx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  atomic_store_explicit(&ctx->block_timeout_ns, timedwait_ns, memory_order_relaxed);
  MT_HANDLE_RELEASE(ctx);
  return 0;
}