/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2024 Intel Corporation
 */

#include "st30_pipeline_tx.h"

#include "../../mt_handle_guard.h"
#include "../../mt_log.h"
#include "../../mt_stat.h"

static const char* st30p_tx_frame_stat_name[ST30P_TX_FRAME_STATUS_MAX] = {
    "free", "in_user", "ready", "dropped", "in_transmitting",
};

static const char* st30p_tx_frame_stat_name_short[ST30P_TX_FRAME_STATUS_MAX] = {
    "F", "U", "R", "D", "T"};

static const char* tx_st30p_stat_name(enum st30p_tx_frame_status stat) {
  return st30p_tx_frame_stat_name[stat];
}

static void tx_st30p_notify_frame_available(struct st30p_tx_ctx* ctx) {
  if (ctx->ops.notify_frame_available) { /* notify app */
    ctx->ops.notify_frame_available(ctx->ops.priv);
  }

  st_frame_waiter_notify(&ctx->waiter);
}

/* The pool with the types of this pipeline: the state of another one does not compile. */
static inline void tx_st30p_set_stat(struct st30p_tx_frame* framebuff,
                                     enum st30p_tx_frame_status stat) {
  st_frame_slot_set(&framebuff->slot, stat);
}

static inline bool tx_st30p_claim(struct st30p_tx_frame* framebuff,
                                  enum st30p_tx_frame_status desired,
                                  enum st30p_tx_frame_status claimed) {
  return st_frame_slot_claim(&framebuff->slot, desired, claimed);
}

static inline struct st30p_tx_frame* tx_st30p_next_available(
    struct st30p_tx_ctx* ctx, enum st30p_tx_frame_status desired) {
  return st_frame_pool_find(&ctx->pool, 0, desired);
}

static inline struct st30p_tx_frame* tx_st30p_oldest_available(
    struct st30p_tx_ctx* ctx, enum st30p_tx_frame_status desired) {
  return st_frame_pool_find_oldest(&ctx->pool, desired);
}

static inline struct st30p_tx_frame* tx_st30p_claim_wait(
    struct st30p_tx_ctx* ctx, enum st30p_tx_frame_status desired,
    enum st30p_tx_frame_status claimed, enum st_frame_wait_end end) {
  return st_frame_pool_claim_wait(&ctx->pool, &ctx->waiter, &ctx->lc_destroying, NULL,
                                  desired, claimed, end);
}

/* Check if the oldest READY frame has missed its transmission window.
 * Drops the frame (READY -> DROPPED -> FREE) if cur_tai > frame_tai + frame_period.
 * Only next_frame takes READY frames, so the drop needs no CAS. True if the frame was
 * dropped (caller should retry). */
static bool tx_st30p_if_frame_late(struct st30p_tx_ctx* ctx,
                                   struct st30p_tx_frame* framebuff) {
  struct st30_frame* frame = &framebuff->frame;
  uint32_t rtp_ts;

  /* prerequisite: both flags must be set */
  if (!(ctx->ops.flags & ST30P_TX_FLAG_DROP_WHEN_LATE) ||
      !(ctx->ops.flags & ST30P_TX_FLAG_USER_PACING))
    return false;

  /* only TAI timestamps can be compared against PTP wall time */
  if (frame->tfmt != ST10_TIMESTAMP_FMT_TAI) return false;

  uint64_t frame_tai = frame->timestamp;
  uint64_t cur_tai = mt_get_ptp_time(ctx->impl, MTL_PORT_P);
  uint64_t frame_period_ns = (uint64_t)NS_PER_S / ctx->frames_per_sec;

  if (cur_tai < frame_tai + frame_period_ns)
    return false; /* within acceptable TX window */

  dbg("%s(%d), frame %u late by %" PRId64 "ns (> period %" PRIu64 "ns)\n", __func__,
      ctx->idx, framebuff->slot.idx, (int64_t)(cur_tai - frame_tai), frame_period_ns);

  ctx->stat_drop_frame++;
  /* relaxed atomic: written from both tasklet (late drop) and user thread
   * (put_frame_abort), and read from any thread via st30p_tx_get_session_stats(). */
  atomic_fetch_add_explicit(&ctx->stat_frames_dropped, 1, memory_order_relaxed);
  rtp_ts = frame->rtp_timestamp;
  tx_st30p_set_stat(framebuff, ST30P_TX_FRAME_DROPPED);

  dbg("%s(%d), frame %u drop late by %" PRIu64 "ns (> period %" PRIu64 "ns), cur %" PRIu64
      " frame %" PRIu64 "\n",
      __func__, ctx->idx, framebuff->slot.seq_number, cur_tai - frame_tai,
      frame_period_ns, cur_tai, frame_tai);

  if (ctx->ops.notify_frame_done && !framebuff->frame_done_cb_called) {
    frame->status = ST_FRAME_STATUS_DROPPED;
    ctx->ops.notify_frame_done(ctx->ops.priv, frame);
    framebuff->frame_done_cb_called = true;
  }

  if (ctx->ops.notify_frame_late) ctx->ops.notify_frame_late(ctx->ops.priv, 0);
  MT_USDT_ST30P_TX_FRAME_DROP(ctx->idx, framebuff->slot.idx, rtp_ts);

  tx_st30p_set_stat(framebuff, ST30P_TX_FRAME_FREE);

  tx_st30p_notify_frame_available(ctx);

  return true; /* frame was dropped, caller should retry */
}

