/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

#include "st40_pipeline_tx.h"

#include "../../mt_handle_guard.h"
#include "../../mt_log.h"
#include "../../mt_stat.h"
#include "../st_tx_drain.h"

static const char* st40p_tx_frame_stat_name[ST40P_TX_FRAME_STATUS_MAX] = {
    "free", "in_user", "ready", "dropped", "in_transmitting",
};

static const char* st40p_tx_frame_stat_name_short[ST40P_TX_FRAME_STATUS_MAX] = {
    "F", "U", "R", "D", "T",
};

static const char* tx_st40p_stat_name(enum st40p_tx_frame_status stat) {
  return st40p_tx_frame_stat_name[stat];
}

static void tx_st40p_block_wake(struct st40p_tx_ctx* ctx) {
  /* notify block */
  mt_pthread_mutex_lock(&ctx->block_wake_mutex);
  mt_pthread_cond_broadcast(&ctx->block_wake_cond);
  mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
}

static void tx_st40p_notify_frame_available(struct st40p_tx_ctx* ctx) {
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

static struct st40p_tx_frame* tx_st40p_newest_available(
    struct st40p_tx_ctx* ctx, enum st40p_tx_frame_status desired) {
  return ST_OLDEST_FRAMEBUFF(ctx, desired);
}

static struct st40p_tx_frame* tx_st40p_next_available(
    struct st40p_tx_ctx* ctx, enum st40p_tx_frame_status desired) {
  struct st40p_tx_frame* framebuff;

  /* check ready frame from idx_start */
  for (uint16_t idx = 0; idx < ctx->framebuff_cnt; idx++) {
    framebuff = &ctx->framebuffs[idx];
    if (desired == atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
      return framebuff;
    }
  }

  /* no any desired frame */
  return NULL;
}

/* Scan for a framebuff in state `desired` and atomically claim it by
 * transitioning it to `claimed`. A concurrent thread can win the race on the
 * scanned candidate between the scan and the claim; on a lost race this keeps
 * scanning instead of giving up, so the caller only sees NULL once every slot
 * has genuinely been checked and found unavailable. */
static struct st40p_tx_frame* tx_st40p_claim_available(
    struct st40p_tx_ctx* ctx, enum st40p_tx_frame_status desired,
    enum st40p_tx_frame_status claimed) {
  struct st40p_tx_frame* framebuff;

  /* the frames of a media time go and come back in order */
  while ((framebuff = ctx->media.on ? tx_st40p_newest_available(ctx, desired)
                                    : tx_st40p_next_available(ctx, desired))) {
    uint32_t expected = desired;
    if (atomic_compare_exchange_strong_explicit(&framebuff->stat, &expected, claimed,
                                                memory_order_acq_rel,
                                                memory_order_relaxed))
      return framebuff;
  }

  return NULL;
}

/* Check if the newest READY frame has missed its transmission window.
 * Drops the frame (READY -> DROPPED -> FREE) if cur_tai > frame_tai + frame_period.
 *
 * Locking contract (mirrors st20p):
 *   1. Caller holds ctx->lock.
 *   2. This function drops the lock to fire app callbacks outside it.
 *   3. Returns with ctx->lock held.
 *   4. Returns true if the frame was dropped (caller should retry).
 */
static bool tx_st40p_if_frame_late(struct st40p_tx_ctx* ctx,
                                   struct st40p_tx_frame* framebuff,
                                   const struct st40_tx_frame_meta* meta) {
  struct st40_frame_info* frame_info = &framebuff->frame_info;
  uint32_t rtp_ts;

  /* prerequisite: both flags must be set */
  bool media = ctx->media.on;
  if (!media && (!(ctx->ops.flags & ST40P_TX_FLAG_DROP_WHEN_LATE) ||
                 !(ctx->ops.flags & ST40P_TX_FLAG_USER_PACING)))
    return false;

  /* only TAI timestamps can be compared against PTP wall time */
  if (!media && frame_info->tfmt != ST10_TIMESTAMP_FMT_TAI) return false;

  uint64_t frame_tai = frame_info->timestamp;
  uint64_t cur_tai = mt_get_ptp_time(ctx->impl, MTL_PORT_P);
  uint64_t frame_period_ns = ctx->frame_period_ns;

  if (media ? !st_tx_media_drop(&ctx->media, &framebuff->media, NULL, meta->epoch,
                                frame_info->second_field, cur_tai)
            : cur_tai < frame_tai + frame_period_ns)
    return false; /* within acceptable TX window */

  dbg("%s(%d), frame %u late by %" PRId64 "ns (> period %" PRIu64 "ns)\n", __func__,
      ctx->idx, framebuff->idx, (int64_t)(cur_tai - frame_tai), frame_period_ns);

  ctx->stat_drop_frame++;
  /* relaxed atomic: written from both tasklet (late drop) and user thread
   * (put_frame_abort), and read from any thread via st40p_tx_get_session_stats(). */
  atomic_fetch_add_explicit(&ctx->stat_frames_dropped, 1, memory_order_relaxed);
  rtp_ts = frame_info->rtp_timestamp;
  atomic_store_explicit(&framebuff->stat, ST40P_TX_FRAME_DROPPED, memory_order_release);

  dbg("%s(%d), frame %u drop late by %" PRIu64 "ns (> period %" PRIu64 "ns), cur %" PRIu64
      " frame %" PRIu64 "\n",
      __func__, ctx->idx, framebuff->seq_number, cur_tai - frame_tai, frame_period_ns,
      cur_tai, frame_tai);

  if (ctx->ops.notify_frame_done && !framebuff->frame_done_cb_called) {
    frame_info->status = ST_FRAME_STATUS_DROPPED;
    ctx->ops.notify_frame_done(ctx->ops.priv, frame_info);
    framebuff->frame_done_cb_called = true;
  }

  if (ctx->ops.notify_frame_late) ctx->ops.notify_frame_late(ctx->ops.priv, 0);
  MT_USDT_ST40P_TX_FRAME_DROP(ctx->idx, framebuff->idx, rtp_ts);

  atomic_store_explicit(&framebuff->stat, ST40P_TX_FRAME_FREE, memory_order_release);

  tx_st40p_notify_frame_available(ctx);

  return true; /* frame was dropped, caller should retry */
}

static int tx_st40p_next_frame(void* priv, uint16_t* next_frame_idx,
                               struct st40_tx_frame_meta* meta) {
  struct st40p_tx_ctx* ctx = priv;
  struct st40p_tx_frame* framebuff;
  uint32_t drop_cnt = 0;
  MTL_MAY_UNUSED(meta);

  if (!ctx->ready) return -EBUSY; /* not ready */

  do {
    framebuff = tx_st40p_newest_available(ctx, ST40P_TX_FRAME_READY);
    if (!framebuff) break; /* no ready frame available */
    if (drop_cnt >= ST_TX_ST40P_DROP_MAX_BATCH) {
      info("%s(%d), max drop batch %d reached, stopping\n", __func__, ctx->idx, drop_cnt);
      framebuff = NULL;
      break;
    }
    drop_cnt++;
  } while (tx_st40p_if_frame_late(ctx, framebuff, meta));

  /* not any ready frame */
  if (!framebuff) {
    /* When drop-when-late is active, ensure the app knows about free slots so it
     * can refill the pipeline promptly after drops freed frames. */
    if (ctx->ops.flags & ST40P_TX_FLAG_DROP_WHEN_LATE) {
      if (tx_st40p_next_available(ctx, ST40P_TX_FRAME_FREE))
        tx_st40p_notify_frame_available(ctx);
    }
    return -EBUSY;
  }

  /* Atomically claim READY -> IN_TRANSMITTING.  A concurrent transport thread
   * may have already taken this slot between the scan and now; on a lost
   * race return -EBUSY and let the caller (transport loop) retry. */
  {
    uint32_t expected_stat = ST40P_TX_FRAME_READY;
    if (!atomic_compare_exchange_strong_explicit(
            &framebuff->stat, &expected_stat, ST40P_TX_FRAME_IN_TRANSMITTING,
            memory_order_acq_rel, memory_order_relaxed)) {
      return -EBUSY;
    }
  }
  *next_frame_idx = framebuff->idx;

  if (ctx->media.on) {
    meta->tfmt = ST10_TIMESTAMP_FMT_TAI;
    meta->timestamp = st_tx_media_take(&ctx->media, &framebuff->media,
                                       &ctx->transport->impl->pacing.rtp_delta_ns);
    if (ctx->ops.interlaced) meta->second_field = framebuff->frame_info.second_field;
  } else if (ctx->ops.flags & (ST40P_TX_FLAG_USER_PACING)) {
    meta->tfmt = framebuff->frame_info.tfmt;
    meta->timestamp = framebuff->frame_info.timestamp;
  }

  dbg("%s(%d), frame %u succ\n", __func__, ctx->idx, framebuff->idx);
  MT_USDT_ST40P_TX_FRAME_NEXT(ctx->idx, framebuff->idx);

  return 0;
}

static int tx_st40p_frame_done(void* priv, uint16_t frame_idx,
                               struct st40_tx_frame_meta* meta) {
  struct st40p_tx_ctx* ctx = priv;
  struct st40p_tx_frame* framebuff;
  struct st40_frame_info* frame_info;
  int ret;

  framebuff = &ctx->framebuffs[frame_idx];

  frame_info = &framebuff->frame_info;
  frame_info->tfmt = meta->tfmt;
  frame_info->timestamp = meta->timestamp;
  frame_info->epoch = meta->epoch;
  frame_info->rtp_timestamp = meta->rtp_timestamp;
  frame_info->interlaced = ctx->ops.interlaced;
  frame_info->second_field = ctx->ops.interlaced ? meta->second_field : false;

  bool notify = ctx->ops.notify_frame_done && !framebuff->frame_done_cb_called;
  if (notify) {
    /* Before FREE: a get_frame() of the freed slot resets it for the next frame. */
    framebuff->frame_done_cb_called = true;
    frame_info->status = meta->status;
  }

  if (ST40P_TX_FRAME_IN_TRANSMITTING ==
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    ret = 0;
    st_tx_media_end(&ctx->media, &framebuff->media, st_tx_media_sent(meta->status));
    atomic_store_explicit(&framebuff->stat, ST40P_TX_FRAME_FREE, memory_order_release);
    dbg("%s(%d), done_idx %u\n", __func__, ctx->idx, frame_idx);
  } else {
    ret = -EIO;
    err("%s(%d), err status %d for frame %u\n", __func__, ctx->idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed), frame_idx);
  }

  if (notify) ctx->ops.notify_frame_done(ctx->ops.priv, frame_info);
  if (ret == 0)
    atomic_fetch_add_explicit(meta->status == ST_FRAME_STATUS_DROPPED
                                  ? &ctx->stat_frames_dropped
                                  : &ctx->stat_frames_sent,
                              1, memory_order_relaxed);

  /* notify app can get frame */
  tx_st40p_notify_frame_available(ctx);

  MT_USDT_ST40P_TX_FRAME_DONE(ctx->idx, frame_idx, frame_info->rtp_timestamp);
  return ret;
}

