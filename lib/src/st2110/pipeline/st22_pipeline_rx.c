/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st22_pipeline_rx.h"

#include "../../mt_handle_guard.h"
#include "../../mt_log.h"
#include "../st_rx_video_session.h"

static const char* st22p_rx_frame_stat_name[ST22P_RX_FRAME_STATUS_MAX] = {
    "free", "ready", "in_decoding", "decoded", "in_user",
};

static const char* rx_st22p_stat_name(enum st22p_rx_frame_status stat) {
  return st22p_rx_frame_stat_name[stat];
}

static uint16_t rx_st22p_next_idx(struct st22p_rx_ctx* ctx, uint16_t idx) {
  /* point to next */
  uint16_t next_idx = idx;
  next_idx++;
  if (next_idx >= ctx->framebuff_cnt) next_idx = 0;
  return next_idx;
}

static void rx_st22p_block_wake(struct st22p_rx_ctx* ctx) {
  /* notify block */
  mt_pthread_mutex_lock(&ctx->block_wake_mutex);
  ctx->block_wake_pending = true;
  mt_pthread_cond_broadcast(&ctx->block_wake_cond);
  mt_pthread_mutex_unlock(&ctx->block_wake_mutex);
}

static void rx_st22p_decode_block_wake(struct st22p_rx_ctx* ctx) {
  /* notify block */
  mt_pthread_mutex_lock(&ctx->decode_block_wake_mutex);
  ctx->decode_block_wake_pending = true;
  mt_pthread_cond_broadcast(&ctx->decode_block_wake_cond);
  mt_pthread_mutex_unlock(&ctx->decode_block_wake_mutex);
}

/* wake_on_destroy hook: signal both public and plugin-internal block conds so
 * any thread sleeping under our guard observes destroying=1 and bails. */
static void rx_st22p_block_wake_all(struct st22p_rx_ctx* ctx) {
  rx_st22p_block_wake(ctx);
  rx_st22p_decode_block_wake(ctx);
}

static void rx_st22p_decode_notify_frame_ready(struct st22p_rx_ctx* ctx) {
  if (ctx->derive) return; /* no decoder for derive mode */
  /* st22p_rx_free() waits for this ref, then puts the plugin while frames still come */
  MT_HANDLE_GUARD_VOID(ctx, MT_ST22_HANDLE_PIPELINE_RX);

  struct st22_decode_session_impl* decoder = ctx->decode_impl;
  struct st22_decode_dev_impl* dev_impl = decoder->parent;
  struct st22_decoder_dev* dev = &dev_impl->dev;
  st22_decode_priv session = decoder->session;

  if (dev->notify_frame_available) dev->notify_frame_available(session);

  if (ctx->decode_block_get) {
    /* signal only, the waiter claims the frame itself */
    mt_pthread_mutex_lock(&ctx->decode_block_wake_mutex);
    mt_pthread_cond_signal(&ctx->decode_block_wake_cond);
    mt_pthread_mutex_unlock(&ctx->decode_block_wake_mutex);
  }
  MT_HANDLE_RELEASE(ctx);
}