static int tx_st30p_next_frame(void* priv, uint16_t* next_frame_idx,
                               struct st30_tx_frame_meta* meta) {
  struct st30p_tx_ctx* ctx = priv;
  struct st30p_tx_frame* framebuff;
  struct st30_frame* frame;
  int drop_cnt = 0;
  MTL_MAY_UNUSED(meta);

  if (!ctx->ready) return -EBUSY; /* not ready */

  do {
    framebuff = tx_st30p_oldest_available(ctx, ST30P_TX_FRAME_READY);
    if (!framebuff) break; /* no ready frame available */
    if (drop_cnt >= ST_TX_ST30P_DROP_MAX_BATCH) {
      info("%s(%d), max drop batch %d reached, stopping\n", __func__, ctx->idx, drop_cnt);
      framebuff = NULL;
      break;
    }
    drop_cnt++;
  } while (tx_st30p_if_frame_late(ctx, framebuff));

  /* not any ready frame */
  if (!framebuff) {
    /* When drop-when-late is active, ensure the app knows about free slots so it
     * can refill the pipeline promptly after drops freed frames. */
    if (ctx->ops.flags & ST30P_TX_FLAG_DROP_WHEN_LATE) {
      if (tx_st30p_next_available(ctx, ST30P_TX_FRAME_FREE))
        tx_st30p_notify_frame_available(ctx);
    }
    return -EBUSY;
  }

  /* Atomically claim READY -> IN_TRANSMITTING.  A concurrent transport thread
   * may have already taken this slot between the scan and now; on a lost
   * race return -EBUSY and let the caller (transport loop) retry. */
  if (!tx_st30p_claim(framebuff, ST30P_TX_FRAME_READY, ST30P_TX_FRAME_IN_TRANSMITTING)) {
    return -EBUSY;
  }
  *next_frame_idx = framebuff->slot.idx;

  if (ctx->ops.flags & (ST30P_TX_FLAG_USER_PACING)) {
    frame = &framebuff->frame;
    meta->tfmt = frame->tfmt;
    meta->timestamp = frame->timestamp;
  }

  dbg("%s(%d), frame %u succ\n", __func__, ctx->idx, framebuff->slot.idx);
  MT_USDT_ST30P_TX_FRAME_NEXT(ctx->idx, framebuff->slot.idx);

  return 0;
}

