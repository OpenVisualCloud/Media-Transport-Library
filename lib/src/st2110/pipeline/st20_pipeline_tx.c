/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st20_pipeline_tx.h"

#include "../../mt_handle_guard.h"
#include "../../mt_log.h"
#include "../../mt_stat.h"
#include "../st_tx_drain.h"

static const char* st20p_tx_frame_stat_name[ST20P_TX_FRAME_STATUS_MAX] = {
    "free",    "ready",   "in_converting",   "converted",
    "dropped", "in_user", "in_transmitting",
};

static const char* st20p_tx_frame_stat_name_short[ST20P_TX_FRAME_STATUS_MAX] = {
    "F", "R", "IC", "C", "D", "U", "T",
};

static const char* tx_st20p_stat_name(enum st20p_tx_frame_status stat) {
  return st20p_tx_frame_stat_name[stat];
}

static inline struct st_frame* tx_st20p_user_frame(struct st20p_tx_ctx* ctx,
                                                   struct st20p_tx_frame* framebuff) {
  return ctx->derive ? &framebuff->dst : &framebuff->src;
}

static void tx_st20p_block_wake(struct st20p_tx_ctx* ctx) {
  /* notify block */
  mt_pthread_mutex_lock(&ctx->block_wake_mutex);
  mt_pthread_cond_broadcast(&ctx->block_wake_cond);
  mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
}

static void tx_st20p_notify_frame_available(struct st20p_tx_ctx* ctx) {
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

static struct st20p_tx_frame* tx_st20p_next_available(
    struct st20p_tx_ctx* ctx, enum st20p_tx_frame_status desired) {
  struct st20p_tx_frame* framebuff;

  /* check ready frame from start */
  for (int idx = 0; idx < ctx->framebuff_cnt; idx++) {
    framebuff = &ctx->framebuffs[idx];
    if (desired == atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
      return framebuff;
    }
  }

  return NULL;
}

static struct st20p_tx_frame* tx_st20p_newest_available(
    struct st20p_tx_ctx* ctx, enum st20p_tx_frame_status desired) {
  return ST_OLDEST_FRAMEBUFF(ctx, desired);
}

/* Scan for a framebuff in state `desired` and atomically claim it by
 * transitioning it to `claimed`. A concurrent thread can win the race on the
 * scanned candidate between the scan and the claim; on a lost race this keeps
 * scanning instead of giving up, so the caller only sees NULL once every slot
 * has genuinely been checked and found unavailable. */
static struct st20p_tx_frame* tx_st20p_claim_available(
    struct st20p_tx_ctx* ctx, enum st20p_tx_frame_status desired,
    enum st20p_tx_frame_status claimed) {
  struct st20p_tx_frame* framebuff;

  /* the frames of a media time go and come back in order */
  while ((framebuff = ctx->media.on ? tx_st20p_newest_available(ctx, desired)
                                    : tx_st20p_next_available(ctx, desired))) {
    uint32_t expected = desired;
    if (atomic_compare_exchange_strong_explicit(&framebuff->stat, &expected, claimed,
                                                memory_order_acq_rel,
                                                memory_order_relaxed))
      return framebuff;
  }

  return NULL;
}

/* Before the slot is published or its early notify_frame_done fires. */
static void tx_st20p_hold(struct st20p_tx_ctx* ctx, struct st20p_tx_frame* framebuff) {
  if (ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE)
    atomic_store_explicit(&framebuff->hold, ST20P_TX_HOLD_USER | ST20P_TX_HOLD_TRANSPORT,
                          memory_order_relaxed);
}

/* The transport is done with the slot; true if it went FREE. IN_USER is stored before
 * the hold drops, so it cannot overwrite the FREE of a concurrent app release. */
static bool tx_st20p_transport_release(struct st20p_tx_ctx* ctx,
                                       struct st20p_tx_frame* framebuff) {
  if (!(ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE)) {
    atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_FREE, memory_order_release);
    return true;
  }
  atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_IN_USER, memory_order_release);
  if (ctx->derive) return false;
  if (atomic_fetch_and_explicit(&framebuff->hold, ~(uint32_t)ST20P_TX_HOLD_TRANSPORT,
                                memory_order_acq_rel) != ST20P_TX_HOLD_TRANSPORT)
    return false;
  atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_FREE, memory_order_release);
  return true;
}

/* Check if a CONVERTED frame is late.
 *
 * If late, the sequence is:
 *   1. Park as DROPPED — invisible to both next_frame (CONVERTED) and
 *      get_frame (FREE), so no other thread can grab the slot while we clean up.
 *   2. Without a converter and with EXT_FRAME_MANUAL_RELEASE, release the slot as
 *      a transmitted one: IN_USER until the app's st20p_tx_notify_ext_frame_free,
 *      which may come from inside the callback below.
 *   3. Fire notify_frame_done — app sees the frame and can safely release any
 *      external buffer it owns (EXT_FRAME mode).
 *   4. Fire notify_frame_late + USDT probe.
 *   5. Otherwise release the slot now: FREE, or with a converter IN_USER until the
 *      app's release if it has not come yet.
 *   6. Return true so the caller's do-while loop retries. */
static bool tx_st20p_if_frame_late(struct st20p_tx_ctx* ctx,
                                   struct st20p_tx_frame* framebuff, uint64_t next_slot) {
  struct st_frame* frame = tx_st20p_user_frame(ctx, framebuff);
  uint32_t rtp_ts; /* captured for use in USDT after state transition */
  /* without a converter the callback is still due and the app can only release in or
   * after it, so IN_USER first cannot go FREE under the callback check below */
  bool early = ctx->derive && (ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE);

  /* prerequisite: both flags must be set */
  bool media = ctx->media.on;
  if (!media && (!(ctx->ops.flags & ST20P_TX_FLAG_DROP_WHEN_LATE) ||
                 !(ctx->ops.flags & ST20P_TX_FLAG_USER_PACING)))
    return false;

  /* only TAI timestamps can be directly compared against PTP wall time;
   * skip the check for other formats (e.g. ST10_TIMESTAMP_FMT_MEDIA_CLK) */
  if (!media && frame->tfmt != ST10_TIMESTAMP_FMT_TAI) return false;

  uint64_t frame_tai = frame->timestamp;
  uint64_t cur_tai = mt_get_ptp_time(ctx->impl, MTL_PORT_P);
  /* one frame period as grace window: the pipeline has inherent processing latency
   * (conversion + scheduling) between put_frame and get_next_frame. A frame is only
   * truly "late" if it missed its TX window by more than one full frame period. */
  uint64_t frame_period_ns = ctx->frame_period_ns;

  if (media ? !st_tx_media_drop(&ctx->media, &framebuff->media, ctx->transport->impl,
                                next_slot, frame->second_field, cur_tai)
            : cur_tai < frame_tai + frame_period_ns)
    return false; /* within acceptable TX window */

  dbg("%s(%d), frame %u late by %" PRId64 "ns (> period %" PRIu64 "ns)\n", __func__,
      ctx->idx, framebuff->idx, (int64_t)(cur_tai - frame_tai), frame_period_ns);

  ctx->stat_drop_frame++;
  /* relaxed atomic: written from both tasklet (late drop) and user thread
   * (put_frame_abort), and read from any thread via st20p_tx_get_session_stats(). */
  atomic_fetch_add_explicit(&ctx->stat_frames_dropped, 1, memory_order_relaxed);
  rtp_ts = frame->rtp_timestamp;
  atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_DROPPED, memory_order_release);
  /* IN_USER before the callback, so a release inside it works */
  bool freed = early && tx_st20p_transport_release(ctx, framebuff);

  dbg("%s(%d), frame %u drop late by %" PRIu64 "ns (> period %" PRIu64 "ns), cur %" PRIu64
      " frame %" PRIu64 "\n",
      __func__, ctx->idx, framebuff->seq_number, cur_tai - frame_tai, frame_period_ns,
      cur_tai, frame_tai);

  if (ctx->ops.notify_frame_done && !framebuff->frame_done_cb_called) {
    /* Set before the callback: it may release this slot to FREE, letting a
     * concurrent get_frame() reset this same flag for the next cycle. */
    framebuff->frame_done_cb_called = true;
    frame->status = ST_FRAME_STATUS_DROPPED;
    ctx->ops.notify_frame_done(ctx->ops.priv, frame);
  }

  if (ctx->ops.notify_frame_late) ctx->ops.notify_frame_late(ctx->ops.priv, 0);
  MT_USDT_ST20P_TX_FRAME_DROP(ctx->idx, framebuff->idx, rtp_ts);

  if (!early) freed = tx_st20p_transport_release(ctx, framebuff);
  if (freed) tx_st20p_notify_frame_available(ctx);

  return true; /* frame was dropped, caller should retry */
}

