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

static void rx_st30p_notify_frame_available(struct st30p_rx_ctx* ctx) {
  if (ctx->ops.notify_frame_available) { /* notify app */
    ctx->ops.notify_frame_available(ctx->ops.priv);
  }

  st_frame_waiter_notify(&ctx->waiter);
}

/* The pool with the types of this pipeline: the state of another one does not compile. */
static inline void rx_st30p_set_stat(struct st30p_rx_frame* framebuff,
                                     enum st30p_rx_frame_status stat) {
  st_frame_slot_set(&framebuff->slot, stat);
}

static inline struct st30p_rx_frame* rx_st30p_next_available(
    struct st30p_rx_ctx* ctx, uint16_t idx_start, enum st30p_rx_frame_status desired) {
  return st_frame_pool_find(&ctx->pool, idx_start, desired);
}

static inline struct st30p_rx_frame* rx_st30p_claim_wait(
    struct st30p_rx_ctx* ctx, enum st30p_rx_frame_status desired,
    enum st30p_rx_frame_status claimed, enum st_frame_wait_end end) {
  return st_frame_pool_claim_wait(&ctx->pool, &ctx->waiter, &ctx->lc_destroying,
                                  &ctx->framebuff_consumer_idx, desired, claimed, end);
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
    return -EBUSY;
  }

  struct st30_frame* frame = &framebuff->frame;
  frame->addr = addr;
  /* whole frame, like st20p: an incomplete frame's gaps read as silence */
  frame->data_size = ctx->ops.framebuff_size;
  frame->tfmt = meta->tfmt;
  frame->timestamp = meta->timestamp;
  frame->receive_timestamp = meta->timestamp_first_pkt;
  frame->rtp_timestamp = meta->rtp_timestamp;
  frame->status = meta->status;
  rx_st30p_set_stat(framebuff, ST30P_RX_FRAME_READY);
  /* point to next */
  ctx->framebuff_producer_idx = st_frame_pool_next_idx(&ctx->pool, framebuff->slot.idx);

  dbg("%s(%d), frame %u(%p) succ\n", __func__, ctx->idx, framebuff->slot.idx,
      frame->addr);
  /* notify app to a ready frame */
  rx_st30p_notify_frame_available(ctx);

  MT_USDT_ST30P_RX_FRAME_AVAILABLE(ctx->idx, framebuff->slot.idx, frame->addr,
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
  ctx->frames_per_sec = transport->impl->frames_per_sec;

  return 0;
}

static int rx_st30p_uinit_fbs(struct st30p_rx_ctx* ctx) {
  if (ctx->framebuffs) {
    st_frame_pool_uinit(&ctx->pool);
    mt_rte_free(ctx->framebuffs);
    ctx->framebuffs = NULL;
  }

  return 0;
}

static int rx_st30p_init_fbs(struct st30p_rx_ctx* ctx, struct st30p_rx_ops* ops) {
  int idx = ctx->idx;
  int soc_id = ctx->socket_id;
  struct st30p_rx_frame* frames;

  frames = mt_rte_zmalloc_socket(sizeof(*frames) * ops->framebuff_cnt, soc_id);
  if (!frames) {
    err("%s(%d), frames malloc fail\n", __func__, idx);
    return -ENOMEM;
  }
  ctx->framebuffs = frames;
  st_frame_pool_init(&ctx->pool, frames, sizeof(*frames), ops->framebuff_cnt);

  for (uint16_t i = 0; i < ctx->pool.cnt; i++) {
    struct st30p_rx_frame* framebuff = &frames[i];
    struct st30_frame* frame = &framebuff->frame;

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
  producer_stat = framebuff[producer_idx].slot.stat;
  consumer_stat = framebuff[consumer_idx].slot.stat;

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

  framebuff = rx_st30p_claim_wait(ctx, ST30P_RX_FRAME_READY, ST30P_RX_FRAME_IN_USER,
                                  ST_FRAME_WAIT_END_CLAIM_AGAIN);
  /* not any converted frame */
  if (!framebuff) {
    goto out;
  }
  /* point to next (best-effort hint; the CAS above is the real guard) */
  ctx->framebuff_consumer_idx = st_frame_pool_next_idx(&ctx->pool, framebuff->slot.idx);

  frame = &framebuff->frame;
  ctx->stat_get_frame_succ++;
  atomic_fetch_add_explicit(&ctx->stat_frames_received, 1, memory_order_relaxed);
  if (frame->status == ST_FRAME_STATUS_CORRUPTED)
    atomic_fetch_add_explicit(&ctx->stat_frames_corrupted, 1, memory_order_relaxed);
  MT_USDT_ST30P_RX_FRAME_GET(idx, framebuff->slot.idx, frame->addr);
  dbg("%s(%d), frame %u(%p) succ\n", __func__, idx, framebuff->slot.idx, frame->addr);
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
  uint16_t consumer_idx = framebuff->slot.idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  if (ST30P_RX_FRAME_IN_USER != st_frame_slot_get(&framebuff->slot)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, consumer_idx,
        (int)st_frame_slot_get(&framebuff->slot));
    ret = -EIO;
    goto out;
  }

  /* free the frame */
  st30_rx_put_framebuff(ctx->transport, frame->addr);
  rx_st30p_set_stat(framebuff, ST30P_RX_FRAME_FREE);
  ctx->stat_put_frame++;

  MT_USDT_ST30P_RX_FRAME_PUT(idx, framebuff->slot.idx, frame->addr);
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
  uint16_t consumer_idx = framebuff->slot.idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  if (ST30P_RX_FRAME_IN_USER != st_frame_slot_get(&framebuff->slot)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, consumer_idx,
        (int)st_frame_slot_get(&framebuff->slot));
    ret = -EIO;
    goto out;
  }

  /* free the frame without processing */
  st30_rx_put_framebuff(ctx->transport, frame->addr);
  rx_st30p_set_stat(framebuff, ST30P_RX_FRAME_FREE);
  dbg("%s(%d), frame %u aborted\n", __func__, idx, consumer_idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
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
  st_frame_waiter_wake_destroy(&ctx->waiter);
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

  st_frame_waiter_uinit(&ctx->waiter);
  notice("%s(%d), succ\n", __func__, ctx->idx);
  mt_rte_free(ctx);

  return 0;
}