static int tx_st30p_frame_done(void* priv, uint16_t frame_idx,
                               struct st30_tx_frame_meta* meta) {
  struct st30p_tx_ctx* ctx = priv;
  int ret;
  struct st30p_tx_frame* framebuff = &ctx->framebuffs[frame_idx];

  struct st30_frame* frame = &framebuff->frame;
  frame->tfmt = meta->tfmt;
  frame->timestamp = meta->timestamp;
  frame->epoch = meta->epoch;
  frame->rtp_timestamp = meta->rtp_timestamp;

  bool notify = ctx->ops.notify_frame_done && !framebuff->frame_done_cb_called;
  if (notify) {
    /* Before FREE: a get_frame() of the freed slot resets it for the next frame. */
    framebuff->frame_done_cb_called = true;
    frame->status = ST_FRAME_STATUS_COMPLETE;
  }

  if (ST30P_TX_FRAME_IN_TRANSMITTING == st_frame_slot_get(&framebuff->slot)) {
    ret = 0;
    tx_st30p_set_stat(framebuff, ST30P_TX_FRAME_FREE);
    dbg("%s(%d), done_idx %u\n", __func__, ctx->idx, frame_idx);
  } else {
    ret = -EIO;
    err("%s(%d), err status %d for frame %u\n", __func__, ctx->idx,
        (int)st_frame_slot_get(&framebuff->slot), frame_idx);
  }

  if (notify) ctx->ops.notify_frame_done(ctx->ops.priv, frame);
  if (ret == 0)
    atomic_fetch_add_explicit(&ctx->stat_frames_sent, 1, memory_order_relaxed);

  /* notify app can get frame */
  tx_st30p_notify_frame_available(ctx);

  MT_USDT_ST30P_TX_FRAME_DONE(ctx->idx, frame_idx, frame->rtp_timestamp);
  return ret;
}

static int tx_st30p_notify_frame_late(void* priv, uint64_t epoch_skipped) {
  struct st30p_tx_ctx* ctx = priv;

  return ctx->ops.notify_frame_late(ctx->ops.priv, epoch_skipped);
}

static int tx_st30p_create_transport(struct mtl_main_impl* impl, struct st30p_tx_ctx* ctx,
                                     struct st30p_tx_ops* ops) {
  int idx = ctx->idx;
  struct st30_tx_ops ops_tx;
  st30_tx_handle transport;

  memset(&ops_tx, 0, sizeof(ops_tx));
  ops_tx.name = ops->name;
  ops_tx.priv = ctx;
  ops_tx.num_port = RTE_MIN(ops->port.num_port, MTL_SESSION_PORT_MAX);
  ops_tx.payload_type = ops->port.payload_type;
  ops_tx.ssrc = ops->port.ssrc;
  for (int i = 0; i < ops_tx.num_port; i++) {
    memcpy(ops_tx.dip_addr[i], ops->port.dip_addr[i], MTL_IP_ADDR_LEN);
    snprintf(ops_tx.port[i], MTL_PORT_MAX_LEN, "%s", ops->port.port[i]);
    ops_tx.udp_src_port[i] = ops->port.udp_src_port[i];
    ops_tx.udp_port[i] = ops->port.udp_port[i];
  }
  if (ops->flags & ST30P_TX_FLAG_USER_P_MAC) {
    memcpy(&ops_tx.tx_dst_mac[MTL_SESSION_PORT_P][0],
           &ops->tx_dst_mac[MTL_SESSION_PORT_P][0], MTL_MAC_ADDR_LEN);
    ops_tx.flags |= ST30_TX_FLAG_USER_P_MAC;
  }
  if (ops->flags & ST30P_TX_FLAG_USER_R_MAC) {
    memcpy(&ops_tx.tx_dst_mac[MTL_SESSION_PORT_R][0],
           &ops->tx_dst_mac[MTL_SESSION_PORT_R][0], MTL_MAC_ADDR_LEN);
    ops_tx.flags |= ST30_TX_FLAG_USER_R_MAC;
  }
  if (ops->flags & ST30P_TX_FLAG_DEDICATE_QUEUE)
    ops_tx.flags |= ST30_TX_FLAG_DEDICATE_QUEUE;
  if (ops->flags & ST30P_TX_FLAG_FORCE_NUMA) {
    ops_tx.socket_id = ops->socket_id;
    ops_tx.flags |= ST30_TX_FLAG_FORCE_NUMA;
  }
  if (ops->flags & ST30P_TX_FLAG_USER_PACING) ops_tx.flags |= ST30_TX_FLAG_USER_PACING;
  if (ops->notify_frame_late) ops_tx.notify_frame_late = tx_st30p_notify_frame_late;
  ops_tx.pacing_way = ops->pacing_way;
  ops_tx.rtp_timestamp_delta_us = ops->rtp_timestamp_delta_us;

  ops_tx.fmt = ops->fmt;
  ops_tx.channel = ops->channel;
  ops_tx.sampling = ops->sampling;
  ops_tx.ptime = ops->ptime;
  ops_tx.framebuff_cnt = ops->framebuff_cnt;
  ops_tx.framebuff_size = ops->framebuff_size;
  ops_tx.type = ST30_TYPE_FRAME_LEVEL;
  ops_tx.get_next_frame = tx_st30p_next_frame;
  ops_tx.notify_frame_done = tx_st30p_frame_done;
  ops_tx.rl_accuracy_ns = ops->rl_accuracy_ns;
  ops_tx.rl_offset_ns = ops->rl_offset_ns;
  ops_tx.fifo_size = ops->fifo_size;

  transport = st30_tx_create(impl, &ops_tx);
  if (!transport) {
    err("%s(%d), transport create fail\n", __func__, idx);
    return -EIO;
  }
  ctx->transport = transport;
  ctx->frames_per_sec = transport->impl->frames_per_sec;

  struct st30p_tx_frame* frames = ctx->framebuffs;
  for (uint16_t i = 0; i < ctx->pool.cnt; i++) {
    struct st30_frame* frame = &frames[i].frame;

    frame->addr = st30_tx_get_framebuffer(transport, i);
    dbg("%s(%d), fb %p\n", __func__, idx, frame->addr);
  }

  return 0;
}