static int tx_st20p_next_frame(void* priv, uint16_t* next_frame_idx,
                               struct st20_tx_frame_meta* meta) {
  struct st20p_tx_ctx* ctx = priv;
  struct st20p_tx_frame* framebuff;
  struct st_frame* frame;
  int drop_cnt = 0;

  if (!ctx->ready) return -EBUSY; /* not ready */

  while (1) {
    framebuff = tx_st20p_newest_available(ctx, ST20P_TX_FRAME_CONVERTED);
    if (!framebuff) break; /* no converted frame available */

    if (tx_st20p_if_frame_late(ctx, framebuff, meta->epoch)) {
      /* frame missed its TX window and was dropped; cap the batch then rescan */
      if (++drop_cnt >= ST_TX_DROP_MAX_BATCH) {
        info("%s(%d), max drop batch %d reached, stopping\n", __func__, ctx->idx,
             drop_cnt);
        framebuff = NULL;
        break;
      }
      continue;
    }

    /* Claim CONVERTED -> IN_TRANSMITTING atomically. newest_available() is a
     * lock-free scan, so between it and here the slot may have been taken by a
     * late-drop or (defensively) another consumer; on a lost race the CAS fails
     * and we rescan for another CONVERTED frame. Mirrors the FREE->IN_USER and
     * READY->IN_CONVERTING claims. */
    uint32_t expected = ST20P_TX_FRAME_CONVERTED;
    if (atomic_compare_exchange_strong_explicit(
            &framebuff->stat, &expected, ST20P_TX_FRAME_IN_TRANSMITTING,
            memory_order_acq_rel, memory_order_relaxed))
      break; /* claimed */
  }

  if (!framebuff) {
    /* When drop-when-late is active, ensure the app knows about free slots so it
     * can refill the pipeline promptly after drops freed frames. */
    if (ctx->ops.flags & ST20P_TX_FLAG_DROP_WHEN_LATE) {
      if (tx_st20p_next_available(ctx, ST20P_TX_FRAME_FREE))
        tx_st20p_notify_frame_available(ctx);
    }
    return -EBUSY;
  }

  *next_frame_idx = framebuff->idx;

  frame = tx_st20p_user_frame(ctx, framebuff);
  meta->second_field = frame->second_field;
  if (ctx->media.on) {
    meta->tfmt = ST10_TIMESTAMP_FMT_TAI;
    meta->timestamp = st_tx_media_take(&ctx->media, &framebuff->media,
                                       &ctx->transport->impl->pacing.rtp_delta_ns);
  } else if (ctx->ops.flags &
             (ST20P_TX_FLAG_USER_PACING | ST20P_TX_FLAG_USER_TIMESTAMP)) {
    meta->tfmt = frame->tfmt;
    meta->timestamp = frame->timestamp;
  }
  if (framebuff->user_meta_data_size) {
    meta->user_meta = framebuff->user_meta;
    meta->user_meta_size = framebuff->user_meta_data_size;
  }

  dbg("%s(%d), frame %u succ, frame_idx: %u\n", __func__, ctx->idx, framebuff->idx,
      framebuff->idx);
  MT_USDT_ST20P_TX_FRAME_NEXT(ctx->idx, framebuff->idx);

  return 0;
}

static int tx_st20p_frame_done(void* priv, uint16_t frame_idx,
                               struct st20_tx_frame_meta* meta) {
  struct st20p_tx_ctx* ctx = priv;
  int ret;
  struct st20p_tx_frame* framebuff = &ctx->framebuffs[frame_idx];
  bool notify = ctx->ops.notify_frame_done && !framebuff->frame_done_cb_called;
  bool freed = false;

  struct st_frame* frame = tx_st20p_user_frame(ctx, framebuff);
  frame->tfmt = meta->tfmt;
  frame->timestamp = meta->timestamp;
  frame->epoch = meta->epoch;
  frame->rtp_timestamp = meta->rtp_timestamp;
  if (notify) {
    /* Before FREE: a get_frame() of the freed slot resets it for the next frame. */
    framebuff->frame_done_cb_called = true;
    frame->status = meta->status;
  }

  /* Transition state BEFORE the callback so the app can call
   * st20p_tx_notify_ext_frame_free from within notify_frame_done. */
  if (ST20P_TX_FRAME_IN_TRANSMITTING ==
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    ret = 0;
    st_tx_media_end(&ctx->media, &framebuff->media, st_tx_media_sent(meta->status));
    freed = tx_st20p_transport_release(ctx, framebuff);
    dbg("%s(%d), frame_idx: %u\n", __func__, ctx->idx, frame_idx);
  } else {
    ret = -EIO;
    err("%s(%d), err status %d for frame %u\n", __func__, ctx->idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed), frame_idx);
  }

  if (notify) ctx->ops.notify_frame_done(ctx->ops.priv, frame);
  if (ret == 0)
    atomic_fetch_add_explicit(meta->status == ST_FRAME_STATUS_DROPPED
                                  ? &ctx->stat_frames_dropped
                                  : &ctx->stat_frames_sent,
                              1, memory_order_relaxed);

  if (freed) tx_st20p_notify_frame_available(ctx);

  MT_USDT_ST20P_TX_FRAME_DONE(ctx->idx, frame_idx, frame->rtp_timestamp);

  return ret;
}

static int tx_st20p_notify_frame_late(void* priv, uint64_t epoch_skipped) {
  struct st20p_tx_ctx* ctx = priv;

  return ctx->ops.notify_frame_late(ctx->ops.priv, epoch_skipped);
}

static int tx_st20p_notify_event(void* priv, enum st_event event, void* args) {
  struct st20p_tx_ctx* ctx = priv;

  if (ctx->ops.notify_event) {
    ctx->ops.notify_event(ctx->ops.priv, event, args);
  }

  return 0;
}

static inline int tx_st20p_convert_enter(struct st20p_tx_ctx* ctx) {
  return mt_handle_acquire(&ctx->lc_convert_destroying, &ctx->lc_convert_refcnt,
                           &ctx->type, MT_ST20_HANDLE_PIPELINE_TX);
}

static struct st20_convert_frame_meta* tx_st20p_convert_get_frame(void* priv) {
  struct st20p_tx_ctx* ctx = priv;
  int idx = ctx->idx;
  struct st20p_tx_frame* framebuff;
  struct st20_convert_frame_meta* ret_frame = NULL;

  if (tx_st20p_convert_enter(ctx) < 0) return NULL;
  MTL_MAY_UNUSED(idx);

  if (!ctx->ready) goto out; /* not ready */

  /* Claim the oldest READY -> IN_CONVERTING.  newest_available() picks by
   * seq_number to preserve conversion order; a concurrent converter thread may
   * have already taken the picked slot between the scan and the CAS, so on a
   * lost race rescan rather than giving up -- otherwise a losing thread would
   * report "no frame" even though other READY frames remain. */
  while ((framebuff = tx_st20p_newest_available(ctx, ST20P_TX_FRAME_READY))) {
    uint32_t expected_stat = ST20P_TX_FRAME_READY;
    if (atomic_compare_exchange_strong_explicit(
            &framebuff->stat, &expected_stat, ST20P_TX_FRAME_IN_CONVERTING,
            memory_order_acq_rel, memory_order_relaxed))
      break;
  }
  /* not any ready frame */
  if (!framebuff) {
    goto out;
  }

  dbg("%s(%d), frame %u succ, frame_idx: %u\n", __func__, idx, framebuff->idx,
      framebuff->idx);
  ret_frame = &framebuff->convert_frame;
out:
  mt_handle_release(&ctx->lc_convert_refcnt);
  return ret_frame;
}