st30p_rx_handle st30p_rx_create(mtl_handle mt, struct st30p_rx_ops* ops) {
  static int st30p_rx_idx;
  struct mtl_main_impl* impl = mt;
  struct st30p_rx_ctx* ctx;
  int ret;
  int idx = st30p_rx_idx;

  /* validate the input parameters */
  if (!mt || !ops) {
    err("%s(%d), NULL input parameters \n", __func__, idx);
    return NULL;
  }

  notice("%s, start for %s\n", __func__, mt_string_safe(ops->name));

  if (impl->type != MT_HANDLE_MAIN) {
    err("%s, invalid type %d\n", __func__, impl->type);
    return NULL;
  }

  enum mtl_port port = mt_port_by_name(impl, ops->port.port[MTL_SESSION_PORT_P]);
  if (port >= MTL_PORT_MAX) return NULL;
  int socket = mt_socket_id(impl, port);

  if (ops->flags & ST30P_RX_FLAG_FORCE_NUMA) {
    socket = ops->socket_id;
    info("%s, ST30P_RX_FLAG_FORCE_NUMA to socket %d\n", __func__, socket);
  }

  ctx = mt_rte_zmalloc_socket(sizeof(*ctx), socket);
  if (!ctx) {
    err("%s, ctx malloc fail on socket %d\n", __func__, socket);
    return NULL;
  }

  ctx->idx = idx;
  ctx->socket_id = socket;
  ctx->ready = false;
  ctx->impl = impl;
  ctx->type = MT_ST30_HANDLE_PIPELINE_RX;
  ctx->usdt_dump_fd = -1;

  st_frame_waiter_init(&ctx->waiter, ops->flags & ST30P_RX_FLAG_BLOCK_GET,
                       ST_FRAME_WAKE_KEPT);

  /* copy ops */
  if (ops->name) {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "%s", ops->name);
  } else {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "ST30P_RX_%d", idx);
  }
  ctx->ops = *ops;

  /* init fbs */
  ret = rx_st30p_init_fbs(ctx, ops);
  if (ret < 0) {
    err("%s(%d), init fbs fail %d\n", __func__, idx, ret);
    st30p_rx_free(ctx);
    return NULL;
  }

  /* crete transport handle */
  ret = rx_st30p_create_transport(impl, ctx, ops);
  if (ret < 0) {
    err("%s(%d), create transport fail\n", __func__, idx);
    st30p_rx_free(ctx);
    return NULL;
  }

  /* all ready now */
  ctx->ready = true;
  notice("%s(%d), flags 0x%x\n", __func__, idx, ops->flags);
  st30p_rx_idx++;

  if (!ctx->waiter.block) rx_st30p_notify_frame_available(ctx);

  mt_stat_register(impl, rx_st30p_stat, ctx, ctx->ops_name);

  return ctx;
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

  if (ctx->waiter.block) st_frame_waiter_wake_block(&ctx->waiter);

  MT_HANDLE_RELEASE(ctx);
  return 0;
}

int st30p_rx_set_block_timeout(st30p_rx_handle handle, uint64_t timedwait_ns) {
  struct st30p_rx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_RX, -EIO);

  ctx->waiter.timeout_ns = timedwait_ns;
  MT_HANDLE_RELEASE(ctx);
  return 0;
}