static int tx_st40p_notify_frame_late(void* priv, uint64_t epoch_skipped) {
  struct st40p_tx_ctx* ctx = priv;

  return ctx->ops.notify_frame_late(ctx->ops.priv, epoch_skipped);
}

static int tx_st40p_notify_event(void* priv, enum st_event event, void* args) {
  struct st40p_tx_ctx* ctx = priv;

  return ctx->ops.notify_event(ctx->ops.priv, event, args);
}

static int tx_st40p_asign_anc_frames(struct st40p_tx_ctx* ctx) {
  struct st40p_tx_frame* frames = ctx->framebuffs;
  struct st40_frame_info* frame_info;
  int idx = ctx->idx;
  uint16_t i;

  for (i = 0; i < ctx->framebuff_cnt; i++) {
    frame_info = &frames[i].frame_info;

    frames[i].anc_frame = st40_tx_get_framebuffer(ctx->transport, i);
    if (!frames[i].anc_frame) {
      err("%s(%d), Failed to get framebuffer %u \n", __func__, idx, i);
      return -EIO;
    }
    dbg("%s(%d), fb %p\n", __func__, idx, frames[i].anc_frame);

    frame_info->meta = frames[i].anc_frame->meta;
    frames[i].anc_frame->data = frame_info->udw_buff_addr;
  }
  return 0;
}