static int tx_st20p_convert_put_frame(void* priv, struct st20_convert_frame_meta* frame,
                                      int result) {
  struct st20p_tx_ctx* ctx = priv;
  int idx = ctx->idx;
  struct st20p_tx_frame* framebuff = frame->priv;
  uint16_t convert_idx = framebuff->idx;
  size_t data_size = frame->dst->data_size;
  int ret;

  if (tx_st20p_convert_enter(ctx) < 0) return -EIO;
  mt_callbacks_begin();

  if (ST20P_TX_FRAME_IN_CONVERTING !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in converting %d\n", __func__, idx, convert_idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
    ret = -EIO;
    goto out;
  }

  tx_st20p_hold(ctx, framebuff);
  if (ctx->ops.notify_frame_done && !framebuff->frame_done_cb_called) {
    /* Before the store below hands the slot to the tasklet or a get_frame(). */
    framebuff->frame_done_cb_called = true;
    ctx->ops.notify_frame_done(ctx->ops.priv, &framebuff->src);
  }

  if ((result < 0) || (data_size <= 0)) {
    dbg("%s(%d), frame %u result %d data_size %" PRIu64 ", frame_idx: %u\n", __func__,
        idx, convert_idx, result, data_size, convert_idx);

    st_tx_media_end(&ctx->media, &framebuff->media, MTL_CAUSE_CODEC);
    if (tx_st20p_transport_release(ctx, framebuff)) tx_st20p_notify_frame_available(ctx);
    rte_atomic32_inc(&ctx->stat_convert_fail);
  } else {
    st_tx_media_ready(ctx->impl, &ctx->media, &framebuff->media);
    atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_CONVERTED,
                          memory_order_release);
  }

  ret = 0;
out:
  mt_callbacks_end();
  mt_handle_release(&ctx->lc_convert_refcnt);
  return ret;
}

static int tx_st20p_convert_dump(void* priv) {
  struct st20p_tx_ctx* ctx = priv;

  if (!ctx->ready) return -EBUSY; /* not ready */

  int convert_fail = rte_atomic32_read(&ctx->stat_convert_fail);
  rte_atomic32_set(&ctx->stat_convert_fail, 0);
  if (convert_fail) {
    notice("TX_st20p(%s), convert fail %d\n", ctx->ops_name, convert_fail);
  }

  int busy = rte_atomic32_read(&ctx->stat_busy);
  rte_atomic32_set(&ctx->stat_busy, 0);
  if (busy) {
    notice("TX_st20p(%s), busy drop frame %d\n", ctx->ops_name, busy);
  }

  return 0;
}

/* rfc4175 uses packed format */
static size_t tx_st20p_wire_linesize(const struct st20p_tx_ops* ops,
                                     enum st_frame_fmt fmt) {
  return RTE_MAX((size_t)ops->transport_linesize,
                 st_frame_least_linesize(fmt, ops->width, 0));
}

static int tx_st20p_create_transport(struct mtl_main_impl* impl, struct st20p_tx_ctx* ctx,
                                     struct st20p_tx_ops* ops) {
  int idx = ctx->idx;
  struct st20_tx_ops ops_tx;
  st20_tx_handle transport;

  memset(&ops_tx, 0, sizeof(ops_tx));
  ops_tx.name = ops->name;
  ops_tx.priv = ctx;
  ops_tx.num_port = RTE_MIN(ops->port.num_port, MTL_SESSION_PORT_MAX);
  for (int i = 0; i < ops_tx.num_port; i++) {
    memcpy(ops_tx.dip_addr[i], ops->port.dip_addr[i], MTL_IP_ADDR_LEN);
    snprintf(ops_tx.port[i], MTL_PORT_MAX_LEN, "%s", ops->port.port[i]);
    ops_tx.udp_src_port[i] = ops->port.udp_src_port[i];
    ops_tx.udp_port[i] = ops->port.udp_port[i];
  }
  if (ops->flags & ST20P_TX_FLAG_USER_P_MAC) {
    memcpy(&ops_tx.tx_dst_mac[MTL_SESSION_PORT_P][0],
           &ops->tx_dst_mac[MTL_SESSION_PORT_P][0], MTL_MAC_ADDR_LEN);
    ops_tx.flags |= ST20_TX_FLAG_USER_P_MAC;
  }
  if (ops->flags & ST20P_TX_FLAG_USER_R_MAC) {
    memcpy(&ops_tx.tx_dst_mac[MTL_SESSION_PORT_R][0],
           &ops->tx_dst_mac[MTL_SESSION_PORT_R][0], MTL_MAC_ADDR_LEN);
    ops_tx.flags |= ST20_TX_FLAG_USER_R_MAC;
  }
  ops_tx.pacing = ST21_PACING_NARROW;
  ops_tx.start_vrx = ops->start_vrx;
  ops_tx.pad_interval = ops->pad_interval;
  ops_tx.rtp_timestamp_delta_us = ops->rtp_timestamp_delta_us;
  ops_tx.tx_hang_detect_ms = ops->tx_hang_detect_ms;
  ops_tx.width = ops->width;
  ops_tx.height = ops->height;
  ops_tx.fps = ops->fps;
  ops_tx.pacing = ops->transport_pacing;
  ops_tx.packing = ops->transport_packing;
  ops_tx.fmt = ops->transport_fmt;
  ops_tx.interlaced = ops->interlaced;
  ops_tx.linesize = ops->transport_linesize;
  ops_tx.payload_type = ops->port.payload_type;
  ops_tx.ssrc = ops->port.ssrc;
  ops_tx.type = ST20_TYPE_FRAME_LEVEL;
  ops_tx.framebuff_cnt = ops->framebuff_cnt;
  ops_tx.get_next_frame = tx_st20p_next_frame;
  ops_tx.notify_frame_done = tx_st20p_frame_done;
  ops_tx.notify_event = tx_st20p_notify_event;
  if (ctx->derive && ops->flags & ST20P_TX_FLAG_EXT_FRAME)
    ops_tx.flags |= ST20_TX_FLAG_EXT_FRAME;
  if (ops->flags & ST20P_TX_FLAG_USER_PACING) ops_tx.flags |= ST20_TX_FLAG_USER_PACING;
  if (ops->notify_frame_late) ops_tx.notify_frame_late = tx_st20p_notify_frame_late;
  if (ops->flags & ST20P_TX_FLAG_USER_TIMESTAMP)
    ops_tx.flags |= ST20_TX_FLAG_USER_TIMESTAMP;
  if (ops->flags & ST20P_TX_FLAG_ENABLE_VSYNC) ops_tx.flags |= ST20_TX_FLAG_ENABLE_VSYNC;
  if (ops->flags & ST20P_TX_FLAG_ENABLE_STATIC_PAD_P)
    ops_tx.flags |= ST20_TX_FLAG_ENABLE_STATIC_PAD_P;
  if (ops->flags & ST20P_TX_FLAG_ENABLE_RTCP) {
    ops_tx.flags |= ST20_TX_FLAG_ENABLE_RTCP;
    ops_tx.rtcp = ops->rtcp;
  }
  if (ops->flags & ST20P_TX_FLAG_EXACT_USER_PACING)
    ops_tx.flags |= ST20_TX_FLAG_EXACT_USER_PACING;
  if (ops->flags & ST20P_TX_FLAG_RTP_TIMESTAMP_EPOCH)
    ops_tx.flags |= ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH;
  if (ops->flags & ST20P_TX_FLAG_DISABLE_BULK) ops_tx.flags |= ST20_TX_FLAG_DISABLE_BULK;
  if (ops->flags & ST20P_TX_FLAG_FORCE_NUMA) {
    ops_tx.socket_id = ops->socket_id;
    ops_tx.flags |= ST20_TX_FLAG_FORCE_NUMA;
  }

  transport = st20_tx_create(impl, &ops_tx);
  if (!transport) {
    err("%s(%d), transport create fail\n", __func__, idx);
    return -EIO;
  }
  ctx->transport = transport;

  struct st20p_tx_frame* frames = ctx->framebuffs;
  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    if (ctx->derive && ops->flags & ST20P_TX_FLAG_EXT_FRAME) {
      frames[i].dst.addr[0] = NULL;
    } else {
      frames[i].dst.addr[0] = st20_tx_get_framebuffer(transport, i);
    }
    frames[i].dst.fmt = st_frame_fmt_from_transport(ctx->ops.transport_fmt);
    frames[i].dst.interlaced = ops->interlaced;
    frames[i].dst.buffer_size =
        st_frame_size(frames[i].dst.fmt, ops->width, ops->height, ops->interlaced);
    frames[i].dst.data_size = frames[i].dst.buffer_size;
    frames[i].dst.width = ops->width;
    frames[i].dst.height = ops->height;
    frames[i].dst.linesize[0] = tx_st20p_wire_linesize(ops, frames[i].dst.fmt);
    frames[i].dst.priv = &frames[i];

    frames[i].convert_frame.src = &frames[i].src;
    frames[i].convert_frame.dst = &frames[i].dst;
    frames[i].convert_frame.priv = &frames[i];
  }

  return 0;
}