static void rx_st22p_notify_frame_available(struct st22p_rx_ctx* ctx) {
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

static struct st22p_rx_frame* rx_st22p_next_available(
    struct st22p_rx_ctx* ctx, uint16_t idx_start, enum st22p_rx_frame_status desired) {
  uint16_t idx = idx_start;
  struct st22p_rx_frame* framebuff;

  /* check ready frame from idx_start */
  while (1) {
    framebuff = &ctx->framebuffs[idx];
    if (desired == framebuff->stat) {
      /* find one desired */
      return framebuff;
    }
    idx = rx_st22p_next_idx(ctx, idx);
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
static struct st22p_rx_frame* rx_st22p_claim_oldest(struct st22p_rx_ctx* ctx,
                                                    enum st22p_rx_frame_status desired,
                                                    enum st22p_rx_frame_status claimed) {
  struct st22p_rx_frame* framebuff;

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
static void rx_st22p_note_media(struct st22p_rx_ctx* ctx,
                                const struct st22_rx_frame_meta* meta,
                                struct st22p_rx_frame* framebuff) {
  struct st_rx_media_news news = {
      .rtp = meta->rtp_timestamp,
  };

  if (!ctx->media.clock) return;
  st_rx_media_take_video(ctx->impl, &ctx->media, ctx->transport->impl, &news,
                         &framebuff->media);
}

/* ctx->transport is set only once st22_rx_create() returns */
static void rx_st22p_park_frame(struct st22p_rx_ctx* ctx, void* frame) {
  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    void* none = NULL;
    if (atomic_compare_exchange_strong(&ctx->framebuffs[i].parked, &none, frame)) return;
  }
  err("%s(%d), no slot to park frame %p\n", __func__, ctx->idx, frame);
}

/* create and frame_ready both flush; the exchange puts each parked frame back once */
static void rx_st22p_put_parked_frames(struct st22p_rx_ctx* ctx) {
  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    void* frame = atomic_exchange(&ctx->framebuffs[i].parked, NULL);
    if (frame) st22_rx_put_framebuff(ctx->transport, frame);
  }
}

static void rx_st22p_set_ready(struct st22p_rx_ctx* ctx) {
  ctx->ready = true;
  rx_st22p_put_parked_frames(ctx);
}

/* the session puts back a refused complete frame, but an incomplete one is ours */
static int rx_st22p_refuse_frame(struct st22p_rx_ctx* ctx, void* frame,
                                 struct st22_rx_frame_meta* meta, int ret) {
  if (st_is_frame_complete(meta->status)) return ret;

  if (ctx->ready)
    st22_rx_put_framebuff(ctx->transport, frame);
  else
    rx_st22p_park_frame(ctx, frame);
  return ret;
}

static int rx_st22p_frame_ready(void* priv, void* frame,
                                struct st22_rx_frame_meta* meta) {
  struct st22p_rx_ctx* ctx = priv;
  struct st22p_rx_frame* framebuff;
  int ret;

  if (!ctx->ready) return rx_st22p_refuse_frame(ctx, frame, meta, -EBUSY);
  /* a frame parked as create set ready may have missed create's flush */
  if (!ctx->parked_flushed) {
    rx_st22p_put_parked_frames(ctx);
    ctx->parked_flushed = true;
  }

  framebuff =
      rx_st22p_next_available(ctx, ctx->framebuff_producer_idx, ST22P_RX_FRAME_FREE);
  /* not any free frame */
  if (!framebuff) {
    rte_atomic32_inc(&ctx->stat_busy);
    st_rx_media_count(&ctx->media.no_buffer);
    return rx_st22p_refuse_frame(ctx, frame, meta, -EBUSY);
  }

  MT_USDT_ST22P_RX_FRAME_AVAILABLE(ctx->idx, framebuff->idx, frame, meta->rtp_timestamp,
                                   meta->frame_total_size);

  if (ctx->ext_frame) {
    struct st_ext_frame ext_frame;
    memset(&ext_frame, 0x0, sizeof(ext_frame));
    ret = ctx->ops.query_ext_frame(ctx->ops.priv, &ext_frame, meta);
    if (ret < 0) {
      err("%s(%d), query_ext_frame for frame %u fail %d\n", __func__, ctx->idx,
          framebuff->idx, ret);
      return rx_st22p_refuse_frame(ctx, frame, meta, ret);
    }

    uint8_t planes = st_frame_fmt_planes(framebuff->dst.fmt);
    for (int plane = 0; plane < planes; plane++) {
      framebuff->dst.addr[plane] = ext_frame.addr[plane];
      framebuff->dst.iova[plane] = ext_frame.iova[plane];
      framebuff->dst.linesize[plane] = ext_frame.linesize[plane];
    }
    framebuff->dst.data_size = framebuff->dst.buffer_size = ext_frame.size;
    framebuff->dst.opaque = ext_frame.opaque;
    framebuff->dst.flags |= ST_FRAME_FLAG_EXT_BUF;
    ret = st_frame_sanity_check(&framebuff->dst);
    if (ret < 0) {
      err("%s(%d), ext_frame check frame %u fail %d\n", __func__, ctx->idx,
          framebuff->idx, ret);
      return rx_st22p_refuse_frame(ctx, frame, meta, ret);
    }
  }

  framebuff->src.addr[0] = frame;
  framebuff->seq_number = ctx->framebuff_sequence_number++;
  framebuff->src.data_size = meta->frame_total_size;
  framebuff->src.tfmt = meta->tfmt;
  framebuff->src.timestamp = meta->timestamp;
  framebuff->dst.tfmt = meta->tfmt;
  /* set dst timestamp to same as src? */
  framebuff->dst.timestamp = meta->timestamp;
  framebuff->src.rtp_timestamp = framebuff->dst.rtp_timestamp = meta->rtp_timestamp;

  /* if second field */
  framebuff->dst.second_field = framebuff->src.second_field = meta->second_field;

  framebuff->src.pkts_total = framebuff->dst.pkts_total = meta->pkts_total;
  for (enum mtl_session_port s_port = MTL_SESSION_PORT_P; s_port < MTL_SESSION_PORT_MAX;
       s_port++) {
    framebuff->src.pkts_recv[s_port] = framebuff->dst.pkts_recv[s_port] =
        meta->pkts_recv[s_port];
  }
  framebuff->src.status = framebuff->dst.status = meta->status;

  rx_st22p_note_media(ctx, meta, framebuff);
  st_rx_media_count(&ctx->media.ready);

  /* ask app to consume src frame directly for derive mode */
  if (ctx->derive) {
    framebuff->dst = framebuff->src;
    framebuff->stat = ST22P_RX_FRAME_DECODED;
    /* point to next */
    ctx->framebuff_producer_idx = rx_st22p_next_idx(ctx, framebuff->idx);
    rx_st22p_notify_frame_available(ctx);
    return 0;
  }
  framebuff->stat = ST22P_RX_FRAME_READY;
  /* point to next */
  ctx->framebuff_producer_idx = rx_st22p_next_idx(ctx, framebuff->idx);

  dbg("%s(%d), frame %u succ\n", __func__, ctx->idx, framebuff->idx);
  rx_st22p_decode_notify_frame_ready(ctx);

  return 0;
}

static int rx_st22p_notify_event(void* priv, enum st_event event, void* args) {
  struct st22p_rx_ctx* ctx = priv;

  if (ctx->ops.notify_event) {
    ctx->ops.notify_event(ctx->ops.priv, event, args);
  }

  return 0;
}

static int rx_st22p_decode_get_block_wait(struct st22p_rx_ctx* ctx) {
  /* wait on the block cond */
  mt_pthread_mutex_lock(&ctx->decode_block_wake_mutex);
  while (!ctx->decode_block_wake_pending && !ctx->ready &&
         !atomic_load_explicit(&ctx->lc_destroying, memory_order_acquire)) {
    int _ret = mt_pthread_cond_timedwait_ns(&ctx->decode_block_wake_cond,
                                            &ctx->decode_block_wake_mutex,
                                            ctx->decode_block_timeout_ns);
    if (_ret) break;
  }
  ctx->decode_block_wake_pending = false;
  mt_pthread_mutex_unlock(&ctx->decode_block_wake_mutex);
  return 0;
}

static int rx_st22p_decode_wake_block(void* priv) {
  struct st22p_rx_ctx* ctx = priv;

  rx_st22p_decode_block_wake(ctx);
  return 0;
}

static int rx_st22p_decode_set_timeout(void* priv, uint64_t timedwait_ns) {
  struct st22p_rx_ctx* ctx = priv;
  ctx->decode_block_timeout_ns = timedwait_ns;
  return 0;
}

static struct st22_decode_frame_meta* rx_st22p_decode_get_frame(void* priv) {
  struct st22p_rx_ctx* ctx = priv;
  int idx = ctx->idx;
  struct st22p_rx_frame* framebuff;
  struct st22_decode_frame_meta* ret_frame = NULL;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, NULL);

  if (!ctx->ready) {
    dbg("%s(%d), not ready %d\n", __func__, idx, ctx->type);
    if (ctx->decode_block_get) {
      rx_st22p_decode_get_block_wait(ctx);
      if (!ctx->ready) goto out;
    }
    goto out; /* not ready */
  }

  ctx->stat_decode_get_frame_try++;

  /* Claim READY -> IN_DECODING. rx_st22p_claim_oldest() retries across the
   * ring on a lost CAS race, so it only returns NULL once every slot has
   * actually been checked -- unlike a scan-then-single-CAS-attempt, which could
   * give up even while other READY frames remain. */
  framebuff =
      rx_st22p_claim_oldest(ctx, ST22P_RX_FRAME_READY, ST22P_RX_FRAME_IN_DECODING);
  if (!framebuff && ctx->decode_block_get) { /* wait here for block mode */
    struct timespec deadline;
    clock_gettime(MT_THREAD_TIMEDWAIT_CLOCK_ID, &deadline);
    timespec_add_ns(&deadline, ctx->decode_block_timeout_ns);
    mt_pthread_mutex_lock(&ctx->decode_block_wake_mutex);
    while (!ctx->decode_block_wake_pending &&
           !atomic_load_explicit(&ctx->lc_destroying, memory_order_acquire)) {
      framebuff =
          rx_st22p_claim_oldest(ctx, ST22P_RX_FRAME_READY, ST22P_RX_FRAME_IN_DECODING);
      if (framebuff) break;
      int _ret = mt_pthread_cond_timedwait(&ctx->decode_block_wake_cond,
                                           &ctx->decode_block_wake_mutex, &deadline);
      if (_ret) break;
    }
    ctx->decode_block_wake_pending = false;
    mt_pthread_mutex_unlock(&ctx->decode_block_wake_mutex);
    if (!framebuff) {
      if (atomic_load_explicit(&ctx->lc_destroying, memory_order_acquire)) goto out;
      /* get again */
      framebuff =
          rx_st22p_claim_oldest(ctx, ST22P_RX_FRAME_READY, ST22P_RX_FRAME_IN_DECODING);
    }
  }
  /* not any ready frame */
  if (!framebuff) {
    dbg("%s(%d), no ready frame\n", __func__, idx);
    goto out;
  }
  /* only for the dump */
  ctx->framebuff_decode_idx = rx_st22p_next_idx(ctx, framebuff->idx);

  ctx->stat_decode_get_frame_succ++;
  ret_frame = &framebuff->decode_frame;
  MT_USDT_ST22P_RX_DECODE_GET(idx, framebuff->idx, ret_frame->src->addr[0],
                              ret_frame->dst->addr[0], ret_frame->src->data_size);
  dbg("%s(%d), frame %u succ\n", __func__, idx, framebuff->idx);
out:
  MT_HANDLE_RELEASE(ctx);
  return ret_frame;
}

static int rx_st22p_decode_put_frame(void* priv, struct st22_decode_frame_meta* frame,
                                     int result) {
  struct st22p_rx_ctx* ctx = priv;
  int idx = ctx->idx;
  struct st22p_rx_frame* framebuff = frame->priv;
  uint16_t decode_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, -EIO);

  if (ST22P_RX_FRAME_IN_DECODING != framebuff->stat) {
    err("%s(%d), frame %u not in decoding %d\n", __func__, idx, decode_idx,
        framebuff->stat);
    ret = -EIO;
    goto out;
  }

  ctx->stat_decode_put_frame++;
  dbg("%s(%d), frame %u result %d\n", __func__, idx, decode_idx, result);
  if (result < 0) {
    /* free the frame */
    st_rx_media_dropped(&ctx->media, &framebuff->media);
    st_rx_media_count(&ctx->media.codec);
    st22_rx_put_framebuff(ctx->transport, framebuff->src.addr[0]);
    framebuff->stat = ST22P_RX_FRAME_FREE;
    rte_atomic32_inc(&ctx->stat_decode_fail);
  } else {
    framebuff->stat = ST22P_RX_FRAME_DECODED;
    rx_st22p_notify_frame_available(ctx);
  }

  MT_USDT_ST22P_RX_DECODE_PUT(idx, framebuff->idx, frame->src->addr[0],
                              frame->dst->addr[0], result);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

static int rx_st22p_decode_dump(void* priv) {
  struct st22p_rx_ctx* ctx = priv;
  struct st22p_rx_frame* framebuff = ctx->framebuffs;

  if (!ctx->ready) return -EBUSY; /* not ready */

  uint16_t producer_idx = ctx->framebuff_producer_idx;
  uint16_t decode_idx = ctx->framebuff_decode_idx;
  uint16_t consumer_idx = ctx->framebuff_consumer_idx;
  notice("RX_ST22P(%s), p(%d:%s) d(%d:%s) c(%d:%s)\n", ctx->ops_name, producer_idx,
         rx_st22p_stat_name(framebuff[producer_idx].stat), decode_idx,
         rx_st22p_stat_name(framebuff[decode_idx].stat), consumer_idx,
         rx_st22p_stat_name(framebuff[consumer_idx].stat));

  int decode_fail = rte_atomic32_read(&ctx->stat_decode_fail);
  rte_atomic32_set(&ctx->stat_decode_fail, 0);
  if (decode_fail) {
    notice("RX_ST22P(%s), decode fail %d\n", ctx->ops_name, decode_fail);
  }

  int busy = rte_atomic32_read(&ctx->stat_busy);
  rte_atomic32_set(&ctx->stat_busy, 0);
  if (busy) {
    notice("RX_ST22P(%s), busy drop frame %d\n", ctx->ops_name, busy);
  }

  notice("RX_ST22P(%s), frame get try %d succ %d, put %d\n", ctx->ops_name,
         ctx->stat_get_frame_try, ctx->stat_get_frame_succ, ctx->stat_put_frame);
  ctx->stat_get_frame_try = 0;
  ctx->stat_get_frame_succ = 0;
  ctx->stat_put_frame = 0;

  notice("TX_ST22P(%s), decoder get try %d succ %d, put %d\n", ctx->ops_name,
         ctx->stat_decode_get_frame_try, ctx->stat_decode_get_frame_succ,
         ctx->stat_decode_put_frame);
  ctx->stat_decode_get_frame_try = 0;
  ctx->stat_decode_get_frame_succ = 0;
  ctx->stat_decode_put_frame = 0;

  return 0;
}

static int rx_st22p_create_transport(struct mtl_main_impl* impl, struct st22p_rx_ctx* ctx,
                                     struct st22p_rx_ops* ops) {
  int idx = ctx->idx;
  struct st22_rx_ops ops_rx;
  st22_rx_handle transport;

  memset(&ops_rx, 0, sizeof(ops_rx));
  ops_rx.name = ops->name;
  ops_rx.priv = ctx;
  ops_rx.num_port = RTE_MIN(ops->port.num_port, MTL_SESSION_PORT_MAX);
  for (int i = 0; i < ops_rx.num_port; i++) {
    memcpy(ops_rx.ip_addr[i], ops->port.ip_addr[i], MTL_IP_ADDR_LEN);
    memcpy(ops_rx.mcast_sip_addr[i], ops->port.mcast_sip_addr[i], MTL_IP_ADDR_LEN);
    snprintf(ops_rx.port[i], MTL_PORT_MAX_LEN, "%s", ops->port.port[i]);
    ops_rx.udp_port[i] = ops->port.udp_port[i];
  }
  if (ops->flags & ST22P_RX_FLAG_DATA_PATH_ONLY)
    ops_rx.flags |= ST22_RX_FLAG_DATA_PATH_ONLY;
  if (ops->flags & ST22P_RX_FLAG_ENABLE_VSYNC) ops_rx.flags |= ST22_RX_FLAG_ENABLE_VSYNC;
  if (ops->flags & ST22P_RX_FLAG_ENABLE_RTCP) {
    ops_rx.flags |= ST22_RX_FLAG_ENABLE_RTCP;
    ops_rx.rtcp = ops->rtcp;
    if (ops->flags & ST22P_RX_FLAG_SIMULATE_PKT_LOSS)
      ops_rx.flags |= ST22_RX_FLAG_SIMULATE_PKT_LOSS;
  }
  if (ops->flags & ST22P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME)
    ops_rx.flags |= ST22_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  if (ops->flags & ST22P_RX_FLAG_FORCE_NUMA) {
    ops_rx.socket_id = ops->socket_id;
    ops_rx.flags |= ST22_RX_FLAG_FORCE_NUMA;
  }
  if (ops->flags & ST22P_RX_FLAG_DISABLE_BOXES)
    ops_rx.flags |= ST22_RX_FLAG_DISABLE_BOXES;
  ops_rx.pacing = ST21_PACING_NARROW;
  ops_rx.width = ops->width;
  ops_rx.height = ops->height;
  ops_rx.fps = ops->fps;
  ops_rx.interlaced = ops->interlaced;
  ops_rx.payload_type = ops->port.payload_type;
  ops_rx.ssrc = ops->port.ssrc;
  ops_rx.type = ST22_TYPE_FRAME_LEVEL;
  ops_rx.pack_type = ops->pack_type;
  ops_rx.framebuff_cnt = ops->framebuff_cnt;
  ops_rx.framebuff_max_size = ctx->max_codestream_size;
  ops_rx.notify_frame_ready = rx_st22p_frame_ready;
  ops_rx.notify_event = rx_st22p_notify_event;

  transport = st22_rx_create(impl, &ops_rx);
  if (!transport) {
    err("%s(%d), transport create fail\n", __func__, idx);
    return -EIO;
  }
  ctx->transport = transport;
  if (ctx->media.clock) transport->impl->media = &ctx->media;

  struct st22p_rx_frame* frames = ctx->framebuffs;
  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    frames[i].src.fmt = ctx->codestream_fmt;
    frames[i].src.buffer_size = ops_rx.framebuff_max_size;
    frames[i].src.data_size = ops_rx.framebuff_max_size;
    frames[i].src.interlaced = ops->interlaced;
    frames[i].src.width = ops->width;
    frames[i].src.height = ops->height;
    frames[i].src.priv = &frames[i];

    frames[i].decode_frame.src = &frames[i].src;
    frames[i].decode_frame.dst = &frames[i].dst;
    frames[i].decode_frame.priv = &frames[i];
  }

  return 0;
}