static int tx_st40p_create_transport(struct mtl_main_impl* impl, struct st40p_tx_ctx* ctx,
                                     struct st40p_tx_ops* ops) {
  int idx = ctx->idx;
  struct st40_tx_ops ops_tx = {0};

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

  if (ops->flags & ST40P_TX_FLAG_USER_P_MAC) {
    memcpy(&ops_tx.tx_dst_mac[MTL_SESSION_PORT_P][0],
           &ops->tx_dst_mac[MTL_SESSION_PORT_P][0], MTL_MAC_ADDR_LEN);
    ops_tx.flags |= ST40_TX_FLAG_USER_P_MAC;
  }

  if (ops->flags & ST40P_TX_FLAG_USER_R_MAC) {
    memcpy(&ops_tx.tx_dst_mac[MTL_SESSION_PORT_R][0],
           &ops->tx_dst_mac[MTL_SESSION_PORT_R][0], MTL_MAC_ADDR_LEN);
    ops_tx.flags |= ST40_TX_FLAG_USER_R_MAC;
  }

  if (ops->flags & ST40P_TX_FLAG_DEDICATE_QUEUE)
    ops_tx.flags |= ST40_TX_FLAG_DEDICATE_QUEUE;

  if (ops->flags & ST40P_TX_FLAG_USER_TIMESTAMP)
    ops_tx.flags |= ST40_TX_FLAG_USER_TIMESTAMP;

  if (ops->flags & ST40P_TX_FLAG_USER_PACING) ops_tx.flags |= ST40_TX_FLAG_USER_PACING;
  if (ops->flags & ST40P_TX_FLAG_EXACT_USER_PACING)
    ops_tx.flags |= ST40_TX_FLAG_EXACT_USER_PACING;
  if (ops->flags & ST40P_TX_FLAG_SPLIT_ANC_BY_PKT)
    ops_tx.flags |= ST40_TX_FLAG_SPLIT_ANC_BY_PKT;
  if (ops->notify_frame_late) ops_tx.notify_frame_late = tx_st40p_notify_frame_late;
  if ((ops->flags & ST40P_TX_FLAG_NOTIFY_EVENT) && ops->notify_event) {
    ops_tx.notify_event = tx_st40p_notify_event;
    ops_tx.flags |= ST40_TX_FLAG_NOTIFY_EVENT;
  }
  if (ops->flags & ST40P_TX_FLAG_ENABLE_RTCP) ops_tx.flags |= ST40_TX_FLAG_ENABLE_RTCP;

  /* test-only mutation config */
  ops_tx.test = ops->test;

  ops_tx.interlaced = ops->interlaced;
  ops_tx.fps = ops->fps;
  ops_tx.framebuff_cnt = ops->framebuff_cnt;
  ops_tx.type = ST40_TYPE_FRAME_LEVEL;
  ops_tx.get_next_frame = tx_st40p_next_frame;
  ops_tx.notify_frame_done = tx_st40p_frame_done;

  ctx->transport = st40_tx_create(impl, &ops_tx);
  if (!ctx->transport) {
    err("%s(%d), Failed to create transport\n", __func__, idx);
    return -EIO;
  }

  if (tx_st40p_asign_anc_frames(ctx)) {
    err("%s(%d), Failed to asign ancillary frames\n", __func__, idx);
    return -EIO;
  }

  return 0;
}