static int tx_st30p_uinit_fbs(struct st30p_tx_ctx* ctx) {
  if (ctx->framebuffs) {
    for (uint16_t i = 0; i < ctx->pool.cnt; i++) {
      if (ctx->framebuffs[i].slot.stat != ST30P_TX_FRAME_FREE) {
        warn("%s(%d), frame %u are still in %s\n", __func__, ctx->idx, i,
             tx_st30p_stat_name(ctx->framebuffs[i].slot.stat));
      }
    }
    st_frame_pool_uinit(&ctx->pool);
    mt_rte_free(ctx->framebuffs);
    ctx->framebuffs = NULL;
  }

  return 0;
}

static int tx_st30p_init_fbs(struct st30p_tx_ctx* ctx, struct st30p_tx_ops* ops) {
  int idx = ctx->idx;
  int soc_id = ctx->socket_id;
  struct st30p_tx_frame* frames;

  frames = mt_rte_zmalloc_socket(sizeof(*frames) * ops->framebuff_cnt, soc_id);
  if (!frames) {
    err("%s(%d), frames malloc fail\n", __func__, idx);
    return -ENOMEM;
  }
  ctx->framebuffs = frames;
  st_frame_pool_init(&ctx->pool, frames, sizeof(*frames), ops->framebuff_cnt);

  for (uint16_t i = 0; i < ctx->pool.cnt; i++) {
    struct st30p_tx_frame* framebuff = &frames[i];
    struct st30_frame* frame = &framebuff->frame;

    /* addr will be resolved later in tx_st30p_create_transport */
    frame->priv = framebuff;
    frame->fmt = ops->fmt;
    frame->channel = ops->channel;
    frame->sampling = ops->sampling;
    frame->ptime = ops->ptime;
    /* same to framebuffer size */
    frame->buffer_size = frame->data_size = ops->framebuff_size;
    dbg("%s(%d), init fb %u\n", __func__, idx, i);
  }

  return 0;
}

static int tx_st30p_stat(void* priv) {
  struct st30p_tx_ctx* ctx = priv;

  if (!ctx->ready) return -EBUSY; /* not ready */

  char status_str[256];
  st_frame_pool_stat_str(&ctx->pool, st30p_tx_frame_stat_name_short,
                         ST30P_TX_FRAME_STATUS_MAX, status_str, sizeof(status_str));
  dbg("TX_st30p(%d,%s), framebuffer queue: %s\n", ctx->idx, ctx->ops_name, status_str);

  notice("TX_st30p(%d), frame get try %d succ %d, put %d, drop %d\n", ctx->idx,
         ctx->stat_get_frame_try, ctx->stat_get_frame_succ, ctx->stat_put_frame,
         ctx->stat_drop_frame);
  ctx->stat_get_frame_try = 0;
  ctx->stat_get_frame_succ = 0;
  ctx->stat_put_frame = 0;
  ctx->stat_drop_frame = 0;

  return 0;
}