static int rx_st22p_uinit_dst_fbs(struct st22p_rx_ctx* ctx) {
  if (ctx->framebuffs) {
    if (!ctx->derive && !ctx->ext_frame) {
      for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
        if (ctx->framebuffs[i].dst.addr[0]) {
          mt_rte_free(ctx->framebuffs[i].dst.addr[0]);
          ctx->framebuffs[i].dst.addr[0] = NULL;
        }
      }
    }
    mt_rte_free(ctx->framebuffs);
    ctx->framebuffs = NULL;
  }

  return 0;
}

static int rx_st22p_init_dst_fbs(struct st22p_rx_ctx* ctx, struct st22p_rx_ops* ops) {
  int idx = ctx->idx;
  int soc_id = ctx->socket_id;
  struct st22p_rx_frame* frames;
  void* dst;
  size_t dst_size = ctx->dst_size;

  ctx->framebuff_cnt = ops->framebuff_cnt;
  frames = mt_rte_zmalloc_socket(sizeof(*frames) * ctx->framebuff_cnt, soc_id);
  if (!frames) {
    err("%s(%d), frames malloc fail\n", __func__, idx);
    return -ENOMEM;
  }
  ctx->framebuffs = frames;

  for (uint16_t i = 0; i < ctx->framebuff_cnt; i++) {
    frames[i].stat = ST22P_RX_FRAME_FREE;
    frames[i].idx = i;
    frames[i].dst.fmt = ops->output_fmt;
    frames[i].dst.interlaced = ops->interlaced;
    frames[i].dst.buffer_size = dst_size;
    frames[i].dst.data_size = dst_size;
    frames[i].dst.width = ops->width;
    frames[i].dst.height = ops->height;
    frames[i].dst.priv = &frames[i];

    if (ctx->derive) continue; /* skip the plane init */

    if (ctx->ext_frame) { /* will use ext frame from user */
      uint8_t planes = st_frame_fmt_planes(frames[i].dst.fmt);

      for (uint8_t plane = 0; plane < planes; plane++) {
        frames[i].dst.addr[plane] = NULL;
        frames[i].dst.iova[plane] = 0;
      }
    } else {
      dst = mt_rte_zmalloc_socket(dst_size, soc_id);
      if (!dst) {
        err("%s(%d), src frame malloc fail at %u\n", __func__, idx, i);
        rx_st22p_uinit_dst_fbs(ctx);
        return -ENOMEM;
      }

      /* init plane */
      st_frame_init_plane_single_src(&frames[i].dst, dst,
                                     mtl_hp_virt2iova(ctx->impl, dst));
      /* check plane */
      if (st_frame_sanity_check(&frames[i].dst) < 0) {
        err("%s(%d), dst frame %d sanity check fail\n", __func__, idx, i);
        rx_st22p_uinit_dst_fbs(ctx);
        return -EINVAL;
      }
    }
  }

  info("%s(%d), size %" PRIu64 " fmt %d with %u frames\n", __func__, idx, dst_size,
       ops->output_fmt, ctx->framebuff_cnt);
  return 0;
}