static int tx_st20p_uinit_src_fbs(struct st20p_tx_ctx* ctx) {
  if (ctx->framebuffs) {
    if (!ctx->derive && !(ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME)) {
      /* do not free derived/ext frames */
      for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
        if (ctx->framebuffs[i].src.addr[0]) {
          mt_rte_free(ctx->framebuffs[i].src.addr[0]);
          ctx->framebuffs[i].src.addr[0] = NULL;
        }
      }
    }
    for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
      if (ctx->framebuffs[i].stat != ST20P_TX_FRAME_FREE) {
        warn("%s(%d), frame %u are still in %s\n", __func__, ctx->idx, i,
             tx_st20p_stat_name(ctx->framebuffs[i].stat));
      }
      if (ctx->framebuffs[i].user_meta) {
        mt_rte_free(ctx->framebuffs[i].user_meta);
        ctx->framebuffs[i].user_meta = NULL;
      }
    }
    mt_rte_free(ctx->framebuffs);
    ctx->framebuffs = NULL;
  }

  return 0;
}

static int tx_st20p_init_src_fbs(struct mtl_main_impl* impl, struct st20p_tx_ctx* ctx,
                                 struct st20p_tx_ops* ops) {
  int idx = ctx->idx;
  int soc_id = ctx->socket_id;
  struct st20p_tx_frame* frames;
  void* src = NULL;
  size_t src_size = ctx->src_size;

  ctx->framebuff_cnt = ops->framebuff_cnt;
  frames = mt_rte_zmalloc_socket(sizeof(*frames) * ctx->framebuff_cnt, soc_id);
  if (!frames) {
    err("%s(%d), frames malloc fail\n", __func__, idx);
    return -ENOMEM;
  }
  ctx->framebuffs = frames;

  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    atomic_store_explicit(&frames[i].stat, ST20P_TX_FRAME_FREE, memory_order_relaxed);
    frames[i].idx = i;
    frames[i].src.fmt = ops->input_fmt;
    frames[i].src.interlaced = ops->interlaced;
    frames[i].src.width = ops->width;
    frames[i].src.height = ops->height;
    if (!ctx->derive) { /* when derive, no need to alloc src frames */
      uint8_t planes = st_frame_fmt_planes(frames[i].src.fmt);
      if (ops->flags & ST20P_TX_FLAG_EXT_FRAME) {
        for (uint8_t plane = 0; plane < planes; plane++) {
          frames[i].src.addr[plane] = NULL;
          frames[i].src.iova[plane] = 0;
        }
      } else {
        src = mt_rte_zmalloc_socket(src_size, soc_id);
        if (!src) {
          err("%s(%d), src frame malloc fail at %u\n", __func__, idx, i);
          tx_st20p_uinit_src_fbs(ctx);
          return -ENOMEM;
        }
        frames[i].src.buffer_size = src_size;
        frames[i].src.data_size = src_size;
        /* init plane */
        st_frame_init_plane_single_src(&frames[i].src, src,
                                       mtl_hp_virt2iova(ctx->impl, src));
        /* check plane */
        if (st_frame_sanity_check(&frames[i].src) < 0) {
          err("%s(%d), src frame %d sanity check fail\n", __func__, idx, i);
          tx_st20p_uinit_src_fbs(ctx);
          return -EINVAL;
        }
      }
      frames[i].src.priv = &frames[i];
    }
    /* init user meta */
    frames[i].user_meta_buffer_size =
        impl->pkt_udp_suggest_max_size - sizeof(struct st20_rfc4175_rtp_hdr);
    frames[i].user_meta = mt_rte_zmalloc_socket(frames[i].user_meta_buffer_size, soc_id);
    if (!frames[i].user_meta) {
      err("%s(%d), user_meta malloc %" PRIu64 " fail at %d\n", __func__, idx,
          frames[i].user_meta_buffer_size, i);
      tx_st20p_uinit_src_fbs(ctx);
      return -ENOMEM;
    }
  }
  info("%s(%d), size %" PRIu64 " fmt %d with %u frames\n", __func__, idx, src_size,
       ops->transport_fmt, ctx->framebuff_cnt);
  return 0;
}

static int tx_st20p_get_converter(struct mtl_main_impl* impl, struct st20p_tx_ctx* ctx,
                                  struct st20p_tx_ops* ops) {
  int idx = ctx->idx;
  struct st20_get_converter_request req;

  memset(&req, 0, sizeof(req));
  req.device = ops->device;
  req.req.width = ops->width;
  req.req.height = ops->height;
  req.req.fps = ops->fps;
  req.req.interlaced = ops->interlaced;
  req.req.input_fmt = ops->input_fmt;
  req.req.output_fmt = st_frame_fmt_from_transport(ops->transport_fmt);
  req.req.framebuff_cnt = ops->framebuff_cnt;
  req.priv = ctx;
  req.get_frame = tx_st20p_convert_get_frame;
  req.put_frame = tx_st20p_convert_put_frame;
  req.dump = tx_st20p_convert_dump;

  struct st20_convert_session_impl* convert_impl = st20_get_converter(impl, &req);
  if (req.device == ST_PLUGIN_DEVICE_TEST_INTERNAL || !convert_impl) {
    struct st_frame_converter* converter = NULL;
    converter = mt_rte_zmalloc_socket(sizeof(*converter), ctx->socket_id);
    if (!converter) {
      err("%s, converter malloc fail\n", __func__);
      return -ENOMEM;
    }
    memset(converter, 0, sizeof(*converter));
    if (st_frame_get_converter(req.req.input_fmt, req.req.output_fmt, converter) < 0) {
      err("%s, get converter fail\n", __func__);
      mt_rte_free(converter);
      return -EIO;
    }
    ctx->internal_converter = converter;
    info("%s(%d), use internal converter\n", __func__, idx);
    return 0;
  }
  ctx->convert_impl = convert_impl;

  return 0;
}

static int tx_st20p_init_nt_scratch(struct st20p_tx_ctx* ctx, struct st20p_tx_ops* ops) {
  if (!mt_spr_tuning(ctx->impl) || ops->flags & ST20P_TX_FLAG_DISABLE_NT_CONVERT)
    return 0;
  return st_frame_nt_scratch_init(&ctx->nt_scratch, ctx->internal_converter,
                                  st_frame_fmt_from_transport(ops->transport_fmt),
                                  ops->width, ctx->socket_id);
}

/* allocated once, by the first st20p_tx_convert_block() that holds the scratch claim */
static void tx_st20p_block_scratch(struct st20p_tx_ctx* ctx,
                                   const struct st_frame_converter* converter,
                                   enum st_frame_fmt wire_fmt) {
  struct st_frame_nt_scratch* s = &ctx->nt_scratch;
  struct st_frame_nt_scratch block;
  uint32_t idle = 0;

  if (!atomic_compare_exchange_strong_explicit(&s->busy, &idle, 1, memory_order_acquire,
                                               memory_order_relaxed))
    return;
  if (!s->buf && !ctx->block_scratch_failed) {
    if (st_frame_nt_scratch_init(&block, converter, wire_fmt, ctx->ops.width,
                                 ctx->socket_id) < 0) {
      ctx->block_scratch_failed = true;
      warn("%s(%d), no NT scratch, st20p_tx_convert_block() uses ordinary stores\n",
           __func__, ctx->idx);
    } else {
      s->buf = block.buf;
      s->size = block.size;
    }
  }
  atomic_store_explicit(&s->busy, 0, memory_order_release);
}