static int tx_st40p_uinit_fbs(struct st40p_tx_ctx* ctx) {
  if (!ctx->framebuffs) return 0;

  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    if (ST40P_TX_FRAME_FREE != ctx->framebuffs[i].stat) {
      warn("%s(%d), frame %u is still in %s\n", __func__, ctx->idx, i,
           tx_st40p_stat_name(ctx->framebuffs[i].stat));
    }
    if (ctx->framebuffs[i].frame_info.udw_buff_addr)
      mt_rte_free(ctx->framebuffs[i].frame_info.udw_buff_addr);
  }
  mt_rte_free(ctx->framebuffs);
  ctx->framebuffs = NULL;

  return 0;
}

static int tx_st40p_init_fbs(struct st40p_tx_ctx* ctx, struct st40p_tx_ops* ops) {
  int idx = ctx->idx;
  int soc_id = ctx->socket_id;
  struct st40p_tx_frame *frames, *framebuff;
  struct st40_frame_info* frame_info;

  if (!ops->max_udw_buff_size) {
    err("%s(%d), invalid max_udw_buff_size %u\n", __func__, idx, ops->max_udw_buff_size);
    return -EINVAL;
  }

  frames = mt_rte_zmalloc_socket(sizeof(*frames) * ctx->framebuff_cnt, soc_id);
  if (!frames) {
    err("%s(%d), frames malloc failed\n", __func__, idx);
    return -ENOMEM;
  }
  ctx->framebuffs = frames;

  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    framebuff = &frames[i];
    frame_info = &framebuff->frame_info;
    atomic_store_explicit(&framebuff->stat, ST40P_TX_FRAME_FREE, memory_order_relaxed);
    framebuff->idx = i;

    frame_info->udw_buff_addr = mt_rte_zmalloc_socket(ops->max_udw_buff_size, soc_id);
    if (!frame_info->udw_buff_addr) {
      err("%s(%d), udw_buff malloc failed\n", __func__, idx);
      return -ENOMEM;
    }
    frame_info->udw_buffer_size = ops->max_udw_buff_size;
    frame_info->pkts_total = 0;
    for (int p = 0; p < MTL_SESSION_PORT_MAX; p++) {
      frame_info->pkts_recv[p] = 0;
      frame_info->port_seq_lost[p] = 0;
      frame_info->port_seq_discont[p] = false;
    }
    frame_info->seq_discont = false;
    frame_info->seq_lost = 0;
    frame_info->rtp_marker = false;
    frame_info->receive_timestamp = 0;
    frame_info->second_field = false;
    frame_info->interlaced = false;

    /* addr will be resolved later in tx_st40p_create_transport */
    frame_info->priv = framebuff;
    dbg("%s(%d), init fb %u\n", __func__, idx, i);
  }

  return 0;
}