static int rx_st22p_get_decoder(struct mtl_main_impl* impl, struct st22p_rx_ctx* ctx,
                                struct st22p_rx_ops* ops) {
  int idx = ctx->idx;
  struct st22_get_decoder_request req;

  memset(&req, 0, sizeof(req));
  req.device = ops->device;
  req.req.width = ops->width;
  req.req.height = ops->height;
  req.req.fps = ops->fps;
  req.req.output_fmt = ops->output_fmt;
  req.req.input_fmt = ctx->codestream_fmt;
  req.req.framebuff_cnt = ops->framebuff_cnt;
  req.req.codec_thread_cnt = ops->codec_thread_cnt;
  req.req.interlaced = ops->interlaced;
  req.req.socket_id = ctx->socket_id;
  req.priv = ctx;
  req.get_frame = rx_st22p_decode_get_frame;
  req.wake_block = rx_st22p_decode_wake_block;
  req.set_block_timeout = rx_st22p_decode_set_timeout;
  req.put_frame = rx_st22p_decode_put_frame;
  req.dump = rx_st22p_decode_dump;

  struct st22_decode_session_impl* decode_impl = st22_get_decoder(impl, &req);
  if (!decode_impl) {
    err("%s(%d), get decoder fail\n", __func__, idx);
    return -EINVAL;
  }
  ctx->decode_impl = decode_impl;

  if (decode_impl->req.req.resp_flag & ST22_DECODER_RESP_FLAG_BLOCK_GET) {
    ctx->decode_block_get = true;
    info("%s(%d), decoder use block get mode\n", __func__, idx);
  }

  dbg("%s(%d), succ\n", __func__, idx);
  return 0;
}