static int tx_st20p_stat(void* priv) {
  struct st20p_tx_ctx* ctx = priv;
  struct st20p_tx_frame* framebuff = ctx->framebuffs;
  uint16_t status_counts[ST20P_TX_FRAME_STATUS_MAX] = {0};
  uint16_t wait_release = 0; /* only the app's notify_ext_frame_free is missing */

  if (!ctx->ready) return -EBUSY; /* not ready */

  for (uint16_t j = 0; j < ctx->framebuff_cnt; j++) {
    /* relaxed: concurrent with data-plane stat writes; a torn snapshot only
     * skews the diagnostic counters, never the lock-free protocol. */
    enum st20p_tx_frame_status stat =
        atomic_load_explicit(&framebuff[j].stat, memory_order_relaxed);
    if (stat < ST20P_TX_FRAME_STATUS_MAX) {
      status_counts[stat]++;
    }
    if (atomic_load_explicit(&framebuff[j].hold, memory_order_relaxed) ==
        ST20P_TX_HOLD_USER)
      wait_release++;
  }

  char status_str[256];
  int offset = 0;
  for (uint16_t i = 0; i < ST20P_TX_FRAME_STATUS_MAX; i++) {
    if (status_counts[i] > 0) {
      offset += snprintf(status_str + offset, sizeof(status_str) - offset, "%s:%u ",
                         st20p_tx_frame_stat_name_short[i], status_counts[i]);
    }
  }
  dbg("TX_st20p(%d,%s), framebuffer queue: %s\n", ctx->idx, ctx->ops_name, status_str);
  /* all slots: a stall, not an app that releases a bit later */
  if (wait_release == ctx->framebuff_cnt)
    warn("TX_st20p(%d), all %u frames wait for st20p_tx_notify_ext_frame_free\n",
         ctx->idx, wait_release);

  notice("TX_st20p(%d), frame get try %d succ %d, put %d, drop %d\n", ctx->idx,
         ctx->stat_get_frame_try, ctx->stat_get_frame_succ, ctx->stat_put_frame,
         ctx->stat_drop_frame);
  ctx->stat_get_frame_try = 0;
  ctx->stat_get_frame_succ = 0;
  ctx->stat_put_frame = 0;
  ctx->stat_drop_frame = 0;

  return 0;
}

static int tx_st20p_usdt_dump_frame(struct st20p_tx_ctx* ctx, struct st_frame* frame) {
  int idx = ctx->idx;
  struct mtl_main_impl* impl = ctx->impl;
  int fd;
  char usdt_dump_path[64];
  struct st20p_tx_ops* ops = &ctx->ops;
  uint64_t tsc_s = mt_get_tsc(impl);

  snprintf(usdt_dump_path, sizeof(usdt_dump_path),
           "imtl_usdt_st20ptx_s%d_%d_%d_XXXXXX.yuv", idx, ops->width, ops->height);
  fd = mt_mkstemps(usdt_dump_path, strlen(".yuv"));
  if (fd < 0) {
    err("%s(%d), mkstemps %s fail %d\n", __func__, idx, usdt_dump_path, fd);
    return fd;
  }

  /* write frame to dump file */
  ssize_t n = 0;
  uint8_t planes = st_frame_fmt_planes(frame->fmt);
  uint32_t h = st_frame_data_height(frame);
  for (uint8_t plane = 0; plane < planes; plane++) {
    n += write(fd, frame->addr[plane], frame->linesize[plane] * h);
  }
  MT_USDT_ST20P_TX_FRAME_DUMP(idx, usdt_dump_path, frame->addr[0], n);

  info("%s(%d), write %" PRIu64 " to %s(fd:%d), time %fms\n", __func__, idx, n,
       usdt_dump_path, fd, (float)(mt_get_tsc(impl) - tsc_s) / NS_PER_MS);
  close(fd);
  return 0;
}

/* the frames that the transport did not take yet; st20_tx_free() sends those it took */
static int tx_st20p_frames_waiting(void* priv) {
  struct st20p_tx_ctx* ctx = priv;
  int waiting = 0;

  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    enum st20p_tx_frame_status stat =
        atomic_load_explicit(&ctx->framebuffs[i].stat, memory_order_acquire);
    if (stat == ST20P_TX_FRAME_FREE || stat == ST20P_TX_FRAME_IN_TRANSMITTING ||
        stat == ST20P_TX_FRAME_DROPPED)
      continue;
    dbg("%s(%d), frame %u is still in %s\n", __func__, ctx->idx, i,
        tx_st20p_stat_name(stat));
    waiting++;
  }
  return waiting;
}

static void tx_st20p_framebuffs_flush(struct st20p_tx_ctx* ctx) {
  struct st_tx_video_session_impl* s = ctx->transport->impl;

  st_tx_wait_taken(ctx->impl, ctx->transport->sch, (uint64_t)s->pacing.frame_time,
                   tx_st20p_frames_waiting, ctx, &s->free_deadline_ns);
}

/* st20p_tx_get_block_wait inlined into st20p_tx_get_frame; see mt_handle_guard.h */

struct st_frame* st20p_tx_get_frame(st20p_tx_handle handle) {
  struct st20p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st20p_tx_frame* framebuff;
  struct st_frame* frame = NULL;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, NULL);

  if (!ctx->ready) goto out; /* not ready */

  ctx->stat_get_frame_try++;

  /* Claim FREE->IN_USER. tx_st20p_claim_available() retries across the ring
   * on a lost CAS race, so it only returns NULL once every slot has actually
   * been checked -- unlike a scan-then-single-CAS-attempt, which could give up
   * even while other FREE frames remain (spurious failure under contention). */
  framebuff = tx_st20p_claim_available(ctx, ST20P_TX_FRAME_FREE, ST20P_TX_FRAME_IN_USER);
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
          tx_st20p_claim_available(ctx, ST20P_TX_FRAME_FREE, ST20P_TX_FRAME_IN_USER);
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
        atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_FREE,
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
      atomic_fetch_add_explicit(&ctx->framebuff_sequence_number, 1, memory_order_relaxed);

  dbg("%s(%d), frame %u succ\n", __func__, idx, framebuff->idx);
  frame = tx_st20p_user_frame(ctx, framebuff);
  if (ctx->ops.interlaced) { /* init second_field but user still can customize */
    frame->second_field = ctx->second_field;
    ctx->second_field = ctx->second_field ? false : true;
  }
  frame->user_meta = NULL;
  frame->user_meta_size = 0;
  ctx->stat_get_frame_succ++;
  MT_USDT_ST20P_TX_FRAME_GET(idx, framebuff->idx, frame->addr[0]);
out:
  MT_HANDLE_RELEASE(ctx);
  return frame;
}