static int tx_st40p_stat(void* priv) {
  struct st40p_tx_ctx* ctx = priv;
  struct st40p_tx_frame* framebuff = ctx->framebuffs;
  uint16_t status_counts[ST40P_TX_FRAME_STATUS_MAX] = {0};

  if (!ctx->ready) return -EBUSY; /* not ready */

  for (uint16_t j = 0; j < ctx->framebuff_cnt; j++) {
    enum st40p_tx_frame_status stat = framebuff[j].stat;
    if (stat < ST40P_TX_FRAME_STATUS_MAX) {
      status_counts[stat]++;
    }
  }

  char status_str[256];
  int offset = 0;
  for (uint16_t i = 0; i < ST40P_TX_FRAME_STATUS_MAX; i++) {
    if (status_counts[i] > 0) {
      offset += snprintf(status_str + offset, sizeof(status_str) - offset, "%s:%u ",
                         st40p_tx_frame_stat_name_short[i], status_counts[i]);
    }
  }
  dbg("TX_st40p(%d,%s), framebuffer queue: %s\n", ctx->idx, ctx->ops_name, status_str);

  notice("TX_st40p(%d), frame get try %d succ %d, put %d, drop %d\n", ctx->idx,
         ctx->stat_get_frame_try, ctx->stat_get_frame_succ, ctx->stat_put_frame,
         ctx->stat_drop_frame);

  ctx->stat_get_frame_try = 0;
  ctx->stat_get_frame_succ = 0;
  ctx->stat_put_frame = 0;
  ctx->stat_drop_frame = 0;

  return 0;
}

/* tx_st40p_get_block_wait inlined into st40p_tx_get_frame; see mt_handle_guard.h */

/* the frames that the transport did not take yet; st40_tx_free() sends those it took */
static int tx_st40p_frames_waiting(void* priv) {
  struct st40p_tx_ctx* ctx = priv;
  int waiting = 0;

  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    enum st40p_tx_frame_status stat =
        atomic_load_explicit(&ctx->framebuffs[i].stat, memory_order_acquire);
    if (stat == ST40P_TX_FRAME_FREE || stat == ST40P_TX_FRAME_IN_TRANSMITTING) continue;
    dbg("%s(%d), frame %u is still in %s\n", __func__, ctx->idx, i,
        tx_st40p_stat_name(stat));
    waiting++;
  }
  return waiting;
}

static void tx_st40p_framebuffs_flush(struct st40p_tx_ctx* ctx) {
  struct st_tx_ancillary_session_impl* s = ctx->transport->impl;

  st_tx_wait_taken(ctx->impl, ctx->transport->sch, (uint64_t)s->pacing.frame_time,
                   tx_st40p_frames_waiting, ctx, &s->free_deadline_ns);
}

struct st40_frame_info* st40p_tx_get_frame(st40p_tx_handle handle) {
  struct st40p_tx_ctx* ctx = handle;
  struct st40p_tx_frame* framebuff;
  struct st40_frame_info* frame_info = NULL;
  int idx = ctx->idx;

  MT_HANDLE_GUARD(ctx, MT_ST40_HANDLE_PIPELINE_TX, NULL);

  if (!ctx->ready) goto out; /* not ready */

  ctx->stat_get_frame_try++;

  /* Claim FREE->IN_USER. tx_st40p_claim_available() retries across the ring
   * on a lost CAS race, so it only returns NULL once every slot has actually
   * been checked -- unlike a scan-then-single-CAS-attempt, which could give up
   * even while other FREE frames remain (spurious failure under contention). */
  framebuff = tx_st40p_claim_available(ctx, ST40P_TX_FRAME_FREE, ST40P_TX_FRAME_IN_USER);
  if (!framebuff && ctx->block_get) { /* wait here */
    mt_pthread_mutex_lock(&ctx->block_wake_mutex);
    struct timespec deadline;
    clock_gettime(MT_THREAD_TIMEDWAIT_CLOCK_ID, &deadline);
    timespec_add_ns(&deadline,
                    atomic_load_explicit(&ctx->block_timeout_ns, memory_order_relaxed));
    uint32_t wake_block_cnt = ctx->wake_block_cnt;
    /* Claim again on every wake; only a wake_block() or destroy ends the wait early. */
    while (!atomic_load_explicit(&ctx->lc_destroying, memory_order_acquire)) {
      framebuff =
          tx_st40p_claim_available(ctx, ST40P_TX_FRAME_FREE, ST40P_TX_FRAME_IN_USER);
      if (framebuff) break;
      if (ctx->wake_block_cnt != wake_block_cnt) break;
      int _ret = mt_pthread_cond_timedwait(&ctx->block_wake_cond, &ctx->block_wake_mutex,
                                           &deadline);
      if (_ret) break; /* real timeout against the fixed deadline, or error */
    }
    mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
    if (atomic_load_explicit(&ctx->lc_destroying, memory_order_acquire)) {
      if (framebuff) {
        /* Destroying flipped true after the claim made inside this wait loop;
         * release it instead of handing out a frame mid-teardown. */
        atomic_store_explicit(&framebuff->stat, ST40P_TX_FRAME_FREE,
                              memory_order_release);
        framebuff = NULL;
      }
      goto out;
    }
  }