/* rx_st22p_get_block_wait inlined into st22p_rx_get_frame; see mt_handle_guard.h */

static int rx_st22p_usdt_dump_frame(struct st22p_rx_ctx* ctx, struct st_frame* frame) {
  int idx = ctx->idx;
  struct mtl_main_impl* impl = ctx->impl;
  int fd;
  char usdt_dump_path[64];
  struct st22p_rx_ops* ops = &ctx->ops;
  uint64_t tsc_s = mt_get_tsc(impl);

  snprintf(usdt_dump_path, sizeof(usdt_dump_path),
           "imtl_usdt_st22prx_s%d_%d_%d_XXXXXX.yuv", idx, ops->width, ops->height);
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
  MT_USDT_ST22P_RX_FRAME_DUMP(idx, usdt_dump_path, frame->addr[0], n);

  info("%s(%d), write %" PRIu64 " to %s(fd:%d), time %fms\n", __func__, idx, n,
       usdt_dump_path, fd, (float)(mt_get_tsc(impl) - tsc_s) / NS_PER_MS);
  close(fd);
  return 0;
}

struct st_frame* st22p_rx_get_frame(st22p_rx_handle handle) {
  struct st22p_rx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st22p_rx_frame* framebuff;
  struct st_frame* frame = NULL;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, NULL);

  if (!ctx->ready) goto out; /* not ready */

  ctx->stat_get_frame_try++;

  /* Claim DECODED->IN_USER. rx_st22p_claim_oldest() retries across the ring
   * on a lost CAS race, so it only returns NULL once every slot has actually
   * been checked -- unlike a scan-then-single-CAS-attempt, which could give up
   * even while other DECODED frames remain (spurious failure under contention). */
  framebuff = rx_st22p_claim_oldest(ctx, ST22P_RX_FRAME_DECODED, ST22P_RX_FRAME_IN_USER);
  if (!framebuff && ctx->block_get) {
    struct timespec deadline;
    clock_gettime(MT_THREAD_TIMEDWAIT_CLOCK_ID, &deadline);
    timespec_add_ns(&deadline,
                    atomic_load_explicit(&ctx->block_timeout_ns, memory_order_relaxed));
    mt_pthread_mutex_lock(&ctx->block_wake_mutex);
    while (!ctx->block_wake_pending &&
           !atomic_load_explicit(&ctx->lc_destroying, memory_order_acquire)) {
      framebuff =
          rx_st22p_claim_oldest(ctx, ST22P_RX_FRAME_DECODED, ST22P_RX_FRAME_IN_USER);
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
          rx_st22p_claim_oldest(ctx, ST22P_RX_FRAME_DECODED, ST22P_RX_FRAME_IN_USER);
    }
  }
  /* not any decoded frame */
  if (!framebuff) {
    goto out;
  }
  /* only for the dump */
  ctx->framebuff_consumer_idx = rx_st22p_next_idx(ctx, framebuff->idx);

  dbg("%s(%d), frame %u succ\n", __func__, idx, framebuff->idx);
  ctx->stat_get_frame_succ++;
  frame = &framebuff->dst;
  MT_USDT_ST22P_RX_FRAME_GET(idx, framebuff->idx, frame->addr[0], frame->data_size);
  /* check if dump USDT enabled */
  if (!ctx->derive && MT_USDT_ST22P_RX_FRAME_DUMP_ENABLED()) {
    int period = st_frame_rate(ctx->ops.fps) * 5; /* dump every 5s now */
    if ((ctx->usdt_frame_cnt % period) == (period / 2)) {
      rx_st22p_usdt_dump_frame(ctx, frame);
    }
    ctx->usdt_frame_cnt++;
  } else {
    ctx->usdt_frame_cnt = 0;
  }