static int tx_st30p_usdt_dump_close(struct st30p_tx_ctx* ctx) {
  int idx = ctx->idx;

  if (ctx->usdt_dump_fd >= 0) {
    info("%s(%d), close fd %d, dumped frames %d\n", __func__, idx, ctx->usdt_dump_fd,
         ctx->usdt_dumped_frames);
    close(ctx->usdt_dump_fd);
    ctx->usdt_dump_fd = -1;
  }
  return 0;
}

static int tx_st30p_usdt_dump_frame(struct st30p_tx_ctx* ctx, struct st30_frame* frame) {
  int idx = ctx->idx;
  int ret;

  if (ctx->usdt_dump_fd < 0) {
    struct st30p_tx_ops* ops = &ctx->ops;
    snprintf(ctx->usdt_dump_path, sizeof(ctx->usdt_dump_path),
             "imtl_usdt_st30ptx_s%d_%d_%d_c%u_XXXXXX.pcm", idx,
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
      MT_USDT_ST30P_TX_FRAME_DUMP(idx, ctx->usdt_dump_path, ctx->usdt_dumped_frames);
    }
  }

  return 0;
}

static void tx_st30p_framebuffs_flush(struct st30p_tx_ctx* ctx) {
  /* wait all frame are in free or in transmitting(flushed by transport) */
  for (uint16_t i = 0; i < ctx->pool.cnt; i++) {
    struct st30p_tx_frame* framebuff = &ctx->framebuffs[i];
    int retry = 0;

    while (1) {
      if (framebuff->slot.stat == ST30P_TX_FRAME_FREE) break;
      if (framebuff->slot.stat == ST30P_TX_FRAME_IN_TRANSMITTING) {
        /* make sure transport to finish the transmit */
        /* WA to use sleep here, todo: add a transport API to query the stat */
        mt_sleep_ms(50);
        break;
      }

      dbg("%s(%d), frame %u are still in %s, retry %d\n", __func__, ctx->idx, i,
          tx_st30p_stat_name(framebuff->slot.stat), retry);
      retry++;
      if (retry > 100) {
        info("%s(%d), frame %u are still in %s, retry %d\n", __func__, ctx->idx, i,
             tx_st30p_stat_name(framebuff->slot.stat), retry);
        break;
      }
      mt_sleep_ms(10);
    }
  }
  /* Workaround: When tx_st30p_frame_done is called and subsequently framebuff->slot.stat
   * is set to ST30P_TX_FRAME_FREE, data from the framebuffer can still be in transport,
   * already packetized and copied into rte_mbuf, waiting to be sent.
   * TODO: add synchronization mechanism to ensure all data is sent before freeing the
   * session.
   */
  mt_sleep_ms(50);
}

struct st30_frame* st30p_tx_get_frame(st30p_tx_handle handle) {
  struct st30p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st30p_tx_frame* framebuff;
  struct st30_frame* frame = NULL;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, NULL);

  if (!ctx->ready) goto out; /* not ready */

  ctx->stat_get_frame_try++;

  framebuff = tx_st30p_claim_wait(ctx, ST30P_TX_FRAME_FREE, ST30P_TX_FRAME_IN_USER,
                                  ST_FRAME_WAIT_END_GIVE_BACK);
  /* not any free frame */
  if (!framebuff) {
    goto out;
  }

  framebuff->frame_done_cb_called = false;
  st_frame_pool_number(&ctx->pool, &framebuff->slot);

  frame = &framebuff->frame;
  ctx->stat_get_frame_succ++;
  MT_USDT_ST30P_TX_FRAME_GET(idx, framebuff->slot.idx, frame->addr);
  dbg("%s(%d), frame %u(%p) succ\n", __func__, idx, framebuff->slot.idx, frame->addr);
  /* check if dump USDT enabled */
  if (MT_USDT_ST30P_TX_FRAME_DUMP_ENABLED()) {
    tx_st30p_usdt_dump_frame(ctx, frame);
  } else {
    tx_st30p_usdt_dump_close(ctx);
  }