  /* not any free frame */
  if (!framebuff) {
    goto out;
  }

  framebuff->frame_done_cb_called = false;
  framebuff->seq_number =
      atomic_fetch_add_explicit(&ctx->framebuff_seq_number, 1, memory_order_relaxed);

  frame_info = &framebuff->frame_info;
  if (ctx->media.on && ctx->ops.interlaced) { /* as st20p: the user can change it */
    frame_info->second_field = ctx->second_field;
    ctx->second_field = !ctx->second_field;
  }
  ctx->stat_get_frame_succ++;
  MT_USDT_ST40P_TX_FRAME_GET(idx, framebuff->idx, frame_info->rtp_timestamp);
  dbg("%s(%d), frame %u(%p) succ\n", __func__, idx, framebuff->idx, frame_info);
out:
  MT_HANDLE_RELEASE(ctx);
  return frame_info;
}

int st40p_tx_put_frame(st40p_tx_handle handle, struct st40_frame_info* frame_info) {
  struct st40p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st40p_tx_frame* framebuff = frame_info->priv;
  uint16_t producer_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST40_HANDLE_PIPELINE_TX, -EIO);

  if (ST40P_TX_FRAME_IN_USER !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, producer_idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
    ret = -EIO;
    goto out;
  }

  framebuff->anc_frame->meta_num = frame_info->meta_num;
  framebuff->anc_frame->data_size = frame_info->udw_buffer_fill;

  if (framebuff->anc_frame->meta_num > ST40_MAX_META) {
    err("%s(%d), frame %u meta_num %u invalid\n", __func__, idx, producer_idx,
        frame_info->meta_num);
    ret = -EIO;
    goto out;
  }

  framebuff->frame_info.udw_buffer_fill = 0;
  st_tx_media_ready(ctx->impl, &ctx->media, &framebuff->media);
  atomic_store_explicit(&framebuff->stat, ST40P_TX_FRAME_READY, memory_order_release);
  ctx->stat_put_frame++;
  MT_USDT_ST40P_TX_FRAME_PUT(idx, framebuff->idx, framebuff->anc_frame->data);
  dbg("%s(%d), frame %u(%p) succ\n", __func__, idx, producer_idx, framebuff->anc_frame);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st40p_tx_put_frame_abort(st40p_tx_handle handle, struct st40_frame_info* frame_info) {
  struct st40p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st40p_tx_frame* framebuff = frame_info->priv;
  uint16_t producer_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD_CLOSING(ctx, MT_ST40_HANDLE_PIPELINE_TX, -EIO);

  if (ST40P_TX_FRAME_IN_USER !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, producer_idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
    ret = -EIO;
    goto out;
  }

  atomic_store_explicit(&framebuff->stat, ST40P_TX_FRAME_FREE, memory_order_release);
  ctx->stat_drop_frame++;
  atomic_fetch_add_explicit(&ctx->stat_frames_dropped, 1, memory_order_relaxed);
  tx_st40p_notify_frame_available(ctx);
  dbg("%s(%d), frame %u aborted\n", __func__, idx, producer_idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

bool st40p_tx_idle(st40p_tx_handle handle) {
  struct st40p_tx_ctx* ctx = handle;

  /* before the session: a frame goes from the pipeline to it */
  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    uint32_t stat = atomic_load_explicit(&ctx->framebuffs[i].stat, memory_order_acquire);
    if (stat == ST40P_TX_FRAME_READY) return false;
  }
  return st_tx_ancillary_session_idle(ctx->transport->impl);
}

int st40p_tx_drop_at_free(st40p_tx_handle handle) {
  struct st40p_tx_ctx* ctx = handle;

  st_tx_drop_at_free(&ctx->transport->impl->free_deadline_ns);
  return tx_st40p_frames_waiting(ctx);
}

int st40p_tx_free(st40p_tx_handle handle) {
  struct st40p_tx_ctx* ctx = handle;
  struct mtl_main_impl* impl = ctx->impl;
  struct st_tx_ancillary_session_handle_impl* transport = ctx->transport;

  /* the transport would refuse and stay attached to the ctx freed below */
  if (ctx->type == MT_ST40_HANDLE_PIPELINE_TX && transport &&
      mt_sch_on_own_thread(transport->sch)) {
    warn("%s(%d), not from a callback of its scheduler\n", __func__, ctx->idx);
    return -EBUSY;
  }

  int _gd = mt_handle_begin_destroy(&ctx->lc_destroying, &ctx->type,
                                    MT_ST40_HANDLE_PIPELINE_TX);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s(%d), invalid type %d\n", __func__, ctx->idx, ctx->type);
    return _gd;
  }
  if (ctx->wake_on_destroy) ctx->wake_on_destroy(ctx);
  mt_handle_drain(&ctx->lc_refcnt);

  notice("%s(%d), start\n", __func__, ctx->idx);

  if (ctx->framebuffs && ctx->transport) tx_st40p_framebuffs_flush(ctx);

  if (ctx->ready) {
    mt_stat_unregister(impl, tx_st40p_stat, ctx);
  }

  if (ctx->transport) {
    st40_tx_free(ctx->transport);
    ctx->transport = NULL;
  }
  mt_handle_end(&ctx->lc_destroying, &ctx->lc_refcnt);
  tx_st40p_uinit_fbs(ctx);

  mt_pthread_mutex_destroy(&ctx->block_wake_mutex);
  mt_pthread_cond_destroy(&ctx->block_wake_cond);
  notice("%s(%d), succ\n", __func__, ctx->idx);
  mt_rte_free(ctx);

  return 0;
}