out:
  MT_HANDLE_RELEASE(ctx);
  return frame;
}

int st22p_rx_put_frame(st22p_rx_handle handle, struct st_frame* frame) {
  struct st22p_rx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st22p_rx_frame* framebuff = frame->priv;
  uint16_t consumer_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, -EIO);

  if (ST22P_RX_FRAME_IN_USER != framebuff->stat) {
    err("%s(%d), frame %u not in free %d\n", __func__, idx, consumer_idx,
        framebuff->stat);
    ret = -EIO;
    goto out;
  }

  /* free the frame */
  st22_rx_put_framebuff(ctx->transport, framebuff->src.addr[0]);
  framebuff->stat = ST22P_RX_FRAME_FREE;
  ctx->stat_put_frame++;
  dbg("%s(%d), frame %u succ\n", __func__, idx, consumer_idx);
  MT_USDT_ST22P_RX_FRAME_PUT(idx, framebuff->idx, frame->addr[0]);

  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st22p_rx_put_frame_abort(st22p_rx_handle handle, struct st_frame* frame) {
  struct st22p_rx_ctx* ctx = handle;
  int idx = ctx->idx;
  struct st22p_rx_frame* framebuff = frame->priv;
  uint16_t consumer_idx = framebuff->idx;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, -EIO);

  if (ST22P_RX_FRAME_IN_USER != framebuff->stat) {
    err("%s(%d), frame %u not in user %d\n", __func__, idx, consumer_idx,
        framebuff->stat);
    ret = -EIO;
    goto out;
  }

  /* free the frame without processing */
  st22_rx_put_framebuff(ctx->transport, framebuff->src.addr[0]);
  framebuff->stat = ST22P_RX_FRAME_FREE;
  dbg("%s(%d), frame %u aborted\n", __func__, idx, consumer_idx);
  ret = 0;