out:
  MT_HANDLE_RELEASE(ctx);
  return frame;
}

int st30p_tx_put_frame(st30p_tx_handle handle, struct st30_frame* frame) {
  struct st30p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st30p_tx_frame* framebuff = frame->priv;
  uint16_t producer_idx = framebuff->slot.idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, -EIO);

  if (ST30P_TX_FRAME_IN_USER != st_frame_slot_get(&framebuff->slot)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, producer_idx,
        (int)st_frame_slot_get(&framebuff->slot));
    ret = -EIO;
    goto out;
  }

  tx_st30p_set_stat(framebuff, ST30P_TX_FRAME_READY);
  ctx->stat_put_frame++;
  MT_USDT_ST30P_TX_FRAME_PUT(idx, framebuff->slot.idx, frame->addr);
  dbg("%s(%d), frame %u(%p) succ\n", __func__, idx, producer_idx, frame->addr);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_tx_put_frame_abort(st30p_tx_handle handle, struct st30_frame* frame) {
  struct st30p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st30p_tx_frame* framebuff = frame->priv;
  uint16_t producer_idx = framebuff->slot.idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, -EIO);

  if (ST30P_TX_FRAME_IN_USER != st_frame_slot_get(&framebuff->slot)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, producer_idx,
        (int)st_frame_slot_get(&framebuff->slot));
    ret = -EIO;
    goto out;
  }

  tx_st30p_set_stat(framebuff, ST30P_TX_FRAME_FREE);
  ctx->stat_drop_frame++;
  atomic_fetch_add_explicit(&ctx->stat_frames_dropped, 1, memory_order_relaxed);
  tx_st30p_notify_frame_available(ctx);
  dbg("%s(%d), frame %u aborted\n", __func__, idx, producer_idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_tx_free(st30p_tx_handle handle) {
  struct st30p_tx_ctx* ctx = handle;
  struct mtl_main_impl* impl = ctx->impl;

  int _gd = mt_handle_begin_destroy(&ctx->lc_destroying, &ctx->type,
                                    MT_ST30_HANDLE_PIPELINE_TX);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s(%d), invalid type %d\n", __func__, ctx->idx, ctx->type);
    return _gd;
  }
  st_frame_waiter_wake_destroy(&ctx->waiter);
  mt_handle_drain(&ctx->lc_refcnt);

  notice("%s(%d), start\n", __func__, ctx->idx);

  if (ctx->framebuffs && mt_started(impl)) {
    tx_st30p_framebuffs_flush(ctx);
  }

  if (ctx->ready) {
    mt_stat_unregister(impl, tx_st30p_stat, ctx);
  }

  if (ctx->transport) {
    st30_tx_free(ctx->transport);
    ctx->transport = NULL;
  }
  tx_st30p_uinit_fbs(ctx);

  tx_st30p_usdt_dump_close(ctx);

  st_frame_waiter_uinit(&ctx->waiter);
  notice("%s(%d), succ\n", __func__, ctx->idx);
  mt_rte_free(ctx);

  return 0;
}

st30p_tx_handle st30p_tx_create(mtl_handle mt, struct st30p_tx_ops* ops) {
  static int st30p_tx_idx;
  struct mtl_main_impl* impl = mt;
  struct st30p_tx_ctx* ctx;
  int ret;
  int idx = st30p_tx_idx;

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

  if (ops->flags & ST30P_TX_FLAG_FORCE_NUMA) {
    socket = ops->socket_id;
    info("%s, ST30P_TX_FLAG_FORCE_NUMA to socket %d\n", __func__, socket);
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
  ctx->type = MT_ST30_HANDLE_PIPELINE_TX;
  ctx->usdt_dump_fd = -1;

  st_frame_waiter_init(&ctx->waiter, ops->flags & ST30P_TX_FLAG_BLOCK_GET,
                       ST_FRAME_WAKE_WAITING_ONLY);

  /* copy ops */
  if (ops->name) {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "%s", ops->name);
  } else {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "ST30P_TX_%d", idx);
  }
  ctx->ops = *ops;

  /* init fbs */
  ret = tx_st30p_init_fbs(ctx, ops);
  if (ret < 0) {
    err("%s(%d), init fbs fail %d\n", __func__, idx, ret);
    st30p_tx_free(ctx);
    return NULL;
  }

  /* crete transport handle */
  ret = tx_st30p_create_transport(impl, ctx, ops);
  if (ret < 0) {
    err("%s(%d), create transport fail\n", __func__, idx);
    st30p_tx_free(ctx);
    return NULL;
  }

  /* all ready now */
  ctx->ready = true;
  notice("%s(%d), flags 0x%x\n", __func__, idx, ops->flags);
  st30p_tx_idx++;

  /* notify app can get frame */
  if (!ctx->waiter.block) tx_st30p_notify_frame_available(ctx);

  mt_stat_register(impl, tx_st30p_stat, ctx, ctx->ops_name);

  return ctx;
}