st40p_tx_handle st40p_tx_create_media(mtl_handle mt, struct st40p_tx_ops* ops,
                                      const struct st_tx_media* media) {
  const char* const func = "st40p_tx_create"; /* in the log: what programs call */
  static int st40p_tx_idx;
  struct mtl_main_impl* impl = mt;
  struct st40p_tx_ctx* ctx;
  int idx = st40p_tx_idx;
  enum mtl_port port;
  int ret;

  /* validate the input parameters */
  if (!mt || !ops) {
    err("%s(%d), NULL input parameters \n", func, idx);
    return NULL;
  }

  notice("%s, start for %s\n", func, mt_string_safe(ops->name));

  if (MT_HANDLE_MAIN != impl->type) {
    err("%s, invalid type %d\n", func, impl->type);
    return NULL;
  }

  uint64_t frame_period_ns;
  ret = st_frame_period_ns(ops->fps, &frame_period_ns);
  if (ret < 0) {
    err("%s(%d), invalid fps %d\n", func, idx, ops->fps);
    return NULL;
  }

  port = mt_port_by_name(impl, ops->port.port[MTL_SESSION_PORT_P]);
  if (port >= MTL_PORT_MAX) return NULL;
  int socket = mt_socket_id(impl, port);

  if (ops->flags & ST40P_TX_FLAG_FORCE_NUMA) {
    err("%s(%d), force numa not supported\n", func, idx);
    return NULL;
  }

  ctx = mt_rte_zmalloc_socket(sizeof(*ctx), socket);
  if (!ctx) {
    err("%s, ctx malloc failed on socket %d\n", func, socket);
    return NULL;
  }

  ctx->idx = idx;
  ctx->socket_id = socket;
  ctx->ready = false;
  ctx->impl = impl;
  ctx->type = MT_ST40_HANDLE_PIPELINE_TX;
  ctx->wake_on_destroy = (void (*)(void*))tx_st40p_block_wake;
  ctx->frame_period_ns = frame_period_ns;

  mt_pthread_mutex_init(&ctx->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&ctx->block_wake_cond);
  ctx->block_timeout_ns = NS_PER_S;

  if (ops->flags & ST40P_TX_FLAG_BLOCK_GET) ctx->block_get = true;

  /* copy ops */
  if (ops->name) {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "%s", ops->name);
  } else {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "ST40P_TX_%d", idx);
  }
  ctx->ops = *ops;
  if (media) ctx->media = *media;

  ctx->framebuff_cnt = ops->framebuff_cnt;
  /* init fbs */
  ret = tx_st40p_init_fbs(ctx, ops);
  if (ret < 0) {
    err("%s(%d), init fbs failed %d\n", func, idx, ret);
    st40p_tx_free(ctx);
    return NULL;
  }

  /* crete transport handle */
  ret = tx_st40p_create_transport(impl, ctx, ops);
  if (ret < 0) {
    err("%s(%d), Failed to create transport\n", func, idx);
    st40p_tx_free(ctx);
    return NULL;
  }

  /* all ready now */
  ctx->ready = true;
  notice("%s(%d), flags 0x%x\n", func, idx, ops->flags);
  st40p_tx_idx++;

  /* notify app can get frame */
  if (!ctx->block_get) tx_st40p_notify_frame_available(ctx);

  mt_stat_register(impl, tx_st40p_stat, ctx, ctx->ops_name);

  return ctx;
}