int st20p_tx_put_frame(st20p_tx_handle handle, struct st_frame* frame) {
  struct st20p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st20p_tx_frame* framebuff = frame->priv;
  uint16_t producer_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  if (ST20P_TX_FRAME_IN_USER !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, producer_idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
    ret = -EIO;
    goto out;
  }

  if (ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME) {
    err("%s(%d), EXT_FRAME flag enabled, use st20p_tx_put_ext_frame instead\n", __func__,
        idx);
    ret = -EIO;
    goto out;
  }

  framebuff->user_meta_data_size = 0;
  if (frame->user_meta) {
    if (frame->user_meta_size > framebuff->user_meta_buffer_size) {
      err("%s(%d), frame %u user meta size %" PRId64 " too large\n", __func__, idx,
          producer_idx, frame->user_meta_size);
      atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_FREE, memory_order_release);
      tx_st20p_notify_frame_available(ctx);
      ret = -EIO;
      goto out;
    }

    /* copy user meta to framebuff user_meta */
    mt_memcpy(framebuff->user_meta, frame->user_meta, frame->user_meta_size);
    framebuff->user_meta_data_size = frame->user_meta_size;
  }

  if (ctx->ops.interlaced) { /* update second_field */
    framebuff->dst.second_field = framebuff->src.second_field = frame->second_field;
  }

  if (ctx->internal_converter) { /* convert internal */
    st_frame_convert_nt(ctx->internal_converter, &ctx->nt_scratch, &framebuff->src,
                        &framebuff->dst);
    tx_st20p_hold(ctx, framebuff);
    st_tx_media_ready(ctx->impl, &ctx->media, &framebuff->media);
    atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_CONVERTED,
                          memory_order_release);
  } else if (ctx->derive) {
    st_tx_media_ready(ctx->impl, &ctx->media, &framebuff->media);
    atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_CONVERTED,
                          memory_order_release);
  } else {
    atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_READY, memory_order_release);
    st20_convert_notify_frame_ready(ctx->convert_impl);
  }
  ctx->stat_put_frame++;

  /* The USDT argument macros do arithmetic on what they are handed, which clang
   * refuses on an _Atomic operand, so read the state out first. */
  uint32_t usdt_stat = atomic_load_explicit(&framebuff->stat, memory_order_relaxed);
  MT_USDT_ST20P_TX_FRAME_PUT(idx, framebuff->idx, frame->addr[0], usdt_stat);
  /* check if dump USDT enabled */
  if (MT_USDT_ST20P_TX_FRAME_DUMP_ENABLED()) {
    int period = st_frame_rate(ctx->ops.fps) * 5; /* dump every 5s now */
    if ((ctx->usdt_frame_cnt % period) == (period / 2)) {
      tx_st20p_usdt_dump_frame(ctx, frame);
    }
    ctx->usdt_frame_cnt++;
  } else {
    ctx->usdt_frame_cnt = 0;
  }
  dbg("%s(%d), frame %u succ\n", __func__, idx, producer_idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_put_frame_abort(st20p_tx_handle handle, struct st_frame* frame) {
  struct st20p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st20p_tx_frame* framebuff = frame->priv;
  uint16_t producer_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD_CLOSING(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  if (ST20P_TX_FRAME_IN_USER !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, producer_idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
    ret = -EIO;
    goto out;
  }

  atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_FREE, memory_order_release);
  ctx->stat_drop_frame++;
  atomic_fetch_add_explicit(&ctx->stat_frames_dropped, 1, memory_order_relaxed);
  tx_st20p_notify_frame_available(ctx);
  dbg("%s(%d), frame %u aborted\n", __func__, idx, producer_idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_put_ext_frame(st20p_tx_handle handle, struct st_frame* frame,
                           struct st_ext_frame* ext_frame) {
  struct st20p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st20p_tx_frame* framebuff = frame->priv;
  uint16_t producer_idx = framebuff->idx;
  int ret = 0;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  if (!(ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME)) {
    err("%s(%d), EXT_FRAME flag not enabled\n", __func__, idx);
    ret = -EIO;
    goto out;
  }

  if (ST20P_TX_FRAME_IN_USER !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, producer_idx,
        (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
    ret = -EIO;
    goto out;
  }

  if (ctx->ops.interlaced) { /* update second_field */
    framebuff->dst.second_field = framebuff->src.second_field = frame->second_field;
  }

  uint8_t planes = st_frame_fmt_planes(framebuff->src.fmt);
  if (ctx->derive) {
    struct st20_ext_frame trans_ext_frame;
    trans_ext_frame.buf_addr = ext_frame->addr[0];
    trans_ext_frame.buf_iova = ext_frame->iova[0];
    trans_ext_frame.buf_len = ext_frame->size;
    ret = st20_tx_set_ext_frame(ctx->transport, producer_idx, &trans_ext_frame);
    if (ret < 0) {
      err("%s, set ext framebuffer fail %d fb_idx %d\n", __func__, ret, producer_idx);
      ret = -EIO;
      goto out;
    }
    framebuff->dst.addr[0] = ext_frame->addr[0];
    framebuff->dst.iova[0] = ext_frame->iova[0];
    framebuff->dst.opaque = ext_frame->opaque;
    framebuff->dst.flags |= ST_FRAME_FLAG_EXT_BUF;
    atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_CONVERTED,
                          memory_order_release);
  } else {
    for (int plane = 0; plane < planes; plane++) {
      framebuff->src.addr[plane] = ext_frame->addr[plane];
      framebuff->src.iova[plane] = ext_frame->iova[plane];
      framebuff->src.linesize[plane] = ext_frame->linesize[plane];
    }
    framebuff->src.data_size = framebuff->src.buffer_size = ext_frame->size;
    framebuff->src.opaque = ext_frame->opaque;
    framebuff->src.flags |= ST_FRAME_FLAG_EXT_BUF;
    ret = st_frame_sanity_check(&framebuff->src);
    if (ret < 0) {
      err("%s, ext framebuffer sanity check fail %d fb_idx %d\n", __func__, ret,
          producer_idx);
      ret = -EIO;
      goto out;
    }
    if (ctx->internal_converter) { /* convert internal */
      st_frame_convert_nt(ctx->internal_converter, &ctx->nt_scratch, &framebuff->src,
                          &framebuff->dst);
      tx_st20p_hold(ctx, framebuff);
      if (ctx->ops.notify_frame_done && !framebuff->frame_done_cb_called) {
        /* Before CONVERTED: the tasklet's frame_done() must see it set. */
        framebuff->frame_done_cb_called = true;
        ctx->ops.notify_frame_done(ctx->ops.priv, &framebuff->src);
      }
      atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_CONVERTED,
                            memory_order_release);
    } else {
      atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_READY, memory_order_release);
      st20_convert_notify_frame_ready(ctx->convert_impl);
    }
  }
  ctx->stat_put_frame++;

  /* The USDT argument macros do arithmetic on what they are handed, which clang
   * refuses on an _Atomic operand, so read the state out first. */
  uint32_t usdt_stat = atomic_load_explicit(&framebuff->stat, memory_order_relaxed);
  MT_USDT_ST20P_TX_FRAME_PUT(idx, framebuff->idx, frame->addr[0], usdt_stat);
  /* check if dump USDT enabled */
  if (MT_USDT_ST20P_TX_FRAME_DUMP_ENABLED()) {
    int period = st_frame_rate(ctx->ops.fps) * 5; /* dump every 5s now */
    if ((ctx->usdt_frame_cnt % period) == (period / 2)) {
      tx_st20p_usdt_dump_frame(ctx, frame);
    }
    ctx->usdt_frame_cnt++;
  } else {
    ctx->usdt_frame_cnt = 0;
  }

  dbg("%s(%d), frame %u succ\n", __func__, idx, producer_idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_convert_block(st20p_tx_handle handle, struct st_frame* frame,
                           const struct st_frame* src_block, uint32_t dst_line,
                           uint32_t nb_lines) {
  struct st20p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st20p_tx_frame* framebuff;
  struct st_frame_converter converter;
  struct st_frame src, dst;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  if (!ctx->derive || ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME) {
    err("%s(%d), only for a session that converts nothing, without ext frame\n", __func__,
        idx);
    ret = -EIO;
    goto out;
  }
  /* priv is app-visible: it must be one of the session's own frames before any use */
  framebuff = frame ? frame->priv : NULL;
  uintptr_t off = (uintptr_t)framebuff - (uintptr_t)ctx->framebuffs;
  if (!framebuff || (uintptr_t)framebuff < (uintptr_t)ctx->framebuffs ||
      off >= sizeof(*framebuff) * ctx->framebuff_cnt || off % sizeof(*framebuff) ||
      framebuff != &ctx->framebuffs[framebuff->idx]) {
    err("%s(%d), not a frame of this session\n", __func__, idx);
    ret = -EINVAL;
    goto out;
  }
  /* the frame struct is the app's to edit: take the geometry from the session */
  const uint32_t width = ctx->ops.width;
  const uint32_t data_height =
      ctx->ops.interlaced ? ctx->ops.height / 2 : ctx->ops.height;
  const enum st_frame_fmt wire_fmt = st_frame_fmt_from_transport(ctx->ops.transport_fmt);
  if (!src_block || src_block->width != width || !nb_lines || dst_line >= data_height ||
      nb_lines > data_height - dst_line) {
    err("%s(%d), invalid block or lines %u+%u\n", __func__, idx, dst_line, nb_lines);
    ret = -EINVAL;
    goto out;
  }
  if (ST20P_TX_FRAME_IN_USER !=
      atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
    err("%s(%d), frame %u not in user\n", __func__, idx, framebuff->idx);
    ret = -EIO;
    goto out;
  }
  if (st_frame_get_converter(src_block->fmt, wire_fmt, &converter) < 0) {
    ret = -ENOTSUP; /* st_frame_get_converter() logged it */
    goto out;
  }
  if (!st_frame_nt_supported(&converter, width)) {
    err("%s(%d), source fmt %s at width %u not supported\n", __func__, idx,
        st_frame_fmt_name(src_block->fmt), width);
    ret = -ENOTSUP;
    goto out;
  }
  for (uint8_t plane = 0; plane < st_frame_fmt_planes(src_block->fmt); plane++) {
    if (!src_block->addr[plane] ||
        src_block->linesize[plane] <
            st_frame_least_linesize(src_block->fmt, width, plane)) {
      err("%s(%d), invalid plane %u of the block\n", __func__, idx, plane);
      ret = -EINVAL;
      goto out;
    }
  }
  uint8_t* wire_addr = st20_tx_get_framebuffer(ctx->transport, framebuff->idx);
  if (!wire_addr) {
    err("%s(%d), no transport frame %u\n", __func__, idx, framebuff->idx);
    ret = -EIO;
    goto out;
  }
  const size_t wire_linesize = tx_st20p_wire_linesize(&ctx->ops, wire_fmt);

  src = *src_block;
  dst = framebuff->dst;
  src.interlaced = dst.interlaced = false;
  src.height = dst.height = nb_lines;
  dst.fmt = wire_fmt;
  dst.width = width;
  dst.linesize[0] = wire_linesize;
  dst.addr[0] = wire_addr + wire_linesize * dst_line;
  if (!ctx->nt_scratch.buf && !ctx->block_scratch_failed && mt_spr_tuning(ctx->impl) &&
      !(ctx->ops.flags & ST20P_TX_FLAG_DISABLE_NT_CONVERT))
    tx_st20p_block_scratch(ctx, &converter, wire_fmt);
  ret = st_frame_convert_nt(&converter, &ctx->nt_scratch, &src, &dst);
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_notify_ext_frame_free(st20p_tx_handle handle, struct st_frame* frame) {
  struct st20p_tx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st20p_tx_frame* framebuff = frame->priv;
  int ret;

  MT_HANDLE_GUARD_CLOSING(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);
  MTL_MAY_UNUSED(idx);

  if (!(ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE)) {
    /* Two-phase release not enabled. Silently succeed for unconditional callers. */
    ret = 0;
    goto out;
  }

  if (ctx->derive) {
    if (ST20P_TX_FRAME_IN_USER !=
        atomic_load_explicit(&framebuff->stat, memory_order_acquire)) {
      err("%s(%d), frame %u not in_user (stat %d)\n", __func__, idx, framebuff->idx,
          (int)atomic_load_explicit(&framebuff->stat, memory_order_relaxed));
      ret = -EIO;
      goto out;
    }
  } else {
    uint32_t hold = atomic_fetch_and_explicit(
        &framebuff->hold, ~(uint32_t)ST20P_TX_HOLD_USER, memory_order_acq_rel);
    if (!(hold & ST20P_TX_HOLD_USER)) {
      err("%s(%d), frame %u not held, released twice?\n", __func__, idx, framebuff->idx);
      ret = -EIO;
      goto out;
    }
    if (hold & ST20P_TX_HOLD_TRANSPORT) {
      dbg("%s(%d), frame %u free after transmit\n", __func__, idx, framebuff->idx);
      ret = 0;
      goto out;
    }
  }
  atomic_store_explicit(&framebuff->stat, ST20P_TX_FRAME_FREE, memory_order_release);

  tx_st20p_notify_frame_available(ctx);

  dbg("%s(%d), frame %u succ\n", __func__, idx, framebuff->idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

st20p_tx_handle st20p_tx_create_media(mtl_handle mt, struct st20p_tx_ops* ops,
                                      const struct st_tx_media* media) {
  const char* const func = "st20p_tx_create"; /* in the log: what programs call */
  static int st20p_tx_idx;
  struct mtl_main_impl* impl = mt;
  struct st20p_tx_ctx* ctx;
  int ret;
  int idx = st20p_tx_idx;
  size_t src_size;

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

  src_size = st_frame_size(ops->input_fmt, ops->width, ops->height, ops->interlaced);
  if (!src_size) {
    err("%s(%d), get src size fail\n", func, idx);
    return NULL;
  }

  uint64_t frame_period_ns;
  ret = st_frame_period_ns(ops->fps, &frame_period_ns);
  if (ret < 0) {
    err("%s(%d), invalid fps %d\n", func, idx, ops->fps);
    return NULL;
  }

  enum mtl_port port = mt_port_by_name(impl, ops->port.port[MTL_SESSION_PORT_P]);
  if (port >= MTL_PORT_MAX) return NULL;
  int socket = mt_socket_id(impl, port);

  if (ops->flags & ST20P_TX_FLAG_FORCE_NUMA) {
    socket = ops->socket_id;
    info("%s, ST20P_TX_FLAG_FORCE_NUMA to socket %d\n", func, socket);
  }

  ctx = mt_rte_zmalloc_socket(sizeof(*ctx), socket);
  if (!ctx) {
    err("%s, ctx malloc fail on socket %d\n", func, socket);
    return NULL;
  }

  ctx->idx = idx;
  ctx->socket_id = socket;
  ctx->ready = false;
  ctx->derive = st_frame_fmt_equal_transport(ops->input_fmt, ops->transport_fmt);
  ctx->impl = impl;
  ctx->type = MT_ST20_HANDLE_PIPELINE_TX;
  ctx->wake_on_destroy = (void (*)(void*))tx_st20p_block_wake;
  ctx->src_size = src_size;
  ctx->frame_period_ns = frame_period_ns;
  rte_atomic32_set(&ctx->stat_convert_fail, 0);
  rte_atomic32_set(&ctx->stat_busy, 0);

  mt_pthread_mutex_init(&ctx->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&ctx->block_wake_cond);
  ctx->block_timeout_ns = NS_PER_S;
  if (ops->flags & ST20P_TX_FLAG_BLOCK_GET) {
    ctx->block_get = true;
  }

  /* copy ops */
  if (ops->name) {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "%s", ops->name);
  } else {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "ST20P_TX_%d", idx);
  }
  ctx->ops = *ops;
  if (media) ctx->media = *media;

  /* get one suitable convert device */
  if (!ctx->derive) {
    ret = tx_st20p_get_converter(impl, ctx, ops);
    if (ret < 0) {
      err("%s(%d), get converter fail %d\n", func, idx, ret);
      st20p_tx_free(ctx);
      return NULL;
    }
    if (ops->flags & ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE)
      info(
          "%s(%d), manual release with a converter, each frame needs "
          "st20p_tx_notify_ext_frame_free\n",
          func, idx);
  }

  ret = tx_st20p_init_nt_scratch(ctx, ops);
  if (ret < 0) {
    err("%s(%d), init nt scratch fail %d\n", func, idx, ret);
    st20p_tx_free(ctx);
    return NULL;
  }

  /* init fbs */
  ret = tx_st20p_init_src_fbs(impl, ctx, ops);
  if (ret < 0) {
    err("%s(%d), init fbs fail %d\n", func, idx, ret);
    st20p_tx_free(ctx);
    return NULL;
  }

  /* crete transport handle */
  ret = tx_st20p_create_transport(impl, ctx, ops);
  if (ret < 0) {
    err("%s(%d), create transport fail\n", func, idx);
    st20p_tx_free(ctx);
    return NULL;
  }

  /* all ready now */
  ctx->ready = true;
  notice("%s(%d), transport fmt %s, input fmt: %s, flags 0x%x\n", func, idx,
         st20_fmt_name(ops->transport_fmt), st_frame_fmt_name(ops->input_fmt),
         ops->flags);
  st20p_tx_idx++;

  /* notify app can get frame */
  if (!ctx->block_get) tx_st20p_notify_frame_available(ctx);

  mt_stat_register(impl, tx_st20p_stat, ctx, ctx->ops_name);

  return ctx;
}

st20p_tx_handle st20p_tx_create(mtl_handle mt, struct st20p_tx_ops* ops) {
  return st20p_tx_create_media(mt, ops, NULL);
}

struct st_tx_media_frame* st20p_tx_media_frame(void* pipe_frame) {
  struct st20p_tx_frame* framebuff = ((struct st_frame*)pipe_frame)->priv;
  return &framebuff->media;
}

void st20p_tx_media_status(st20p_tx_handle pipe, struct st_media_status* m) {
  const struct st_tx_video_session_impl* s =
      ((struct st20p_tx_ctx*)pipe)->transport->impl;
  st_tx_media_ports(&s->port_user_stats.common, m);
  for (int i = 0; i < s->ops.num_port; i++)
    m->hung[i] = ST_MEDIA_READ(s->tx_link[i].hung);
}

bool st20p_tx_idle(st20p_tx_handle handle) {
  struct st20p_tx_ctx* ctx = handle;

  /* before the session: a frame goes from the pipeline to it */
  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    uint32_t stat = atomic_load_explicit(&ctx->framebuffs[i].stat, memory_order_acquire);
    if (stat == ST20P_TX_FRAME_READY || stat == ST20P_TX_FRAME_IN_CONVERTING ||
        stat == ST20P_TX_FRAME_CONVERTED)
      return false;
  }
  return st_tx_video_session_idle(ctx->transport->impl);
}

int st20p_tx_drop_at_free(st20p_tx_handle handle) {
  struct st20p_tx_ctx* ctx = handle;

  st_tx_drop_at_free(&ctx->transport->impl->free_deadline_ns);
  return tx_st20p_frames_waiting(ctx);
}

int st20p_tx_free(st20p_tx_handle handle) {
  struct st20p_tx_ctx* ctx = handle;
  struct mtl_main_impl* impl = ctx->impl;
  struct st_tx_video_session_handle_impl* transport = ctx->transport;

  /* the transport would refuse and stay attached to the ctx freed below */
  if (ctx->type == MT_ST20_HANDLE_PIPELINE_TX && transport &&
      mt_sch_on_own_thread(transport->sch)) {
    warn("%s(%d), not from a callback of its scheduler\n", __func__, ctx->idx);
    return -EBUSY;
  }

  int _gd = mt_handle_begin_destroy(&ctx->lc_destroying, &ctx->type,
                                    MT_ST20_HANDLE_PIPELINE_TX);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s(%d), invalid type %d\n", __func__, ctx->idx, ctx->type);
    return _gd;
  }
  if (ctx->wake_on_destroy) ctx->wake_on_destroy(ctx);
  mt_handle_drain(&ctx->lc_refcnt);

  notice("%s(%d), start\n", __func__, ctx->idx);

  if (ctx->framebuffs && ctx->transport) tx_st20p_framebuffs_flush(ctx);
  mt_handle_begin_destroy(&ctx->lc_convert_destroying, &ctx->type,
                          MT_ST20_HANDLE_PIPELINE_TX);
  mt_handle_drain(&ctx->lc_convert_refcnt);

  if (ctx->ready) {
    mt_stat_unregister(impl, tx_st20p_stat, ctx);
  }

  if (ctx->convert_impl) {
    st20_put_converter(impl, ctx->convert_impl);
    ctx->convert_impl = NULL;
  }

  if (ctx->internal_converter) {
    mt_rte_free(ctx->internal_converter);
    ctx->internal_converter = NULL;
  }

  st_frame_nt_scratch_uinit(&ctx->nt_scratch);

  if (ctx->transport) {
    st20_tx_free(ctx->transport);
    ctx->transport = NULL;
  }

  mt_handle_end(&ctx->lc_destroying, &ctx->lc_refcnt);
  tx_st20p_uinit_src_fbs(ctx);

  mt_pthread_mutex_destroy(&ctx->block_wake_mutex);
  mt_pthread_cond_destroy(&ctx->block_wake_cond);
  notice("%s(%d), succ\n", __func__, ctx->idx);
  mt_rte_free(ctx);

  return 0;
}

void* st20p_tx_get_fb_addr(st20p_tx_handle handle, uint16_t idx) {
  struct st20p_tx_ctx* ctx = handle;
  int cidx = ctx->idx;
  void* ret_addr = NULL;

  MT_HANDLE_GUARD_CLOSING(ctx, MT_ST20_HANDLE_PIPELINE_TX, NULL);

  if (idx >= ctx->framebuff_cnt) {
    err("%s, invalid idx %d, should be in range [0, %d]\n", __func__, cidx,
        ctx->framebuff_cnt);
    goto out;
  }

  if (ctx->ops.flags & ST20P_TX_FLAG_EXT_FRAME) {
    err("%s(%d), not known as EXT_FRAME flag enabled\n", __func__, cidx);
    goto out;
  }

  ret_addr = tx_st20p_user_frame(ctx, &ctx->framebuffs[idx])->addr[0];
out:
  MT_HANDLE_RELEASE(ctx);
  return ret_addr;
}

size_t st20p_tx_frame_size(st20p_tx_handle handle) {
  struct st20p_tx_ctx* ctx = handle;
  size_t ret;

  MT_HANDLE_GUARD_CLOSING(ctx, MT_ST20_HANDLE_PIPELINE_TX, 0);

  ret = ctx->src_size;
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_get_sch_idx(st20p_tx_handle handle) {
  struct st20p_tx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  ret = st20_tx_get_sch_idx(ctx->transport);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_get_pacing_params(st20p_tx_handle handle, double* tr_offset_ns,
                               double* trs_ns, uint32_t* vrx_pkts) {
  struct st20p_tx_ctx* ctx = handle;
  int ret;

  if (!handle) {
    err("%s, invalid handle %p\n", __func__, handle);
    return -EINVAL;
  }
  ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EINVAL);

  ret = st20_tx_get_pacing_params(ctx->transport, tr_offset_ns, trs_ns, vrx_pkts);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_get_session_stats(st20p_tx_handle handle, struct st20_tx_user_stats* stats) {
  struct st20p_tx_ctx* ctx = handle;
  int ret;

  if (!handle || !stats) {
    err("%s, invalid handle %p or stats %p\n", __func__, handle, stats);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  ret = st20_tx_get_session_stats(ctx->transport, stats);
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

int st20p_tx_reset_session_stats(st20p_tx_handle handle) {
  struct st20p_tx_ctx* ctx = handle;
  int ret;

  if (!handle) {
    err("%s, invalid handle %p\n", __func__, handle);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  ret = st20_tx_reset_session_stats(ctx->transport);
  if (!ret) {
    atomic_store_explicit(&ctx->stat_frames_sent, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx->stat_frames_dropped, 0, memory_order_relaxed);
  }
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_update_destination(st20p_tx_handle handle, struct st_tx_dest_info* dst) {
  struct st20p_tx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  ret = st20_tx_update_destination(ctx->transport, dst);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st20p_tx_wake_block(st20p_tx_handle handle) {
  struct st20p_tx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  if (ctx->block_get) {
    mt_pthread_mutex_lock(&ctx->block_wake_mutex);
    ctx->wake_block_cnt++;
    mt_pthread_cond_signal(&ctx->block_wake_cond);
    mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
  }

  MT_HANDLE_RELEASE(ctx);
  return 0;
}

int st20p_tx_set_block_timeout(st20p_tx_handle handle, uint64_t timedwait_ns) {
  struct st20p_tx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST20_HANDLE_PIPELINE_TX, -EIO);

  atomic_store_explicit(&ctx->block_timeout_ns, timedwait_ns, memory_order_relaxed);
  MT_HANDLE_RELEASE(ctx);
  return 0;
}