out:
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

st22p_rx_handle st22p_rx_create_media(mtl_handle mt, struct st22p_rx_ops* ops,
                                      const struct st_rx_media* media) {
  const char* const func = "st22p_rx_create"; /* in the log: what programs call */
  static int st22p_rx_idx;
  struct mtl_main_impl* impl = mt;
  struct st22p_rx_ctx* ctx;
  int ret;
  int idx = st22p_rx_idx;
  size_t dst_size;
  enum st_frame_fmt codestream_fmt;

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

  if (ops->flags & ST22P_RX_FLAG_EXT_FRAME) {
    if (!ops->query_ext_frame) {
      err("%s, no query_ext_frame query callback for ext frame mode\n", func);
      return NULL;
    }
  }

  codestream_fmt = st_codec_codestream_fmt(ops->codec);
  if (codestream_fmt == ST_FRAME_FMT_MAX) {
    err("%s(%d), unknow codec %d\n", func, idx, ops->codec);
    return NULL;
  }

  enum mtl_port port = mt_port_by_name(impl, ops->port.port[MTL_SESSION_PORT_P]);
  if (port >= MTL_PORT_MAX) return NULL;
  int socket = mt_socket_id(impl, port);

  if (ops->flags & ST22P_RX_FLAG_FORCE_NUMA) {
    socket = ops->socket_id;
    info("%s, ST22P_RX_FLAG_FORCE_NUMA to socket %d\n", func, socket);
  }

  ctx = mt_rte_zmalloc_socket(sizeof(*ctx), socket);
  if (!ctx) {
    err("%s, ctx malloc fail on socket %d\n", func, socket);
    return NULL;
  }

  if (codestream_fmt == ops->output_fmt) {
    ctx->derive = true;
    info("%s(%d), derive mode\n", func, idx);
  }

  if (ctx->derive) {
    dst_size = 0;
  } else {
    dst_size = st_frame_size(ops->output_fmt, ops->width, ops->height, ops->interlaced);
    if (!dst_size) {
      err("%s(%d), get dst size fail\n", func, idx);
      mt_rte_free(ctx);
      return NULL;
    }
  }

  ctx->idx = idx;
  ctx->socket_id = socket;
  ctx->ready = false;
  ctx->ext_frame = (ops->flags & ST22P_RX_FLAG_EXT_FRAME) ? true : false;
  ctx->codestream_fmt = codestream_fmt;
  ctx->impl = impl;
  ctx->type = MT_ST22_HANDLE_PIPELINE_RX;
  ctx->wake_on_destroy = (void (*)(void*))rx_st22p_block_wake_all;
  ctx->dst_size = dst_size;
  /* use the possible max size */
  ctx->max_codestream_size = ops->max_codestream_size;
  if (!ctx->max_codestream_size) ctx->max_codestream_size = dst_size;
  if (ctx->derive && !ctx->max_codestream_size) {
    warn("%s(%d), codestream_size is not set by user in derive mode, use default 1M\n",
         func, idx);
    ctx->max_codestream_size = 0x100000;
  }
  rte_atomic32_set(&ctx->stat_decode_fail, 0);
  rte_atomic32_set(&ctx->stat_busy, 0);

  mt_pthread_mutex_init(&ctx->decode_block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&ctx->decode_block_wake_cond);
  ctx->decode_block_timeout_ns = NS_PER_S;

  mt_pthread_mutex_init(&ctx->block_wake_mutex, NULL);
  mt_pthread_cond_wait_init(&ctx->block_wake_cond);
  ctx->block_timeout_ns = NS_PER_S;
  if (ops->flags & ST22P_RX_FLAG_BLOCK_GET) ctx->block_get = true;

  /* copy ops */
  if (ops->name) {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "%s", ops->name);
  } else {
    snprintf(ctx->ops_name, sizeof(ctx->ops_name), "ST22P_RX_%d", idx);
  }
  ctx->ops = *ops;
  if (media) ctx->media = *media;

  /* get one suitable jpegxs decode device */
  if (!ctx->derive) {
    ret = rx_st22p_get_decoder(impl, ctx, ops);
    if (ret < 0) {
      err("%s(%d), get decoder fail %d\n", func, idx, ret);
      st22p_rx_free(ctx);
      return NULL;
    }
  }

  /* init fbs */
  ret = rx_st22p_init_dst_fbs(ctx, ops);
  if (ret < 0) {
    err("%s(%d), init fbs fail %d\n", func, idx, ret);
    st22p_rx_free(ctx);
    return NULL;
  }

  /* crete transport handle */
  ret = rx_st22p_create_transport(impl, ctx, ops);
  if (ret < 0) {
    err("%s(%d), create transport fail\n", func, idx);
    st22p_rx_free(ctx);
    return NULL;
  }

  /* all ready now */
  rx_st22p_set_ready(ctx);
  notice("%s(%d), codestream fmt %s, output fmt: %s, flags 0x%x\n", func, idx,
         st_frame_fmt_name(ctx->codestream_fmt), st_frame_fmt_name(ops->output_fmt),
         ops->flags);
  st22p_rx_idx++;

  if (!ctx->block_get) rx_st22p_notify_frame_available(ctx);

  return ctx;
}