st40p_tx_handle st40p_tx_create(mtl_handle mt, struct st40p_tx_ops* ops) {
  return st40p_tx_create_media(mt, ops, NULL);
}

struct st_tx_media_frame* st40p_tx_media_frame(void* pipe_frame) {
  struct st40p_tx_frame* framebuff = ((struct st40_frame_info*)pipe_frame)->priv;
  return &framebuff->media;
}

void st40p_tx_media_status(st40p_tx_handle pipe, struct st_media_status* m) {
  const struct st_tx_ancillary_session_impl* s =
      ((struct st40p_tx_ctx*)pipe)->transport->impl;
  st_tx_media_ports(&s->port_user_stats.common, m);
  ST_TX_MEDIA_HUNG(s, m)
}

int st40p_tx_update_destination(st40p_tx_handle handle, struct st_tx_dest_info* dst) {
  struct st40p_tx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST40_HANDLE_PIPELINE_TX, -EIO);

  ret = st40_tx_update_destination(ctx->transport, dst);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st40p_tx_wake_block(st40p_tx_handle handle) {
  struct st40p_tx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST40_HANDLE_PIPELINE_TX, -EIO);

  if (ctx->block_get) {
    mt_pthread_mutex_lock(&ctx->block_wake_mutex);
    ctx->wake_block_cnt++;
    mt_pthread_cond_signal(&ctx->block_wake_cond);
    mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
  }

  MT_HANDLE_RELEASE(ctx);
  return 0;
}

int st40p_tx_set_block_timeout(st40p_tx_handle handle, uint64_t timedwait_ns) {
  struct st40p_tx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST40_HANDLE_PIPELINE_TX, -EIO);

  atomic_store_explicit(&ctx->block_timeout_ns, timedwait_ns, memory_order_relaxed);
  MT_HANDLE_RELEASE(ctx);
  return 0;
}

size_t st40p_tx_max_udw_buff_size(st40p_tx_handle handle) {
  struct st40p_tx_ctx* ctx = handle;
  size_t ret;

  MT_HANDLE_GUARD_CLOSING(ctx, MT_ST40_HANDLE_PIPELINE_TX, 0);

  ret = ctx->ops.max_udw_buff_size;
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

void* st40p_tx_get_udw_buff_addr(st40p_tx_handle handle, uint16_t idx) {
  struct st40p_tx_ctx* ctx = handle;
  int cidx = ctx->idx;
  void* ret_addr = NULL;

  MT_HANDLE_GUARD_CLOSING(ctx, MT_ST40_HANDLE_PIPELINE_TX, NULL);

  if (idx >= ctx->framebuff_cnt) {
    err("%s, invalid idx %d, should be in range [0, %u]\n", __func__, cidx,
        ctx->framebuff_cnt);
    goto out;
  }

  ret_addr = ctx->framebuffs[idx].frame_info.udw_buff_addr;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret_addr;
}

void* st40p_tx_get_fb_addr(st40p_tx_handle handle, uint16_t idx) {
  struct st40p_tx_ctx* ctx = handle;
  int cidx = ctx->idx;
  void* ret_addr = NULL;

  MT_HANDLE_GUARD_CLOSING(ctx, MT_ST40_HANDLE_PIPELINE_TX, NULL);

  if (idx >= ctx->framebuff_cnt) {
    err("%s, invalid idx %d, should be in range [0, %u]\n", __func__, cidx,
        ctx->framebuff_cnt);
    goto out;
  }

  ret_addr = ctx->framebuffs[idx].anc_frame;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret_addr;
}

int st40p_tx_get_session_stats(st40p_tx_handle handle, struct st40_tx_user_stats* stats) {
  struct st40p_tx_ctx* ctx = handle;
  int ret;

  if (!handle || !stats) {
    err("%s, invalid handle %p or stats %p\n", __func__, handle, stats);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(ctx, MT_ST40_HANDLE_PIPELINE_TX, -EINVAL);

  ret = st40_tx_get_session_stats(ctx->transport, stats);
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

int st40p_tx_reset_session_stats(st40p_tx_handle handle) {
  struct st40p_tx_ctx* ctx = handle;
  int ret;

  if (!handle) {
    err("%s, invalid handle %p\n", __func__, handle);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(ctx, MT_ST40_HANDLE_PIPELINE_TX, -EIO);

  atomic_store_explicit(&ctx->stat_frames_sent, 0, memory_order_relaxed);
  atomic_store_explicit(&ctx->stat_frames_dropped, 0, memory_order_relaxed);
  ret = st40_tx_reset_session_stats(ctx->transport);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}