int st30p_tx_update_destination(st30p_tx_handle handle, struct st_tx_dest_info* dst) {
  struct st30p_tx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, -EIO);

  ret = st30_tx_update_destination(ctx->transport, dst);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_tx_wake_block(st30p_tx_handle handle) {
  struct st30p_tx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, -EIO);

  if (ctx->waiter.block) st_frame_waiter_wake_block(&ctx->waiter);

  MT_HANDLE_RELEASE(ctx);
  return 0;
}

int st30p_tx_set_block_timeout(st30p_tx_handle handle, uint64_t timedwait_ns) {
  struct st30p_tx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, -EIO);

  ctx->waiter.timeout_ns = timedwait_ns;
  MT_HANDLE_RELEASE(ctx);
  return 0;
}

size_t st30p_tx_frame_size(st30p_tx_handle handle) {
  struct st30p_tx_ctx* ctx = handle;
  size_t ret;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, 0);

  ret = ctx->ops.framebuff_size;
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

void* st30p_tx_get_fb_addr(st30p_tx_handle handle, uint16_t idx) {
  struct st30p_tx_ctx* ctx = handle;
  int cidx = ctx->idx;
  void* ret_addr = NULL;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, NULL);

  if (idx >= ctx->pool.cnt) {
    err("%s, invalid idx %d, should be in range [0, %u]\n", __func__, cidx,
        ctx->pool.cnt);
    goto out;
  }

  ret_addr = ctx->framebuffs[idx].frame.addr;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret_addr;
}

int st30p_tx_get_session_stats(st30p_tx_handle handle, struct st30_tx_user_stats* stats) {
  struct st30p_tx_ctx* ctx;
  int ret;

  if (!handle || !stats) {
    err("%s, invalid handle %p or stats %p\n", __func__, handle, stats);
    return -EINVAL;
  }

  ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, -EINVAL);

  char status_str[256];
  st_frame_pool_stat_str(&ctx->pool, st30p_tx_frame_stat_name_short,
                         ST30P_TX_FRAME_STATUS_MAX, status_str, sizeof(status_str));
  dbg("TX_st30p(%d,%s), framebuffer queue: %s\n", ctx->idx, ctx->ops_name, status_str);

  ret = st30_tx_get_session_stats(ctx->transport, stats);
  if (ret < 0) goto out;
  /* Overlay pipeline-tracked frame-level counters; transport never sets these. */
  stats->common.stat_frames_sent =
      atomic_load_explicit(&ctx->stat_frames_sent, memory_order_relaxed);
  stats->common.stat_frames_dropped =
      atomic_load_explicit(&ctx->stat_frames_dropped, memory_order_relaxed);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st30p_tx_reset_session_stats(st30p_tx_handle handle) {
  struct st30p_tx_ctx* ctx = handle;
  int ret;

  if (!handle) {
    err("%s, invalid handle %p\n", __func__, handle);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(ctx, MT_ST30_HANDLE_PIPELINE_TX, -EIO);

  atomic_store_explicit(&ctx->stat_frames_sent, 0, memory_order_relaxed);
  atomic_store_explicit(&ctx->stat_frames_dropped, 0, memory_order_relaxed);
  ret = st30_tx_reset_session_stats(ctx->transport);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}