st22p_rx_handle st22p_rx_create(mtl_handle mt, struct st22p_rx_ops* ops) {
  return st22p_rx_create_media(mt, ops, NULL);
}

struct st_rx_media* st22p_rx_media(void* pipe) {
  return &((struct st22p_rx_ctx*)pipe)->media;
}

struct st_rx_media_frame* st22p_rx_media_frame(void* pipe_frame) {
  struct st22p_rx_frame* framebuff = ((struct st_frame*)pipe_frame)->priv;
  return &framebuff->media;
}

void st22p_rx_media_status(st22p_rx_handle pipe, struct st_media_status* m) {
  struct st22p_rx_ctx* ctx = pipe;
  st_rx_media_video(&ctx->media, ctx->transport->impl, m);
}

int st22p_rx_free(st22p_rx_handle handle) {
  struct st22p_rx_ctx* ctx = handle;
  struct mtl_main_impl* impl = ctx->impl;
  struct st22_rx_video_session_handle_impl* transport = ctx->transport;

  /* its scheduler thread may be in a callback of the transport, under its lock */
  if (ctx->type == MT_ST22_HANDLE_PIPELINE_RX && transport &&
      mt_sch_on_own_thread(transport->sch)) {
    warn("%s(%d), not from a callback of its scheduler\n", __func__, ctx->idx);
    return -EBUSY;
  }

  int _gd = mt_handle_begin_destroy(&ctx->lc_destroying, &ctx->type,
                                    MT_ST22_HANDLE_PIPELINE_RX);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s(%d), invalid type %d\n", __func__, ctx->idx, ctx->type);
    return _gd;
  }
  if (ctx->wake_on_destroy) ctx->wake_on_destroy(ctx);
  mt_handle_drain(&ctx->lc_refcnt);

  if (ctx->decode_impl) {
    st22_put_decoder(impl, ctx->decode_impl);
    ctx->decode_impl = NULL;
  }

  if (ctx->transport) {
    rv_st22_free(ctx->transport);
    ctx->transport = NULL;
  }
  rx_st22p_uinit_dst_fbs(ctx);

  mt_pthread_mutex_destroy(&ctx->block_wake_mutex);
  mt_pthread_cond_destroy(&ctx->block_wake_cond);
  mt_pthread_mutex_destroy(&ctx->decode_block_wake_mutex);
  mt_pthread_cond_destroy(&ctx->decode_block_wake_cond);
  mt_rte_free(ctx);

  return 0;
}

void* st22p_rx_get_fb_addr(st22p_rx_handle handle, uint16_t idx) {
  struct st22p_rx_ctx* ctx = handle;
  int cidx = ctx->idx;
  void* ret_addr = NULL;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, NULL);

  if (idx >= ctx->framebuff_cnt) {
    err("%s, invalid idx %d, should be in range [0, %d]\n", __func__, cidx,
        ctx->framebuff_cnt);
    goto out;
  }

  if (ctx->ext_frame) {
    err("%s(%d), not known as EXT_FRAME flag enabled\n", __func__, cidx);
    goto out;
  }

  ret_addr = ctx->framebuffs[idx].dst.addr[0];
out:
  MT_HANDLE_RELEASE(ctx);
  return ret_addr;
}

size_t st22p_rx_frame_size(st22p_rx_handle handle) {
  struct st22p_rx_ctx* ctx = handle;
  size_t ret;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, 0);

  if (ctx->derive)
    ret = ctx->max_codestream_size;
  else
    ret = ctx->dst_size;
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st22p_rx_get_queue_meta(st22p_rx_handle handle, struct st_queue_meta* meta) {
  struct st22p_rx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, -EIO);

  ret = st22_rx_get_queue_meta(ctx->transport, meta);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st22p_rx_pcapng_dump(st22p_rx_handle handle, uint32_t max_dump_packets, bool sync,
                         struct st_pcap_dump_meta* meta) {
  struct st22p_rx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, -EIO);

  ret = st22_rx_pcapng_dump(ctx->transport, max_dump_packets, sync, meta);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st22p_rx_update_source(st22p_rx_handle handle, struct st_rx_source_info* src) {
  struct st22p_rx_ctx* ctx = handle;
  int ret;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, -EIO);

  ret = st22_rx_update_source(ctx->transport, src);
  MT_HANDLE_RELEASE(ctx);
  return ret;
}

int st22p_rx_wake_block(st22p_rx_handle handle) {
  struct st22p_rx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, -EIO);

  if (ctx->block_get) rx_st22p_block_wake(ctx);

  MT_HANDLE_RELEASE(ctx);
  return 0;
}

int st22p_rx_set_block_timeout(st22p_rx_handle handle, uint64_t timedwait_ns) {
  struct st22p_rx_ctx* ctx = handle;

  MT_HANDLE_GUARD(ctx, MT_ST22_HANDLE_PIPELINE_RX, -EIO);

  atomic_store_explicit(&ctx->block_timeout_ns, timedwait_ns, memory_order_relaxed);
  MT_HANDLE_RELEASE(ctx);
  return 0;
}