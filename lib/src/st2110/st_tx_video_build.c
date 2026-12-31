/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st_tx_video_priv.h"

#ifdef MTL_SIMULATE_PACKET_DROPS
static inline void tv_simulate_packet_loss(struct st_tx_video_session_impl* s,
                                           struct rte_ipv4_hdr* ipv4,
                                           enum mtl_session_port session_port) {
  uint port = s->port_maps[session_port];
  struct mtl_main_impl* impl;

  if (!s || !ipv4 || session_port > MTL_SESSION_PORT_MAX) return;

  impl = s->impl;
  port = s->port_maps[session_port];
  if (!mt_if_has_packet_loss_simulation(s->impl)) return;

  uint num_port = impl->user_para.port_packet_loss[port].tx_stream_loss_divider
                      ? impl->user_para.port_packet_loss[port].tx_stream_loss_divider
                      : s->ops.num_port;
  uint loss_id = impl->user_para.port_packet_loss[port].tx_stream_loss_id
                     ? impl->user_para.port_packet_loss[port].tx_stream_loss_id
                     : port;

  if (!num_port || loss_id >= num_port) return;

  uint16_t pkt_idx = s->st20_seq_id + 1;
  if ((pkt_idx % num_port) == loss_id) {
    ipv4->src_addr = rte_cpu_to_be_32(0);
    ipv4->dst_addr = rte_cpu_to_be_32(0);
    ipv4->hdr_checksum = 0;
    ipv4->hdr_checksum = rte_ipv4_cksum(ipv4);
  }
}
#endif /* MTL_SIMULATE_PACKET_DROPS */

static inline void tv_pacing_stamp_at(struct rte_mbuf* mbuf, uint64_t tsc, uint64_t ptp,
                                      int32_t vrx_room_ns) {
  st_tx_mbuf_set_tsc(mbuf, tsc);
  st_tx_mbuf_set_ptp(mbuf, ptp);
  st_tx_mbuf_set_vrx_room(mbuf, vrx_room_ns);
}

static inline void tv_pacing_stamp(struct rte_mbuf* mbuf,
                                   struct st_tx_video_pacing* pacing) {
  tv_pacing_stamp_at(mbuf, (uint64_t)pacing->tsc_time_cursor,
                     (uint64_t)pacing->ptp_time_cursor, pacing->vrx_room_ns);
}

static inline void tv_pacing_forward(struct st_tx_video_pacing* pacing) {
  pacing->tsc_time_cursor += pacing->trs;
  pacing->ptp_time_cursor += pacing->trs;
}

/* keeps in *max_us the longest app call of the stat period, the one since tsc_start */
static inline void tv_stat_app_time(struct mtl_main_impl* impl, uint64_t tsc_start,
                                    uint32_t* max_us) {
  uint32_t delta_us = (mt_get_tsc(impl) - tsc_start) / NS_PER_US;
  *max_us = RTE_MAX(*max_us, delta_us);
}

static inline bool tv_user_busy(struct st_tx_video_session_impl* s) {
  if (!s->stat_user_busy_first) return false;
  s->port_user_stats.stat_user_busy++;
  s->stat_user_busy_first = false;
  return true;
}

static void tv_notify_meta_done(struct st_tx_video_session_impl* s, uint16_t frame_idx,
                                struct st20_tx_frame_meta* tv_meta,
                                struct st22_tx_frame_meta* tx_st22_meta) {
  uint64_t tsc_start = 0;
  struct mtl_main_impl* impl = s->impl;
  bool time_measure = mt_sessions_time_measure(impl);
  if (time_measure) tsc_start = mt_get_tsc(impl);
  mt_callbacks_begin(); /* any thread that frees the last pkt of the frame */
  if (tv_is_st22_frame(s)) {
    if (s->st22_info->notify_frame_done)
      s->st22_info->notify_frame_done(s->ops.priv, frame_idx, tx_st22_meta);
    MT_USDT_ST22_TX_FRAME_DONE(s->mgr->idx, s->idx, frame_idx,
                               tx_st22_meta->rtp_timestamp);
  } else {
    if (s->ops.notify_frame_done)
      s->ops.notify_frame_done(s->ops.priv, frame_idx, tv_meta);
    MT_USDT_ST20_TX_FRAME_DONE(s->mgr->idx, s->idx, frame_idx, tv_meta->rtp_timestamp);
  }
  mt_callbacks_end();
  if (time_measure) tv_stat_app_time(impl, tsc_start, &s->stat_max_notify_frame_us);
}

/* This empty callback replaces the release callback on retired shared buffer
 * slots. It ignores late mbuf releases from dead or draining transmit queues. */
void tv_frame_retired_free_cb(void* addr, void* opaque) {
  MTL_MAY_UNUSED(addr);
  MTL_MAY_UNUSED(opaque);
}

/* hands the frame back to the app once no pkt and no builder counts on it */
void tv_frames_put(struct st_frame_trans* frame_info, const char* caller) {
  struct st_tx_video_session_impl* s = frame_info->priv;
  int s_idx = s->idx, frame_idx = frame_info->idx;

  int refcnt = rte_atomic32_read(&frame_info->refcnt);
  if (refcnt != 1) {
    warn("%s(%d), frame %d err refcnt %d sh_cur %u, from %s\n", __func__, s_idx,
         frame_idx, refcnt, rte_mbuf_ext_refcnt_read(frame_info->sh_cur), caller);
    return;
  }

  /* a builder may rewrite the frame's meta once it is released */
  enum st_frame_status status = st_tx_frame_status(frame_info, s->ops.num_port);
  if (tv_is_st22_frame(s)) {
    frame_info->done_st22_meta = frame_info->tx_st22_meta;
    frame_info->done_st22_meta.status = status;
  } else {
    frame_info->done_tv_meta = frame_info->tv_meta;
    frame_info->done_tv_meta.status = status;
  }
  /* clear while still owned: a re-arm can only come after the release below */
  if (frame_info->flags & ST_FT_FLAG_EXT) {
    frame_info->done_addr = frame_info->addr;
    frame_info->addr = NULL;
    frame_info->iova = 0;
  }
  /* x86 rte_atomic32_dec() is no compiler barrier: keep the clear before it */
  rte_atomic_thread_fence(rte_memory_order_release);
  rte_atomic32_dec(&frame_info->refcnt);
  /* the app or st20p may re-arm and re-queue the frame from the callback */
  tv_notify_meta_done(s, frame_idx, &frame_info->done_tv_meta,
                      &frame_info->done_st22_meta);
  /* limit: the frame completing again inside this callback reuses the done_ fields */
  if (frame_info->flags & ST_FT_FLAG_EXT) frame_info->done_addr = NULL;

  dbg("%s(%d), succ frame_idx %d\n", __func__, s_idx, frame_idx);
}

/* DPDK calls this callback when the last chain mbuf drops a shared external
 * buffer reference count to zero. The callback releases the frame for reuse. */
void tv_frame_free_cb(void* addr, void* opaque) {
  struct st_frame_trans* frame_info = opaque;
  struct st_tx_video_session_impl* s = frame_info->priv;

  if ((addr < frame_info->addr) || (addr >= (frame_info->addr + s->st20_fb_size))) {
    err("%s(%d), addr %p does not belong to frame %d\n", __func__, s->idx, addr,
        frame_info->idx);
    return;
  }
  tv_frames_put(frame_info, "the free of its last mbuf");
}

/* the builder counts on the frame it builds: the TX can drop each pkt at once */
static void tv_frames_build_hold(struct st_tx_video_session_impl* s,
                                 struct st_frame_trans* frame) {
  if (!s->tx_no_chain) rte_mbuf_ext_refcnt_update(frame->sh_cur, 1);
}

/* drops the builder's count on the frame; the last count puts it (calls the app) */
static void tv_frames_build_put(struct st_tx_video_session_impl* s,
                                struct st_frame_trans* frame) {
  if (s->tx_no_chain || !rte_mbuf_ext_refcnt_update(frame->sh_cur, -1))
    tv_frames_put(frame, __func__);
}

/* ends the frame: waits for the next, counts it and a late build (stats), hands it back
 * to the app once nothing counts on it (notify_frame_done) */
static void tv_frame_end(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s) {
  struct st_tx_video_pacing* pacing = &s->pacing;

  dbg("%s(%d), frame %d done with %d pkts\n", __func__, s->idx, s->st20_frame_idx,
      s->st20_pkt_idx);
  /* end of current frame */
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  s->st20_pkt_idx = 0;
  struct st_frame_trans* frame = &s->st20_frames[s->st20_frame_idx];
  st_tx_frame_count(frame, s->port_user_stats.common.port, s->ops.num_port);
  tv_frames_build_put(s, frame);

  uint64_t frame_end_time = mt_get_tsc(impl);
  if (frame_end_time > pacing->tsc_time_cursor) {
    s->port_user_stats.common.stat_exceed_frame_time++;
    rte_atomic32_inc(&s->cbs_build_timeout);
    dbg("%s(%d), frame %d build time out %Lfus\n", __func__, s->idx, s->st20_frame_idx,
        (frame_end_time - pacing->tsc_time_cursor) / NS_PER_US);
  }
}

static void tv_frames_take(struct st_tx_video_session_impl* s,
                           struct st_frame_trans* frame, uint16_t frame_idx) {
  s->stat_user_busy_first = true;
  rte_atomic32_inc(&frame->refcnt);
  frame->link_held = false;
  frame->tx_unsent = 0;
  tv_frames_build_hold(s, frame);
  s->st20_frame_idx = frame_idx;
  s->st20_frame_stat = ST21_TX_STAT_SENDING_PKTS;
}

static void tv_frames_count_field(struct st_tx_video_session_impl* s, bool second_field) {
  if (!s->ops.interlaced) return;
  if (second_field)
    s->port_user_stats.stat_interlace_second_field++;
  else
    s->port_user_stats.stat_interlace_first_field++;
}

/* the field the meta of the next frame starts with */
static void tv_frames_next_field(struct st_tx_video_session_impl* s, bool second_field) {
  if (s->ops.interlaced) s->second_field = !second_field;
}

static int tv_usdt_dump_frame(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s,
                              struct st_frame_trans* frame) {
  struct st_tx_video_sessions_mgr* mgr = s->mgr;
  int idx = s->idx;
  int fd;
  char usdt_dump_path[64];
  struct st20_tx_ops* ops = &s->ops;
  uint64_t tsc_s = mt_get_tsc(impl);

  snprintf(usdt_dump_path, sizeof(usdt_dump_path),
           "imtl_usdt_st20tx_m%ds%d_%d_%d_XXXXXX.yuv", mgr->idx, idx, ops->width,
           ops->height);
  fd = mt_mkstemps(usdt_dump_path, strlen(".yuv"));
  if (fd < 0) {
    err("%s(%d), mkstemps %s fail %d\n", __func__, idx, usdt_dump_path, fd);
    return fd;
  }

  /* write frame to dump file */
  ssize_t n = write(fd, frame->addr, s->st20_frame_size);
  if ((size_t)n != s->st20_frame_size) {
    warn("%s(%d), write fail %" PRIu64 "\n", __func__, idx, n);
  } else {
    MT_USDT_ST20_TX_FRAME_DUMP(mgr->idx, s->idx, usdt_dump_path, frame->addr, n);
  }

  info("%s(%d), write %" PRIu64 " to %s(fd:%d), time %fms\n", __func__, idx, n,
       usdt_dump_path, fd, (float)(mt_get_tsc(impl) - tsc_s) / NS_PER_MS);
  close(fd);
  return 0;
}

/* Reclaims the sent pkts of every port, unless the last reclaim is less than
 * ST_TX_VIDEO_RECLAIM_NS ago. Returns false when it did not. */
static bool tv_frames_reclaim_poll(struct st_tx_video_session_impl* s, uint64_t now) {
  struct st_tx_video_reclaim* reclaim = &s->reclaim;

  if (now - reclaim->last_tsc < ST_TX_VIDEO_RECLAIM_NS) return false;
  /* a gap past half of hang is the scheduler stalling, not the queue: restart the wait */
  if (now - reclaim->last_tsc > tv_reclaim_hang_ns(s) / 2) reclaim->wait_tsc = now;
  reclaim->last_tsc = now;
  for (int p = 0; p < s->ops.num_port; p++) mt_txq_reclaim(s->queue[p]);
  return true;
}

/* the warm-up start of the frame built last: the frames before it leave behind it. The
 * transmitters send a target past 1 s at once. */
static uint64_t tv_next_frame_open_tsc(struct st_tx_video_session_impl* s, uint64_t now) {
  uint64_t target = s->pacing.tsc_time_frame_start;
  uint64_t warm_ns = st_tx_video_pacing_warmup_ns(&s->pacing);

  if (now < target && target - now > NS_PER_S) return 0;
  return target > warm_ns ? target - warm_ns : 0;
}

/* idle legs of a wait past the hang threshold: their transmitter has no burst to fail */
static void tv_frames_out_hang(struct st_tx_video_session_impl* s, uint64_t now) {
  uint64_t hang = tv_reclaim_hang_ns(s);
  uint64_t start = RTE_MAX(s->reclaim.wait_tsc, tv_next_frame_open_tsc(s, now));

  if (now < start || now - start <= hang) return;
  /* the builder may write these transmitter fields: both run on one scheduler thread */
  for (int p = 0; p < s->ops.num_port; p++) {
    if (!s->tx_link_drain &&
        !mt_dev_link_down(s->impl, mt_port_logic2phy(s->port_maps, p)))
      continue;
    /* A recovery of any leg flushes the ring of a link down leg, which fails. The frames
     * held over a link resync wait for the bound of tv_link_drain(). */
    for (int i = 0; i < s->ops.num_port; i++) s->last_burst_succ_time_tsc[i] = now;
    return;
  }
  for (int p = 0; p < s->ops.num_port; p++) {
    if (now - s->last_burst_succ_time_tsc[p] <= hang) continue;
    err("%s(%d,%d), frames out for %" PRIu64 " ms\n", __func__, s->idx, p,
        (now - start) / (uint64_t)NS_PER_MS);
    s->tx_queue_recovery_pending[p] = true;
    s->last_burst_succ_time_tsc[p] = now;
  }
}

/* true while a frame but the last one built is referenced: the app gets free ones only */
static bool tv_frames_out(struct mtl_main_impl* impl,
                          struct st_tx_video_session_impl* s) {
  if (!s->reclaim.enabled) return false;
  for (uint16_t i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    /* a frame held over a link resync waits for the NIC ring, not for a reclaim */
    if (i == s->st20_frame_idx || !rte_atomic32_read(&frame->refcnt) || frame->link_held)
      continue;
    uint64_t now = mt_get_tsc(impl);
    if (!s->reclaim.wait_tsc) s->reclaim.wait_tsc = now;
    if (!tv_frames_reclaim_poll(s, now)) return true;
    if (!rte_atomic32_read(&frame->refcnt)) continue;
    tv_frames_out_hang(s, now);
    return true;
  }
  s->reclaim.wait_tsc = 0;
  return false;
}

/* false for a frame the session does not have, or one a pkt or the builder still counts
 * on */
static bool tv_frames_check_free(struct st_tx_video_session_impl* s, uint16_t frame_idx) {
  if (frame_idx >= s->st20_frames_cnt) {
    err("%s(%d), frame %u past the %u frames\n", __func__, s->idx, frame_idx,
        s->st20_frames_cnt);
    return false;
  }
  int refcnt = rte_atomic32_read(&s->st20_frames[frame_idx].refcnt);

  if (!refcnt) return true;
  err("%s(%d), frame %u refcnt not zero %d\n", __func__, s->idx, frame_idx, refcnt);
  return false;
}

/* true for the frame in the middle of every 5 s while the USDT frame dump is on */
static bool tv_frame_dump_due(struct st_tx_video_session_impl* s, bool dump_on) {
  if (!dump_on) {
    s->usdt_frame_cnt = 0;
    return false;
  }
  int period = (int)(st_frame_rate(s->ops.fps) * 5);
  bool due = (s->usdt_frame_cnt % period) == (period / 2);
  s->usdt_frame_cnt++;
  return due;
}

/* The epoch the next frame follows. After tv_drop_sw_pkts() and over a link drain, at
 * least the one of the time now: no frame takes an epoch again or starts late. */
static uint64_t tv_prev_epoch(struct st_tx_video_session_impl* s) {
  uint64_t cur = s->pacing.cur_epochs;

  if (likely(!s->pacing.epoch_resync && !s->tx_link_drain)) return cur;
  return RTE_MAX(cur, st_tai_to_epoch(mt_get_ptp_time(s->impl, MTL_PORT_P), s->fps_tm.mul,
                                      s->fps_tm.den));
}

static void tv_user_timestamp_check(struct st_tx_video_session_impl* s,
                                    uint64_t requested_time, uint64_t current_time,
                                    uint64_t max_future) {
  if (requested_time < current_time) {
    s->port_user_stats.common.stat_error_user_timestamp++;
    dbg("%s(%d), user requested transmission time in the past, required_tai %" PRIu64
        ", cur_tai %" PRIu64 "\n",
        __func__, s->idx, requested_time, current_time);
  } else if (requested_time - current_time > max_future) {
    dbg("%s(%d), requested time %" PRIu64 " too far in the future, current time %" PRIu64
        "\n",
        __func__, s->idx, requested_time, current_time);
    s->port_user_stats.common.stat_error_user_timestamp++;
  }
}

/* outside RL an early start can overfill VRX; RL's snap_loss_ns assumes the nearest */
static uint64_t tv_snap_start(struct st_tx_video_session_impl* s, uint64_t start_tai) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  uint32_t rate = s->fps_tm.sampling_clock_rate;

  /* under a tick a pre-fill cannot overfill, and snapped up it could pass TRoffset */
  if (s->pacing_way[MTL_SESSION_PORT_P] != ST21_TX_PACING_WAY_RL &&
      pacing->vrx * pacing->trs * rate >= NS_PER_S)
    return st_tai_ceil_to_media_clk_ns(start_tai, rate);
  return st_tai_round_to_media_clk_ns(start_tai, rate);
}

static inline uint64_t tv_frame_count_since_epoch(struct st_tx_video_session_impl* s,
                                                  uint64_t cur_tai,
                                                  uint64_t required_tai) {
  uint64_t frame_count_tai = st_tai_to_epoch(cur_tai, s->fps_tm.mul, s->fps_tm.den);
  uint64_t next_free_frame_slot;
  uint64_t frame_count;

  if (required_tai) {
    frame_count = st_tai_to_nearest_epoch(required_tai, s->fps_tm.mul, s->fps_tm.den);
    if (s->ops.flags & ST20_TX_FLAG_EXACT_USER_PACING) {
      tv_user_timestamp_check(s, required_tai, cur_tai, NS_PER_S);
    } else {
      /* Without EXACT only an epoch already in the past is counted here. Whether a
       * start is too far ahead depends on the interlace parity bump and the 90 kHz
       * rounding tv_pacing_sync() applies later, so tv_pacing_sync() checks 1 s. */
      if (frame_count < frame_count_tai)
        s->port_user_stats.common.stat_error_user_timestamp++;
    }
    /* frame_count 0 collides with the "unset" sentinel used elsewhere; fall back to
     * real time rather than honor a rounded-to-zero required_tai */
    if (!frame_count) frame_count = frame_count_tai;
    return frame_count;
  }

  if (s->pacing.cur_epochs == UINT64_MAX) return frame_count_tai;
  next_free_frame_slot = s->pacing.cur_epochs + 1;
  /* a user start PTP time has reached holds nothing back any more; clearing it also
   * keeps user_start_tai - cur_tai below from wrapping */
  if (s->pacing.user_start_tai <= cur_tai) s->pacing.user_start_tai = 0;

  if (frame_count_tai <= next_free_frame_slot) {
    /* There is time buffer until the next available frame time window */
    uint64_t onward = next_free_frame_slot - frame_count_tai;
    /* A user-paced start up to 1 s ahead can put the next free slot past the onward
     * range. Resyncing to now would schedule this frame about 1 s before the held
     * frame, yet the FIFO ring still sends it after that frame: unpaced, with its RTP
     * timestamp going back. So keep following the held frame. A PTP step back that
     * leaves the held start more than 1 s ahead still resyncs. A late frame (the
     * branch below) always resyncs, as nothing is held then. */
    bool user_start_held =
        s->pacing.user_start_tai && s->pacing.user_start_tai - cur_tai <= NS_PER_S;
    if (onward > s->pacing.max_onward_epochs && !user_start_held) {
      /* current time is out of onward range, resync to real time instead of
       * advancing by one epoch forever */
      dbg("%s(%d), onward range exceeded, next_free_frame_slot %" PRIu64
          ", frame_count_tai %" PRIu64 "\n",
          __func__, s->idx, next_free_frame_slot, frame_count_tai);
      s->port_user_stats.common.stat_epoch_onward += onward;
      frame_count = frame_count_tai;
    } else {
      frame_count = next_free_frame_slot;
      /* An EXACT frame sets cur_epochs to the epoch nearest its TAI. When that TAI is
       * more than TR_offset but less than half a frame past epoch N, the default start
       * of N + 1 comes less than one frame time after it, while the EXACT frame is
       * still on the wire. If this frame's start, after the 90 kHz rounding, is that
       * close, move it one epoch later; one epoch is enough, as an epoch is one frame
       * time (one field when interlaced). */
      if (s->pacing.exact_start_tai) {
        uint64_t start = tv_transmission_start_time(s, frame_count);
        if (tv_start_snaps(s)) start = tv_snap_start(s, start);
        if (start < s->pacing.exact_start_tai + s->pacing.frame_time) frame_count++;
      }
    }

  } else {
    dbg("%s(%d), frame is late, frame_count_tai %" PRIu64 " next_free_frame_slot %" PRIu64
        "\n",
        __func__, s->idx, frame_count_tai, next_free_frame_slot);
    s->port_user_stats.common.stat_epoch_drop += (frame_count_tai - next_free_frame_slot);

    if (s->ops.notify_frame_late) {
      s->ops.notify_frame_late(s->ops.priv, frame_count_tai - next_free_frame_slot);
    }

    frame_count = frame_count_tai;
  }

  return frame_count;
}

static int tv_pacing_sync(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                          uint64_t required_tai, bool second_field) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  uint64_t cur_tai = mt_get_ptp_time(impl, MTL_PORT_P);
  uint64_t cur_tsc = mt_get_tsc(impl);
  uint64_t prev_epochs = pacing->cur_epochs;
  bool prev_epoch_resync = pacing->epoch_resync;
  uint64_t start_time_tai;
  uint64_t time_to_tx_ns;

  pacing->cur_epochs = tv_prev_epoch(s);
  pacing->epoch_resync = false;
  pacing->cur_epochs = tv_frame_count_since_epoch(s, cur_tai, required_tai);

  /* the app asked for an exact start time and actually supplied one */
  bool exact_user_pacing =
      (s->ops.flags & ST20_TX_FLAG_EXACT_USER_PACING) && required_tai;
  /* an ST22 RTP-level session would read its F bit off the first codestream byte: its
   * 16-byte rfc9134 header is not the struct st20_rfc4175_rtp_hdr this offset assumes */
  bool field_parity_known = !(tv_is_st22(s) && !tv_is_st22_frame(s));
  /* ST 2110-21 6.2 frame grid: frame_time is one field, so even slot = first field.
   * Applied here; tv_frame_count_since_epoch() stays parity-blind. doc/design.md 6.6 */
  if (s->ops.interlaced && !exact_user_pacing && field_parity_known &&
      ((pacing->cur_epochs & 0x1) != second_field)) {
    pacing->cur_epochs++;
  }

  if (exact_user_pacing) {
    start_time_tai = required_tai;
  } else {
    start_time_tai = tv_transmission_start_time(s, pacing->cur_epochs);
  }
  /* an exact user start is not snapped: its drain slot keeps the snap loss */
  pacing->vrx_room_ns = exact_user_pacing ? pacing->snap_loss_ns : 0;
  if (!exact_user_pacing && tv_start_snaps(s)) {
    uint64_t snapped = tv_snap_start(s, start_time_tai);
    pacing->vrx_room_ns = pacing->snap_loss_ns - (int32_t)(snapped - start_time_tai);
    start_time_tai = snapped;
  }
  /* The transmitter does not wait more than 1 s for a target and would send the whole
   * frame unpaced at once, so a non-EXACT start more than 1 s ahead is refused like an
   * out-of-range EXACT TAI and counted. It is judged on the final start, after the
   * parity bump and the 90 kHz rounding. tv_frame_count_since_epoch() replaced
   * cur_epochs with the user's epoch, so put the previous one back; the frame then
   * gets the default pacing from the previous frame on. The inner call has
   * required_tai 0 and cannot take this branch: at most one recursion. */
  if (required_tai && !exact_user_pacing && start_time_tai > cur_tai &&
      start_time_tai - cur_tai > NS_PER_S) {
    dbg("%s(%d), start %" PRIu64 " more than 1s ahead of %" PRIu64 "\n", __func__, s->idx,
        start_time_tai, cur_tai);
    s->port_user_stats.common.stat_error_user_timestamp++;
    pacing->cur_epochs = prev_epochs;
    pacing->epoch_resync = prev_epoch_resync;
    return tv_pacing_sync(impl, s, 0, second_field);
  }
  /* see tv_frame_count_since_epoch(): exact_start_tai guards the next frame only,
   * user_start_tai stays until PTP time reaches it */
  pacing->exact_start_tai = exact_user_pacing ? required_tai : 0;
  if (required_tai) pacing->user_start_tai = start_time_tai;
  if (start_time_tai < cur_tai) {
    time_to_tx_ns = 0;
    uint64_t late = cur_tai - start_time_tai;
    int64_t budget_ns = tv_vrx_budget_ns(s);
    if (budget_ns && (int64_t)late > budget_ns + pacing->vrx_room_ns) {
      s->stat_rl.start_late++;
      if (late > s->stat_rl.start_late_max_ns) s->stat_rl.start_late_max_ns = late;
      MT_USDT_ST20_TX_RL_EVENT(s->mgr->idx, s->idx, ST_TX_VIDEO_RL_CAUSE_START_LATE, late,
                               0);
      pacing->vrx_room_ns = ST_TX_VIDEO_RL_ROOM_START_LATE;
    } else if (budget_ns) {
      /* check 1 judges the re-timed pkts of each port against the rest of its budget */
      pacing->vrx_room_ns -= (int32_t)late;
    }
  } else {
    time_to_tx_ns = start_time_tai - cur_tai;
  }

  /* tsc_time_cursor is important as it determines when first packet of the frame will be
   * send */
  if (time_to_tx_ns > UINT64_MAX - cur_tsc)
    pacing->tsc_time_cursor = UINT64_MAX;
  else
    pacing->tsc_time_cursor = cur_tsc + time_to_tx_ns;

  pacing->tsc_time_frame_start = (uint64_t)pacing->tsc_time_cursor;
  pacing->ptp_time_cursor = start_time_tai;

  return 0;
}

/* spreads the frame's pkts over the active part of the frame time */
static void tv_pacing_set_trs(struct st_tx_video_session_impl* s, int pkts_in_frame) {
  struct st_tx_video_pacing* pacing = &s->pacing;

  pacing->trs = pacing->frame_time * pacing->reactive / pkts_in_frame;
  st_tx_video_pacing_sync(pacing);
  dbg("%s(%d), trs %Lf\n", __func__, s->idx, pacing->trs);
}

/* Returns the TAI instant frame->rtp_timestamp was derived from, for the caller
 * to report as frame->timestamp -- see the per-branch comments below for why. */
static uint64_t tv_pacing_rtp_stamp(struct st_tx_video_session_impl* s,
                                    enum st10_timestamp_fmt tfmt, uint64_t timestamp) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  uint64_t delta_ns = pacing->rtp_delta_ns;
  uint64_t tai_for_rtp_ts;

  if (s->ops.flags & ST20_TX_FLAG_USER_TIMESTAMP) {
    /* Contract of ST20_TX_FLAG_USER_TIMESTAMP (st20_api.h): the RTP timestamp
     * is assigned verbatim from the app-supplied timestamp, independent of
     * how tv_pacing_sync() scheduled the frame (ptp_time_cursor may be
     * epoch-rounded and tr_offset/vrx adjusted). A MEDIA_CLK timestamp is
     * unwrapped against pacing->ptp_time_cursor first so it resolves to a
     * real TAI instant rather than one expanded from a zero-based clock;
     * delta_ns is then applied in the TAI/ns domain regardless of tfmt. */
    uint64_t tai_base =
        (tfmt == ST10_TIMESTAMP_FMT_MEDIA_CLK)
            ? st10_media_clk_to_tai((uint64_t)pacing->ptp_time_cursor,
                                    (uint32_t)timestamp, s->fps_tm.sampling_clock_rate)
            : timestamp;
    tai_for_rtp_ts = tai_base + delta_ns;
    pacing->rtp_time_stamp =
        st10_tai_to_media_clk(tai_for_rtp_ts, s->fps_tm.sampling_clock_rate);
  } else {
    /* Not user-controlled: the RTP timestamp is the pacing-derived instant --
     * either the bare epoch (RTP_TIMESTAMP_EPOCH, omitting tr_offset) or the
     * scheduled TX cursor. rtp_timestamp_delta_us shifts only this value,
     * never the real TX schedule. */
    if (s->ops.flags & ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH) {
      tai_for_rtp_ts = tv_tai_from_frame_count(s, pacing->cur_epochs);
    } else {
      tai_for_rtp_ts = (uint64_t)pacing->ptp_time_cursor;
    }
    tai_for_rtp_ts += delta_ns;
    pacing->rtp_time_stamp =
        st10_tai_to_media_clk(tai_for_rtp_ts, s->fps_tm.sampling_clock_rate);
  }
  dbg("%s(%d), rtp time stamp %u\n", __func__, s->idx, pacing->rtp_time_stamp);
  return tai_for_rtp_ts;
}

static uint64_t tv_pacing_required_tai(struct st_tx_video_session_impl* s,
                                       enum st10_timestamp_fmt tfmt, uint64_t timestamp) {
  uint64_t required_tai = 0;

  if (!(s->ops.flags & ST20_TX_FLAG_USER_PACING)) return 0;
  if (!timestamp) {
    if (s->ops.flags & ST20_TX_FLAG_EXACT_USER_PACING) {
      s->port_user_stats.common.stat_error_user_timestamp++;
      err("%s(%d), EXACT_USER_PACING requires non-zero timestamp\n", __func__, s->idx);
    }
    return 0;
  }

  if (tfmt == ST10_TIMESTAMP_FMT_MEDIA_CLK) {
    s->port_user_stats.common.stat_error_user_timestamp++;
    err("%s(%d), Media clock can't be used for user-controlled pacing\n", __func__,
        s->idx);
    return 0;  // Return 0 to indicate an invalid timestamp and fallback to default pacing
  } else {
    required_tai = timestamp;
  }

  if (s->ops.flags & ST20_TX_FLAG_EXACT_USER_PACING) {
    uint64_t cur_tai = mt_get_ptp_time(s->impl, MTL_PORT_P);
    long double warm_up_lead_ns = s->pacing.warm_pkts * s->pacing.trs;
    if (required_tai < cur_tai || required_tai - cur_tai > NS_PER_S ||
        required_tai - cur_tai < warm_up_lead_ns) {
      s->port_user_stats.common.stat_error_user_timestamp++;
      return 0;
    }
  }

  return required_tai;
}

/* at a builder visit inside a frame, the lead of the next pkt it builds against the start
 * of the builder call, at most that call old */
static inline void tv_pacing_lead_visit(struct st_tx_video_session_impl* s) {
  uint64_t cursor = (uint64_t)s->pacing.tsc_time_cursor, now = s->mgr->build_tsc;
  /* a saturated cursor, UINT64_MAX, is no lead below 0 */
  int64_t lead_ns = cursor > now ? (int64_t)RTE_MIN(cursor - now, (uint64_t)INT64_MAX)
                                 : -(int64_t)(now - cursor);

  if (lead_ns < s->lead_min_ns) s->lead_min_ns = lead_ns;
}

static rte_iova_t tv_frame_get_page_iova(struct st_tx_video_session_impl* s,
                                         struct st_frame_trans* frame_info,
                                         size_t offset) {
  void* addr = RTE_PTR_ADD(frame_info->addr, offset);
  struct st_page_info* page;
  for (uint16_t i = 0; i < frame_info->page_table_len; i++) {
    page = &frame_info->page_table[i];
    if (addr >= page->addr && addr < RTE_PTR_ADD(page->addr, page->len))
      return page->iova + RTE_PTR_DIFF(addr, page->addr);
  }

  err("%s(%d,%d), offset %" PRIu64 " get iova fail\n", __func__, s->idx, frame_info->idx,
      offset);
  return MTL_BAD_IOVA;
}

static inline rte_iova_t tv_frame_get_offset_iova(struct st_tx_video_session_impl* s,
                                                  struct st_frame_trans* frame_info,
                                                  size_t offset) {
  if (frame_info->page_table_len == 0) return frame_info->iova + offset;
  return tv_frame_get_page_iova(s, frame_info, offset);
}

static inline bool tv_frame_payload_cross_page(struct st_tx_video_session_impl* s,
                                               struct st_frame_trans* frame_info,
                                               size_t offset, size_t len) {
  if (frame_info->page_table_len == 0) return false;
  return ((tv_frame_get_offset_iova(s, frame_info, offset + len - 1) -
           tv_frame_get_offset_iova(s, frame_info, offset)) != len - 1);
}

/* copies the port's eth/ip/udp headers into the pkt (simulated loss in test builds) */
static __rte_always_inline void tv_copy_udp_hdr(struct st_tx_video_session_impl* s,
                                                struct mt_udp_hdr* hdr,
                                                enum mtl_session_port port) {
  st_tx_copy_udp_hdr(hdr, (const struct mt_udp_hdr*)&s->s_hdr[port]);
#ifdef MTL_SIMULATE_PACKET_DROPS
  tv_simulate_packet_loss(s, &hdr->ipv4, port);
#endif
}

/* copies the first size bytes of the port's header template, from eth on, into the pkt
 * (simulated loss in test builds) */
static __rte_always_inline void tv_copy_video_hdr(struct st_tx_video_session_impl* s,
                                                  void* hdr, enum mtl_session_port port,
                                                  size_t size) {
  mt_memcpy(hdr, &s->s_hdr[port], size);
#ifdef MTL_SIMULATE_PACKET_DROPS
  tv_simulate_packet_loss(s, &((struct mt_udp_hdr*)hdr)->ipv4, port);
#endif
}

static int tv_build_st20_redundant(struct st_tx_video_session_impl* s,
                                   struct rte_mbuf* pkt_r,
                                   const struct rte_mbuf* pkt_base) {
  struct mt_udp_hdr* hdr = rte_pktmbuf_mtod(pkt_r, struct mt_udp_hdr*);
  struct mt_udp_hdr* hdr_base = rte_pktmbuf_mtod(pkt_base, struct mt_udp_hdr*);

  tv_copy_video_hdr(s, hdr, MTL_SESSION_PORT_R, sizeof(*hdr));
  mt_mbuf_init_ipv4(pkt_r);
  pkt_r->data_len = pkt_base->data_len;
  pkt_r->pkt_len = pkt_r->data_len;
  st_tx_finish_udp_hdr(pkt_r, &hdr->ipv4, &hdr->udp,
                       s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_R]);

  /* copy rtp and payload, assume it's only one segment  */
  size_t hdr_sz = sizeof(*hdr_base);
  void* pd_base = rte_pktmbuf_mtod_offset(pkt_base, void*, hdr_sz);
  void* pd_r = rte_pktmbuf_mtod_offset(pkt_r, void*, hdr_sz);
  size_t pd_len = pkt_base->pkt_len - hdr_sz;
  mt_memcpy(pd_r, pd_base, pd_len);

  return 0;
}

struct tv_st20_pkt {
  struct st_frame_trans* frame_info;
  struct st20_rfc4175_extra_rtp_hdr* e_rtp; /* NULL unless it crosses a line */
  uint32_t offset; /* in the frame; tv_st20_add_line_padding() adds the line padding */
  uint16_t line1_number;
  uint16_t line1_length;
  uint16_t line2_length;
  uint16_t left_len;
  bool single_line;
};

static __rte_always_inline void tv_build_st20_hdr(struct st_tx_video_session_impl* s,
                                                  struct rte_mbuf* pkt,
                                                  struct tv_st20_pkt* p) {
  struct st_rfc4175_video_hdr* hdr = rte_pktmbuf_mtod(pkt, struct st_rfc4175_video_hdr*);
  struct st20_rfc4175_rtp_hdr* rtp = &hdr->rtp;
  struct st20_rfc4175_extra_rtp_hdr* e_rtp = NULL;
  struct st20_tx_ops* ops = &s->ops;
  uint32_t offset;
  uint16_t line1_number, line1_offset;
  uint16_t line1_length = 0, line2_length = 0;
  bool single_line = (ops->packing == ST20_PACKING_GPM_SL);
  struct st_frame_trans* frame_info = &s->st20_frames[s->st20_frame_idx];

  /* copy the basic hdrs: eth, ip, udp, rtp */
  mt_memcpy(hdr, &s->s_hdr[MTL_SESSION_PORT_P], sizeof(*hdr));

#ifdef MTL_SIMULATE_PACKET_DROPS
  tv_simulate_packet_loss(s, &hdr->ipv4, MTL_SESSION_PORT_P);
#endif

  if (s->multi_src_port) hdr->udp.src_port += (s->st20_pkt_idx / 128) % 8;

  /* calculate payload header */
  if (single_line) {
    line1_number = s->st20_pkt_idx / s->st20_pkts_in_line;
    int pixel_in_pkt = (int)(s->st20_pkt_len / s->st20_pg.size * s->st20_pg.coverage);
    line1_offset = pixel_in_pkt * (s->st20_pkt_idx % s->st20_pkts_in_line);
    offset = line1_number * (uint32_t)s->st20_linesize +
             line1_offset / s->st20_pg.coverage * s->st20_pg.size;
  } else {
    offset = s->st20_pkt_len * s->st20_pkt_idx;
    line1_number = offset / s->st20_bytes_in_line;
    line1_offset =
        (offset % s->st20_bytes_in_line) * s->st20_pg.coverage / s->st20_pg.size;
    if (tv_pkt_has_extra_hdr(s, offset))
      e_rtp =
          rte_pktmbuf_mtod_offset(pkt, struct st20_rfc4175_extra_rtp_hdr*, sizeof(*hdr));
  }

  /* update rtp hdr */
  if (s->st20_pkt_idx >= (s->st20_total_pkts - 1)) rtp->base.marker = 1;
  rtp->base.seq_number = htons((uint16_t)s->st20_seq_id);
  rtp->seq_number_ext = htons((uint16_t)(s->st20_seq_id >> 16));
  s->st20_seq_id++;
  uint16_t field = frame_info->tv_meta.second_field ? ST20_SECOND_FIELD : 0x0000;
  rtp->row_number = htons(line1_number | field);
  rtp->row_offset = htons(line1_offset);
  rtp->base.tmstamp = htonl(s->pacing.rtp_time_stamp);

  uint32_t temp =
      single_line
          ? (size_t)((ops->width - line1_offset) / s->st20_pg.coverage * s->st20_pg.size)
          : (s->st20_frame_size - offset);
  uint16_t left_len = RTE_MIN(s->st20_pkt_len, temp);
  rtp->row_length = htons(left_len);

  if (e_rtp) {
    line1_length = (line1_number + 1) * s->st20_bytes_in_line - offset;
    line2_length = s->st20_pkt_len - line1_length;
    rtp->row_length = htons(line1_length);
    e_rtp->row_length = htons(line2_length);
    e_rtp->row_offset = htons(0);
    e_rtp->row_number = htons((line1_number + 1) | field);
    rtp->row_offset = htons(line1_offset | ST20_SRD_OFFSET_CONTINUATION);
  }

  /* update mbuf */
  mt_mbuf_init_ipv4(pkt);

  p->frame_info = frame_info;
  p->e_rtp = e_rtp;
  p->offset = offset;
  p->line1_number = line1_number;
  p->line1_length = line1_length;
  p->line2_length = line2_length;
  p->left_len = left_len;
  p->single_line = single_line;
}

static __rte_always_inline void tv_st20_add_line_padding(
    struct st_tx_video_session_impl* s, struct tv_st20_pkt* p) {
  if (!p->single_line && s->st20_linesize > (size_t)s->st20_bytes_in_line) {
    /* update offset with line padding for copying */
    p->offset = p->offset % s->st20_bytes_in_line + p->line1_number * s->st20_linesize;
  }
}

static __rte_always_inline void tv_st20_copy_cross_line(
    struct st_tx_video_session_impl* s, const struct tv_st20_pkt* p, void* payload) {
  mt_memcpy(payload, p->frame_info->addr + p->offset, p->line1_length);
  mt_memcpy(payload + p->line1_length,
            p->frame_info->addr + s->st20_linesize * (p->line1_number + 1),
            p->line2_length);
}

static int tv_build_st20(struct st_tx_video_session_impl* s, struct rte_mbuf* pkt) {
  struct st_rfc4175_video_hdr* hdr = rte_pktmbuf_mtod(pkt, struct st_rfc4175_video_hdr*);
  struct tv_st20_pkt p;

  tv_build_st20_hdr(s, pkt, &p);
  tv_st20_add_line_padding(s, &p);

  /* copy payload */
  void* payload = p.e_rtp ? (void*)&p.e_rtp[1] : (void*)&hdr[1];
  if (p.e_rtp && s->st20_linesize > (size_t)s->st20_bytes_in_line) {
    /* cross lines with padding case */
    tv_st20_copy_cross_line(s, &p, payload);
  } else {
    mt_memcpy(payload, p.frame_info->addr + p.offset, p.left_len);
  }
  pkt->data_len = sizeof(*hdr) + p.left_len;
  if (p.e_rtp) pkt->data_len += sizeof(*p.e_rtp);
  pkt->pkt_len = pkt->data_len;

  st_tx_finish_udp_hdr(pkt, &hdr->ipv4, &hdr->udp,
                       s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_P]);
  return 0;
}

/* builds the next st20 P pkt, its payload attached or copied to a chained mbuf;
 * -ENOMEM and a stat when no copy mbuf is left for a pkt across padded lines */
static int tv_build_st20_chain(struct st_tx_video_session_impl* s, struct rte_mbuf* pkt,
                               struct rte_mbuf* pkt_chain) {
  struct st_rfc4175_video_hdr* hdr = rte_pktmbuf_mtod(pkt, struct st_rfc4175_video_hdr*);
  struct tv_st20_pkt p;

  tv_build_st20_hdr(s, pkt, &p);
  /* update mbuf */
  pkt->data_len = sizeof(*hdr);
  if (p.e_rtp) pkt->data_len += sizeof(*p.e_rtp);
  pkt->pkt_len = pkt->data_len;
  tv_st20_add_line_padding(s, &p);

  struct st_frame_trans* frame_info = p.frame_info;
  uint32_t offset = p.offset;
  uint16_t left_len = p.left_len;
  if (p.e_rtp && s->st20_linesize > (size_t)s->st20_bytes_in_line) {
    /* cross lines with padding case */
    /* re-allocate from copy chain mempool */
    rte_pktmbuf_free(pkt_chain);
    pkt_chain = rte_pktmbuf_alloc(s->mbuf_mempool_copy_chain);
    if (!pkt_chain) {
      dbg("%s(%d), pkts chain realloc fail %d\n", __func__, s->idx, s->st20_pkt_idx);
      s->port_user_stats.stat_pkts_chain_realloc_fail++;
      return -ENOMEM;
    }
    /* do not attach extbuf, copy to data room */
    tv_st20_copy_cross_line(s, &p, rte_pktmbuf_mtod(pkt_chain, void*));
  } else if (tv_frame_payload_cross_page(s, frame_info, offset, left_len)) {
    /* do not attach extbuf, copy to data room */
    void* payload = rte_pktmbuf_mtod(pkt_chain, void*);
    mt_memcpy(payload, frame_info->addr + offset, left_len);
  } else if (s->tx_direct_chain && s->st20_pkt_idx < s->st20_total_pkts - 1) {
    /* only the last pkt holds the frame: the PMD frees it after the rest completed */
    pkt_chain->buf_addr = frame_info->addr + offset;
    rte_mbuf_iova_set(pkt_chain, tv_frame_get_offset_iova(s, frame_info, offset));
    pkt_chain->buf_len = left_len;
    pkt_chain->data_off = 0;
  } else {
    /* attach payload to chainbuf */
    st_tx_attach_frame(pkt_chain, frame_info, offset,
                       tv_frame_get_offset_iova(s, frame_info, offset), left_len);
  }
  pkt_chain->data_len = pkt_chain->pkt_len = left_len;

  /* chain the pkt */
  rte_pktmbuf_chain(pkt, pkt_chain);
  st_tx_finish_udp_hdr(pkt, &hdr->ipv4, &hdr->udp,
                       s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_P]);
  return 0;
}

static int tv_build_st20_redundant_chain(struct st_tx_video_session_impl* s,
                                         struct rte_mbuf* pkt_r,
                                         const struct rte_mbuf* pkt_base) {
  struct st_rfc4175_video_hdr* hdr =
      rte_pktmbuf_mtod(pkt_r, struct st_rfc4175_video_hdr*);
  struct st_rfc4175_video_hdr* hdr_base =
      rte_pktmbuf_mtod(pkt_base, struct st_rfc4175_video_hdr*);
  struct st20_rfc4175_rtp_hdr* rtp = &hdr->rtp;
  struct st20_rfc4175_rtp_hdr* rtp_base = &hdr_base->rtp;

  tv_copy_video_hdr(s, hdr, MTL_SESSION_PORT_R, sizeof(*hdr));
  /* update rtp */
  mt_memcpy(rtp, rtp_base, sizeof(*rtp));

  /* copy extra if Continuation */
  if (ntohs(rtp->row_offset) & ST20_SRD_OFFSET_CONTINUATION)
    mt_memcpy(&rtp[1], &rtp_base[1], sizeof(struct st20_rfc4175_extra_rtp_hdr));

  st_tx_share_chain(pkt_r, pkt_base, &hdr->ipv4, &hdr->udp,
                    s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_R]);
  return 0;
}

static uint64_t tv_rtp_required_tai(struct st_tx_video_session_impl* s,
                                    struct rte_mbuf* app_pkt) {
  if (!(s->ops.flags & ST20_TX_FLAG_USER_PACING)) return 0;

  uint64_t tai = *RTE_MBUF_DYNFIELD(app_pkt, s->user_tai_offset, uint64_t*);
  if (!tai) {
    /* builder tasklet: no warn here, the stat dump reports the count */
    s->port_user_stats.common.stat_error_user_timestamp++;
    dbg("%s(%d), USER_PACING frame has no TAI, use default pacing\n", __func__, s->idx);
    return 0;
  }
  return tv_pacing_required_tai(s, ST10_TIMESTAMP_FMT_TAI, tai);
}

/* a new app rtp timestamp starts a frame; restamps the pkt on the session's clock */
static __rte_always_inline void tv_rtp_set_tmstamp(struct mtl_main_impl* impl,
                                                   struct st_tx_video_session_impl* s,
                                                   struct rte_mbuf* app_pkt,
                                                   struct st_rfc3550_rtp_hdr* rtp) {
  if (rtp->tmstamp != s->st20_rtp_time) {
    /* start of a new frame */
    s->st20_pkt_idx = 0;
    s->port_user_stats.common.port[MTL_SESSION_PORT_P].frames++;
    if (s->ops.num_port > 1) s->port_user_stats.common.port[MTL_SESSION_PORT_R].frames++;
    s->st20_rtp_time = rtp->tmstamp;
    bool second_field = false;
    if (s->ops.interlaced) {
      struct st20_rfc4175_rtp_hdr* rfc4175 = (struct st20_rfc4175_rtp_hdr*)rtp;
      uint16_t line1_number = ntohs(rfc4175->row_number);
      second_field = !!(line1_number & ST20_SECOND_FIELD);
      if (second_field) {
        s->port_user_stats.stat_interlace_second_field++;
      } else {
        s->port_user_stats.stat_interlace_first_field++;
      }
    }
    tv_pacing_sync(impl, s, tv_rtp_required_tai(s, app_pkt), second_field);
    if (s->ops.flags & ST20_TX_FLAG_USER_TIMESTAMP) {
      s->pacing.rtp_time_stamp = ntohl(rtp->tmstamp);
    } else {
      uint64_t tai_for_rtp_ts;
      if (s->ops.flags & ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH) {
        tai_for_rtp_ts = tv_tai_from_frame_count(s, s->pacing.cur_epochs);
      } else {
        tai_for_rtp_ts = (uint64_t)s->pacing.ptp_time_cursor;
      }
      tai_for_rtp_ts += (uint64_t)s->ops.rtp_timestamp_delta_us * NS_PER_US;
      s->pacing.rtp_time_stamp =
          st10_tai_to_media_clk(tai_for_rtp_ts, s->fps_tm.sampling_clock_rate);
    }
    dbg("%s(%d), rtp time stamp %u\n", __func__, s->idx, s->pacing.rtp_time_stamp);
  }
  /* update rtp time*/
  rtp->tmstamp = htonl(s->pacing.rtp_time_stamp);
}

static int tv_build_rtp(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                        struct rte_mbuf* pkt) {
  struct mt_udp_hdr* hdr = rte_pktmbuf_mtod(pkt, struct mt_udp_hdr*);
  struct st_rfc3550_rtp_hdr* rtp =
      rte_pktmbuf_mtod_offset(pkt, struct st_rfc3550_rtp_hdr*, sizeof(*hdr));

  tv_copy_udp_hdr(s, hdr, MTL_SESSION_PORT_P);
  if (s->multi_src_port) hdr->udp.src_port += (s->st20_pkt_idx / 128) % 8;
  tv_rtp_set_tmstamp(impl, s, pkt, rtp);

  /* update mbuf */
  mt_mbuf_init_ipv4(pkt);

  /* update udp header */
  st_tx_finish_udp_hdr(pkt, &hdr->ipv4, &hdr->udp,
                       s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_P]);
  return 0;
}

static int tv_build_rtp_chain(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s, struct rte_mbuf* pkt,
                              struct rte_mbuf* pkt_chain) {
  struct mt_udp_hdr* hdr = rte_pktmbuf_mtod(pkt, struct mt_udp_hdr*);
  struct st_rfc3550_rtp_hdr* rtp =
      rte_pktmbuf_mtod(pkt_chain, struct st_rfc3550_rtp_hdr*);

  tv_copy_udp_hdr(s, hdr, MTL_SESSION_PORT_P);
  if (s->multi_src_port) hdr->udp.src_port += (s->st20_pkt_idx / 128) % 8;
  tv_rtp_set_tmstamp(impl, s, pkt_chain, rtp);

  /* update mbuf */
  mt_mbuf_init_ipv4(pkt);
  pkt->data_len = sizeof(*hdr);
  pkt->pkt_len = pkt->data_len;

  /* chain the pkt */
  rte_pktmbuf_chain(pkt, pkt_chain);
  st_tx_finish_udp_hdr(pkt, &hdr->ipv4, &hdr->udp,
                       s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_P]);
  return 0;
}

static int tv_build_rtp_redundant_chain(struct st_tx_video_session_impl* s,
                                        struct rte_mbuf* pkt_r,
                                        struct rte_mbuf* pkt_base) {
  struct mt_udp_hdr* hdr = rte_pktmbuf_mtod(pkt_r, struct mt_udp_hdr*);

  tv_copy_udp_hdr(s, hdr, MTL_SESSION_PORT_R);
  st_tx_share_chain(pkt_r, pkt_base, &hdr->ipv4, &hdr->udp,
                    s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_R]);
  return 0;
}

static __rte_always_inline void tv_build_st22_hdr(struct st_tx_video_session_impl* s,
                                                  struct st22_rfc9134_video_hdr* hdr) {
  struct st22_rfc9134_rtp_hdr* rtp = &hdr->rtp;
  struct st22_tx_video_info* st22_info = s->st22_info;

  tv_copy_udp_hdr(s, (struct mt_udp_hdr*)hdr, MTL_SESSION_PORT_P);
  /* copy rtp */
  mt_memcpy(rtp, &st22_info->rtp_hdr[MTL_SESSION_PORT_P], sizeof(*rtp));

  /* update rtp */
  if (s->st20_pkt_idx >= (st22_info->st22_total_pkts - 1)) {
    rtp->base.marker = 1;
    rtp->last_packet = 1;
    dbg("%s(%d), maker on pkt %d(total %d)\n", __func__, s->idx, s->st20_pkt_idx,
        s->st20_total_pkts);
  }
  rtp->base.seq_number = htons((uint16_t)s->st20_seq_id);
  s->st20_seq_id++;
  rtp->base.tmstamp = htonl(s->pacing.rtp_time_stamp);
  uint16_t f_counter = st22_info->frame_idx % 32;
  uint16_t sep_counter = s->st20_pkt_idx / 2048;
  uint16_t p_counter = s->st20_pkt_idx % 2048;
  rtp->p_counter_lo = p_counter;
  rtp->p_counter_hi = p_counter >> 8;
  rtp->sep_counter_lo = sep_counter;
  rtp->sep_counter_hi = sep_counter >> 5;
  rtp->f_counter_lo = f_counter;
  rtp->f_counter_hi = f_counter >> 2;

  if (s->ops.interlaced) {
    struct st_frame_trans* frame_info = &s->st20_frames[s->st20_frame_idx];
    if (frame_info->tx_st22_meta.second_field)
      rtp->interlaced = 0x3;
    else
      rtp->interlaced = 0x2;
  }
}

static int tv_build_st22(struct st_tx_video_session_impl* s, struct rte_mbuf* pkt) {
  struct st22_rfc9134_video_hdr* hdr =
      rte_pktmbuf_mtod(pkt, struct st22_rfc9134_video_hdr*);
  struct st22_tx_video_info* st22_info = s->st22_info;

  tv_build_st22_hdr(s, hdr);

  /* update mbuf */
  mt_mbuf_init_ipv4(pkt);

  uint32_t offset = s->st20_pkt_idx * s->st20_pkt_len;
  uint16_t left_len = RTE_MIN(s->st20_pkt_len, st22_info->cur_frame_size - offset);
  dbg("%s(%d), data len %u on pkt %d(total %d)\n", __func__, s->idx, left_len,
      s->st20_pkt_idx, s->st20_total_pkts);

  /* copy payload */
  struct st_frame_trans* frame_info = &s->st20_frames[s->st20_frame_idx];
  mt_memcpy(&hdr[1], frame_info->addr + offset, left_len);
  pkt->data_len = sizeof(*hdr) + left_len;
  pkt->pkt_len = pkt->data_len;

  st_tx_finish_udp_hdr(pkt, &hdr->ipv4, &hdr->udp,
                       s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_P]);
  return 0;
}

static int tv_build_st22_chain(struct st_tx_video_session_impl* s, struct rte_mbuf* pkt,
                               struct rte_mbuf* pkt_chain) {
  struct st22_rfc9134_video_hdr* hdr =
      rte_pktmbuf_mtod(pkt, struct st22_rfc9134_video_hdr*);
  struct st22_tx_video_info* st22_info = s->st22_info;

  tv_build_st22_hdr(s, hdr);

  /* update mbuf */
  mt_mbuf_init_ipv4(pkt);
  pkt->data_len = sizeof(*hdr);
  pkt->pkt_len = pkt->data_len;

  uint32_t offset = s->st20_pkt_idx * s->st20_pkt_len;
  uint16_t left_len = RTE_MIN(s->st20_pkt_len, st22_info->cur_frame_size - offset);
  dbg("%s(%d), data len %u on pkt %d(total %d)\n", __func__, s->idx, left_len,
      s->st20_pkt_idx, s->st20_total_pkts);

  /* attach payload to chainbuf */
  struct st_frame_trans* frame_info = &s->st20_frames[s->st20_frame_idx];
  if (tv_frame_payload_cross_page(s, frame_info, offset, left_len)) {
    /* do not attach extbuf, copy to data room */
    void* payload = rte_pktmbuf_mtod(pkt_chain, void*);
    mt_memcpy(payload, frame_info->addr + offset, left_len);
  } else { /* attach payload */
    st_tx_attach_frame(pkt_chain, frame_info, offset,
                       tv_frame_get_offset_iova(s, frame_info, offset), left_len);
  }

  pkt_chain->data_len = pkt_chain->pkt_len = left_len;

  /* chain the pkt */
  rte_pktmbuf_chain(pkt, pkt_chain);
  st_tx_finish_udp_hdr(pkt, &hdr->ipv4, &hdr->udp,
                       s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_P]);
  return 0;
}

static int tv_build_st22_redundant_chain(struct st_tx_video_session_impl* s,
                                         struct rte_mbuf* pkt_r,
                                         struct rte_mbuf* pkt_base) {
  struct st22_rfc9134_video_hdr* hdr =
      rte_pktmbuf_mtod(pkt_r, struct st22_rfc9134_video_hdr*);
  struct st22_rfc9134_video_hdr* hdr_base =
      rte_pktmbuf_mtod(pkt_base, struct st22_rfc9134_video_hdr*);

  tv_copy_video_hdr(s, hdr, MTL_SESSION_PORT_R, sizeof(*hdr));
  /* update rtp */
  mt_memcpy(&hdr->rtp, &hdr_base->rtp, sizeof(hdr->rtp));
  st_tx_share_chain(pkt_r, pkt_base, &hdr->ipv4, &hdr->udp,
                    s->eth_ipv4_cksum_offload[MTL_SESSION_PORT_R]);
  return 0;
}

static __rte_always_inline int tv_bulk_flush_inflight(struct st_tx_video_session_impl* s,
                                                      enum mtl_session_port port,
                                                      struct rte_ring* ring,
                                                      unsigned int bulk) {
  if (!s->inflight[port][0]) return 0;
  if (!rte_ring_sp_enqueue_bulk(ring, (void**)&s->inflight[port][0], bulk, NULL))
    return -EBUSY;
  s->inflight[port][0] = NULL;
  return 0;
}

/* a full ring keeps the bulk in inflight[] for the next visit */
static __rte_always_inline int tv_bulk_enqueue(struct st_tx_video_session_impl* s,
                                               enum mtl_session_port port,
                                               struct rte_ring* ring,
                                               struct rte_mbuf** pkts,
                                               unsigned int bulk) {
  if (rte_ring_sp_enqueue_bulk(ring, (void**)pkts, bulk, NULL)) return 0;
  for (unsigned int i = 0; i < bulk; i++) s->inflight[port][i] = pkts[i];
  s->inflight_cnt[port]++;
  return -EBUSY;
}

/* the bulk one visit builds and enqueues on each leg, up to 16 with tv_bulk() */
struct tv_bulk {
  struct rte_mbuf* pkts[ST_TX_VIDEO_MAX_BULK];
  struct rte_mbuf* pkts_r[ST_TX_VIDEO_MAX_BULK];
  union {
    struct rte_mbuf* pkts_chain[ST_TX_VIDEO_MAX_BULK];
    struct rte_mbuf* pkts_rtp[ST_TX_VIDEO_MAX_BULK]; /* the app's, rtp_n of them */
  };
  unsigned int n;
  unsigned int rtp_n;
  bool send_r;
};

static __rte_always_inline int tv_bulk_alloc(struct st_tx_video_session_impl* s,
                                             struct tv_bulk* b) {
  struct rte_mbuf** pkts = b->pkts;
  struct rte_mbuf** pkts_chain = b->pkts_chain;
  struct rte_mbuf** pkts_r = b->pkts_r;
  bool send_r = b->send_r;
  unsigned int bulk = b->n;
  int ret = rte_pktmbuf_alloc_bulk(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P], pkts, bulk);
  if (ret < 0) {
    dbg("%s(%d), pkts alloc fail %d\n", __func__, s->idx, ret);
    return -STI_FRAME_PKT_ALLOC_FAIL;
  }

  if (!s->tx_no_chain) {
    ret = rte_pktmbuf_alloc_bulk(s->mbuf_mempool_chain, pkts_chain, bulk);
    if (ret < 0) {
      dbg("%s(%d), pkts chain alloc fail %d\n", __func__, s->idx, ret);
      rte_pktmbuf_free_bulk(pkts, bulk);
      return -STI_FRAME_PKT_ALLOC_CHAIN_FAIL;
    }
  }

  if (send_r) {
    ret = rte_pktmbuf_alloc_bulk(s->mbuf_mempool_hdr[MTL_SESSION_PORT_R], pkts_r, bulk);
    if (ret < 0) {
      dbg("%s(%d), pkts_r alloc fail %d\n", __func__, s->idx, ret);
      rte_pktmbuf_free_bulk(pkts, bulk);
      if (!s->tx_no_chain) rte_pktmbuf_free_bulk(pkts_chain, bulk);
      return -STI_FRAME_PKT_ALLOC_R_FAIL;
    }
  }

  return 0;
}

/* the stat_build_ret_code values of one burst kind, STI_* */
struct tv_burst_codes {
  int ring_full;
  int inflight;
  int inflight_r;
  int enqueue;
  int enqueue_r;
};

/* checks the P ring has room, retries the legs' inflight bulks; 0 or a negated STI_* */
static __rte_always_inline int tv_burst_begin(struct st_tx_video_session_impl* s,
                                              const struct tv_bulk* b,
                                              const struct tv_burst_codes* codes) {
  if (rte_ring_full(s->ring[MTL_SESSION_PORT_P])) return -codes->ring_full;
  if (tv_bulk_flush_inflight(s, MTL_SESSION_PORT_P, s->ring[MTL_SESSION_PORT_P], b->n) <
      0)
    return -codes->inflight;
  if (b->send_r && tv_bulk_flush_inflight(s, MTL_SESSION_PORT_R,
                                          s->ring[MTL_SESSION_PORT_R], b->n) < 0)
    return -codes->inflight_r;
  return 0;
}

/* records why the burst ends in stat_build_ret_code; all done */
static __rte_always_inline int tv_burst_ret(struct st_tx_video_session_impl* s,
                                            int code) {
  s->stat_build_ret_code = code;
  return MTL_TASKLET_ALL_DONE;
}

/* enqueues the bulk on each leg; a full ring keeps it in inflight[] and records its code,
 * the other leg still tried. Pending, or all done */
static __rte_always_inline int tv_burst_enqueue(struct st_tx_video_session_impl* s,
                                                struct tv_bulk* b,
                                                const struct tv_burst_codes* codes) {
  unsigned int bulk = b->n;
  bool send_r = b->send_r;
  int ret = MTL_TASKLET_HAS_PENDING;

  if (tv_bulk_enqueue(s, MTL_SESSION_PORT_P, s->ring[MTL_SESSION_PORT_P], b->pkts, bulk) <
      0)
    ret = tv_burst_ret(s, -codes->enqueue);
  if (send_r && tv_bulk_enqueue(s, MTL_SESSION_PORT_R, s->ring[MTL_SESSION_PORT_R],
                                b->pkts_r, bulk) < 0)
    ret = tv_burst_ret(s, -codes->enqueue_r);
  return ret;
}

static __rte_always_inline bool tv_frame_needed(
    const struct st_tx_video_session_impl* s) {
  return 0 == s->st20_pkt_idx && ST21_TX_STAT_WAIT_FRAME == s->st20_frame_stat;
}

/* The jobs of one format, NULL for one it has none of. An int job returns 0 to go on or
 * the negated STI_* the visit ends with. */
struct tv_format_ops {
  /* > 0: the frame's pkts follow from the next visit */
  int (*frame_begin)(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s);
  /* true: not yet, any code recorded by the job */
  bool (*wait)(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
               const struct tv_bulk* b);
  int (*alloc)(struct st_tx_video_session_impl* s, struct tv_bulk* b);
  int (*packetize)(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                   struct tv_bulk* b);
  void (*frame_end)(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s);
  struct tv_burst_codes codes;
};

/* one visit of a TX video session: builds a bulk and hands it to the transmitter */
static __rte_always_inline int tv_session_run(struct mtl_main_impl* impl,
                                              struct st_tx_video_session_impl* s,
                                              const struct tv_format_ops* fmt) {
  struct tv_bulk b;
  int ret;

  b.n = s->bulk;
  b.send_r = s->ops.num_port > 1;
  ret = tv_burst_begin(s, &b, &fmt->codes);
  if (ret < 0) return tv_burst_ret(s, ret);
  if (fmt->frame_begin && tv_frame_needed(s)) {
    ret = fmt->frame_begin(impl, s);
    if (ret < 0) return tv_burst_ret(s, ret);
    if (ret > 0) return MTL_TASKLET_HAS_PENDING;
  }
  if (fmt->wait && fmt->wait(impl, s, &b)) return MTL_TASKLET_ALL_DONE;
  ret = fmt->alloc(s, &b);
  if (ret < 0) return tv_burst_ret(s, ret);
  ret = fmt->packetize(impl, s, &b);
  if (ret < 0) return tv_burst_ret(s, ret);
  ret = tv_burst_enqueue(s, &b, &fmt->codes);
  if (fmt->frame_end && s->st20_pkt_idx >= s->st20_total_pkts) fmt->frame_end(impl, s);
  return ret;
}

static int tv_st20_frame_init_meta(struct st_tx_video_session_impl* s,
                                   struct st20_tx_frame_meta* meta) {
  struct st20_tx_ops* ops = &s->ops;

  memset(meta, 0, sizeof(*meta));
  meta->width = ops->width;
  meta->height = ops->height;
  meta->fps = ops->fps;
  meta->fmt = ops->fmt;
  if (ops->interlaced) { /* init second_field but user still can customize also */
    meta->second_field = s->second_field;
  }
  /* point to next epoch */
  meta->epoch = tv_prev_epoch(s) + 1;
  meta->tfmt = ST10_TIMESTAMP_FMT_TAI;
  meta->timestamp = tv_tai_from_frame_count(s, meta->epoch);
  return 0;
}

/* asks the app for its next frame (get_next_frame, timed); 0 or
 * -STI_FRAME_APP_GET_FRAME_BUSY */
static int tv_st20_frame_next(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s, uint16_t* frame_idx,
                              struct st20_tx_frame_meta* meta) {
  struct st20_tx_ops* ops = &s->ops;
  uint64_t tsc_start = 0;
  int ret;

  tv_st20_frame_init_meta(s, meta);
  bool time_measure = mt_sessions_time_measure(impl);
  if (time_measure) tsc_start = mt_get_tsc(impl);
  ret = ops->get_next_frame(ops->priv, frame_idx, meta);
  if (time_measure) tv_stat_app_time(impl, tsc_start, &s->stat_max_next_frame_us);
  if (ret < 0) { /* no frame ready from app */
    if (tv_user_busy(s)) dbg("%s(%d), get_next_frame fail %d\n", __func__, s->idx, ret);
    return -STI_FRAME_APP_GET_FRAME_BUSY;
  }
  return 0;
}

/* keeps the app's meta and user meta on the frame; -STI_FRAME_APP_ERR_USER_META for a
 * user meta that does not fit */
static int tv_st20_frame_set_meta(struct st_tx_video_session_impl* s,
                                  struct st_frame_trans* frame, uint16_t frame_idx,
                                  const struct st20_tx_frame_meta* meta) {
  frame->tv_meta = *meta;
  frame->user_meta_data_size = 0;
  if (!meta->user_meta) return 0;
  if (meta->user_meta_size > frame->user_meta_buffer_size) {
    err("%s(%d), frame %u user meta size %" PRId64 " too large\n", __func__, s->idx,
        frame_idx, meta->user_meta_size);
    return -STI_FRAME_APP_ERR_USER_META;
  }
  s->port_user_stats.stat_user_meta_cnt++;
  mt_memcpy(frame->user_meta, meta->user_meta, meta->user_meta_size);
  frame->user_meta_data_size = meta->user_meta_size;
  return 0;
}

/* sets the frame's start: the app's TAI for user pacing, else the next epoch */
static void tv_st20_frame_sync(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s,
                               struct st_frame_trans* frame,
                               const struct st20_tx_frame_meta* meta) {
  uint64_t required_tai = tv_pacing_required_tai(s, meta->tfmt, meta->timestamp);

  tv_frames_count_field(s, frame->tv_meta.second_field);
  tv_frames_next_field(s, frame->tv_meta.second_field);
  tv_pacing_sync(impl, s, required_tai, frame->tv_meta.second_field);
}

/* stamps the frame's meta: the TAI its RTP timestamp comes from, which may differ from
 * the start tv_pacing_sync() set, and its epoch */
static void tv_st20_frame_stamp(struct st_tx_video_session_impl* s,
                                struct st_frame_trans* frame,
                                const struct st20_tx_frame_meta* meta) {
  struct st_tx_video_pacing* pacing = &s->pacing;

  frame->tv_meta.tfmt = ST10_TIMESTAMP_FMT_TAI;
  frame->tv_meta.timestamp = tv_pacing_rtp_stamp(s, meta->tfmt, meta->timestamp);
  frame->tv_meta.rtp_timestamp = pacing->rtp_time_stamp;
  frame->tv_meta.epoch = pacing->cur_epochs;
}

/* out of line to keep its locals off the burst's stack */
static __rte_noinline int tv_st20_frame_begin(struct mtl_main_impl* impl,
                                              struct st_tx_video_session_impl* s) {
  struct st20_tx_frame_meta meta;
  uint16_t frame_idx = 0;
  int ret;

  if (tv_frames_out(impl, s)) return -STI_FRAME_RECLAIM_WAIT;
  ret = tv_st20_frame_next(impl, s, &frame_idx, &meta);
  if (ret < 0) return ret;
  if (!tv_frames_check_free(s, frame_idx)) return -STI_FRAME_APP_ERR_TX_FRAME;
  struct st_frame_trans* frame = &s->st20_frames[frame_idx];
  ret = tv_st20_frame_set_meta(s, frame, frame_idx, &meta);
  if (ret < 0) return ret;
  tv_frames_take(s, frame, frame_idx);
  s->st20_frame_lines_ready = 0;
  dbg("%s(%d), next_frame_idx %d start\n", __func__, s->idx, frame_idx);
  tv_st20_frame_sync(impl, s, frame, &meta);
  tv_st20_frame_stamp(s, frame, &meta);
  MT_USDT_ST20_TX_FRAME_NEXT(s->mgr->idx, s->idx, frame_idx, frame->addr,
                             s->pacing.rtp_time_stamp);
  if (tv_frame_dump_due(s, MT_USDT_ST20_TX_FRAME_DUMP_ENABLED()))
    tv_usdt_dump_frame(impl, s, frame);
  return 0;
}

/* asks the app for its ready lines until the bulk's are (query_frame_lines_ready, stat);
 * 0 or -STI_FRAME_APP_SLICE_NOT_READY */
static __rte_always_inline int tv_st20_slice_wait(struct st_tx_video_session_impl* s,
                                                  unsigned int bulk) {
  struct st20_tx_ops* ops = &s->ops;
  uint16_t line_number = 0;
  int ret;

  if (ops->packing == ST20_PACKING_GPM_SL) {
    line_number = (s->st20_pkt_idx + bulk) / s->st20_pkts_in_line;
  } else {
    uint32_t offset = s->st20_pkt_len * (s->st20_pkt_idx + bulk);
    line_number = offset / s->st20_bytes_in_line + 1;
  }

  uint32_t height = ops->interlaced ? (ops->height >> 1) : ops->height;
  if (line_number >= height) {
    line_number = height - 1;
  }
  if (line_number >= s->st20_frame_lines_ready) {
    struct st20_tx_slice_meta slice_meta;
    memset(&slice_meta, 0, sizeof(slice_meta));
    ret = ops->query_frame_lines_ready(ops->priv, s->st20_frame_idx, &slice_meta);
    if (ret >= 0) s->st20_frame_lines_ready = slice_meta.lines_ready;
    dbg("%s(%d), need line %u, ready lines %u\n", __func__, s->idx, ops->height,
        s->st20_frame_lines_ready);
    if ((ret < 0) || (line_number >= s->st20_frame_lines_ready)) {
      dbg("%s(%d), line %u not ready, ready lines %u\n", __func__, s->idx, line_number,
          s->st20_frame_lines_ready);
      s->port_user_stats.stat_lines_not_ready++;
      s->st20_frame_lines_waited = true;
      return -STI_FRAME_APP_SLICE_NOT_READY;
    }
  }
  return 0;
}

/* true while a slice bulk's lines are not ready, its code recorded; measures the lead of
 * a bulk inside a frame */
static __rte_always_inline bool tv_st20_bulk_wait(struct mtl_main_impl* impl,
                                                  struct st_tx_video_session_impl* s,
                                                  const struct tv_bulk* b) {
  MTL_MAY_UNUSED(impl);
  if (s->ops.type == ST20_TYPE_SLICE_LEVEL) {
    int ret = tv_st20_slice_wait(s, b->n);
    if (ret < 0) {
      tv_burst_ret(s, ret);
      return true;
    }
  }
  /* pkts of a frame that waited for its lines are due before they are built */
  if (s->st20_pkt_idx && !s->st20_frame_lines_waited) tv_pacing_lead_visit(s);
  return false;
}

/* ends an st20 frame, its slice wait reset */
static __rte_always_inline void tv_st20_frame_end(struct mtl_main_impl* impl,
                                                  struct st_tx_video_session_impl* s) {
  s->st20_frame_lines_waited = false;
  tv_frame_end(impl, s);
}

/* gives back the bulk whose pkt at failed found no copy chain mbuf, and steps the session
 * back to the bulk's first pkt, which the next visit builds again */
static __rte_noinline int tv_st20_bulk_drop(struct st_tx_video_session_impl* s,
                                            struct tv_bulk* b, struct rte_mbuf** failed) {
  unsigned int bulk = b->n;
  unsigned int i = (unsigned int)(failed - b->pkts);

  rte_pktmbuf_free_bulk(b->pkts, bulk);
  rte_pktmbuf_free_bulk(&b->pkts_chain[i + 1], bulk - i - 1);
  if (b->send_r) {
    rte_pktmbuf_free_bulk(b->pkts_r, bulk);
    s->port_user_stats.common.port[MTL_SESSION_PORT_R].build -= i;
  }
  s->port_user_stats.common.port[MTL_SESSION_PORT_P].build -= i;
  s->st20_pkt_idx -= (int)i;
  s->st20_seq_id -= i + 1;
  return -STI_FRAME_PKT_ALLOC_COPY_FAIL;
}

/* builds, stamps and counts the bulk's st20 pkts on each leg (stats); past the frame,
 * dummies. 0, or -STI_FRAME_PKT_ALLOC_COPY_FAIL with the bulk given back */
static __rte_always_inline int tv_st20_build_pkts(struct mtl_main_impl* impl,
                                                  struct st_tx_video_session_impl* s,
                                                  struct tv_bulk* b) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  struct rte_mbuf** pkts = b->pkts;
  struct rte_mbuf** pkts_chain = b->pkts_chain;
  struct rte_mbuf** pkts_r = b->pkts_r;
  bool send_r = b->send_r;
  unsigned int bulk = b->n;

  MTL_MAY_UNUSED(impl);
  bool stamp_all = s->stamp_all;
  long double tsc_cursor = pacing->tsc_time_cursor;
  long double ptp_cursor = pacing->ptp_time_cursor;

  for (unsigned int i = 0; i < bulk; i++) {
    bool stamp = stamp_all || !s->st20_pkt_idx;

    st_tx_mbuf_set_priv(pkts[i], &s->st20_frames[s->st20_frame_idx]);
    if (s->st20_pkt_idx >= s->st20_total_pkts) {
      s->port_user_stats.stat_pkts_dummy++;
      if (!s->tx_no_chain) rte_pktmbuf_free(pkts_chain[i]);
      st_tx_mbuf_set_idx(pkts[i], ST_TX_DUMMY_PKT_IDX);
    } else {
      if (s->tx_no_chain)
        tv_build_st20(s, pkts[i]);
      else if (unlikely(tv_build_st20_chain(s, pkts[i], pkts_chain[i]) < 0))
        return tv_st20_bulk_drop(s, b, &pkts[i]);
      st_tx_mbuf_set_idx(pkts[i], s->st20_pkt_idx);
      s->port_user_stats.common.port[MTL_SESSION_PORT_P].build++;
    }
    if (stamp)
      tv_pacing_stamp_at(pkts[i], (uint64_t)tsc_cursor, (uint64_t)ptp_cursor,
                         pacing->vrx_room_ns);

    if (send_r) {
      st_tx_mbuf_set_priv(pkts_r[i], &s->st20_frames[s->st20_frame_idx]);
      if (s->st20_pkt_idx >= s->st20_total_pkts) {
        st_tx_mbuf_set_idx(pkts_r[i], ST_TX_DUMMY_PKT_IDX);
      } else {
        if (s->tx_no_chain) {
          tv_build_st20_redundant(s, pkts_r[i], pkts[i]);
        } else
          tv_build_st20_redundant_chain(s, pkts_r[i], pkts[i]);
        st_tx_mbuf_set_idx(pkts_r[i], s->st20_pkt_idx);
        s->port_user_stats.common.port[MTL_SESSION_PORT_R].build++;
      }
      if (stamp)
        tv_pacing_stamp_at(pkts_r[i], (uint64_t)tsc_cursor, (uint64_t)ptp_cursor,
                           pacing->vrx_room_ns);
    }

    tsc_cursor += pacing->trs;
    ptp_cursor += pacing->trs;
    s->st20_pkt_idx++;
  }
  pacing->tsc_time_cursor = tsc_cursor;
  pacing->ptp_time_cursor = ptp_cursor;
  return 0;
}

static const struct tv_format_ops tv_st20_ops = {
    .frame_begin = tv_st20_frame_begin,
    .wait = tv_st20_bulk_wait,
    .alloc = tv_bulk_alloc,
    .packetize = tv_st20_build_pkts,
    .frame_end = tv_st20_frame_end,
    .codes =
        {
            .ring_full = STI_FRAME_RING_FULL,
            .inflight = STI_FRAME_INFLIGHT_ENQUEUE_FAIL,
            .inflight_r = STI_FRAME_INFLIGHT_R_ENQUEUE_FAIL,
            .enqueue = STI_FRAME_PKT_ENQUEUE_FAIL,
            .enqueue_r = STI_FRAME_PKT_R_ENQUEUE_FAIL,
        },
};

/* the level between the instance and the run function: it folds the constant table, so
 * the instance calls each job directly and inlines it early */
static __rte_always_inline int tv_st20_run(struct mtl_main_impl* impl,
                                           struct st_tx_video_session_impl* s) {
  return tv_session_run(impl, s, &tv_st20_ops);
}

static int tv_build_st20_burst(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s) {
  return tv_st20_run(impl, s);
}

/* dequeues the burst's app pkts, first dropping the cut frame after a resync (app told
 * per pkt); 0 when the app has not enough */
static unsigned int tv_rtp_dequeue(struct st_tx_video_session_impl* s,
                                   struct rte_mbuf** pkts_rtp, unsigned int pkts_bulk) {
  if (unlikely(s->rtp_drop_frame)) {
    struct rte_mbuf* pkt;
    while (rte_ring_sc_dequeue(s->packet_ring, (void**)&pkt) == 0) {
      s->ops.notify_rtp_done(s->ops.priv);
      if (tv_rtp_pkt_tmstamp(s, pkt) != s->st20_rtp_time) {
        s->rtp_drop_frame = false;
        s->rtp_pending_pkt = pkt;
        break;
      }
      rte_pktmbuf_free(pkt);
    }
    if (s->rtp_drop_frame) return 0;
  }
  unsigned int have = s->rtp_pending_pkt ? 1 : 0;
  if (have) pkts_rtp[0] = s->rtp_pending_pkt;
  if (pkts_bulk > have &&
      !mt_rte_ring_sc_dequeue_bulk(s->packet_ring, (void**)&pkts_rtp[have],
                                   pkts_bulk - have, NULL))
    return 0;
  s->rtp_pending_pkt = NULL;
  return pkts_bulk;
}

static __rte_always_inline unsigned int tv_rtp_pkts_bulk(
    const struct st_tx_video_session_impl* s, unsigned int bulk) {
  int pkts_remaining = s->st20_total_pkts - s->st20_pkt_idx;
  bool eof = (pkts_remaining > 0) && ((unsigned int)pkts_remaining < bulk) ? true : false;

  if (eof) dbg("%s(%d), pkts_bulk 1 pkt idx %d\n", __func__, s->idx, s->st20_pkt_idx);
  return eof ? 1 : bulk;
}

/* dequeues the burst's app pkts and tells the app (notify_rtp_done), or counts it busy;
 * 0 or -STI_RTP_APP_DEQUEUE_FAIL */
static __rte_always_inline int tv_rtp_take(struct st_tx_video_session_impl* s,
                                           struct rte_mbuf** pkts_rtp,
                                           unsigned int pkts_bulk) {
  if (!tv_rtp_dequeue(s, pkts_rtp, pkts_bulk)) {
    if (tv_user_busy(s))
      dbg("%s(%d), rtp pkts not ready, ring cnt %d\n", __func__, s->idx,
          rte_ring_count(s->packet_ring));
    return -STI_RTP_APP_DEQUEUE_FAIL;
  }
  s->stat_user_busy_first = true;
  s->ops.notify_rtp_done(s->ops.priv);
  return 0;
}

/* takes the app pkts, then the headers they are built in. Copy mode (tx_no_chain)
 * builds P in the app pkts, so takes P headers for the dummies only; frees the app pkts
 * on failure */
static __rte_always_inline int tv_rtp_alloc_bulk(struct st_tx_video_session_impl* s,
                                                 struct tv_bulk* b) {
  struct rte_mbuf** pkts = b->pkts;
  struct rte_mbuf** pkts_r = b->pkts_r;
  struct rte_mbuf** pkts_rtp = b->pkts_rtp;
  bool send_r = b->send_r;
  unsigned int bulk = b->n;
  unsigned int pkts_bulk = tv_rtp_pkts_bulk(s, bulk);

  b->rtp_n = pkts_bulk;
  int ret = tv_rtp_take(s, pkts_rtp, pkts_bulk);
  if (ret < 0) return ret;
  uint16_t alloc_begin = s->tx_no_chain ? pkts_bulk : 0;
  uint16_t alloc_bulk = s->tx_no_chain ? bulk - pkts_bulk : bulk;
  ret = alloc_bulk ? rte_pktmbuf_alloc_bulk(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P],
                                            &pkts[alloc_begin], alloc_bulk)
                   : 0;
  if (ret < 0) {
    dbg("%s(%d), pkts alloc fail %d\n", __func__, s->idx, ret);
    rte_pktmbuf_free_bulk(pkts_rtp, pkts_bulk);
    return -STI_RTP_PKT_ALLOC_FAIL;
  }
  if (send_r) {
    ret = rte_pktmbuf_alloc_bulk(s->mbuf_mempool_hdr[MTL_SESSION_PORT_R], pkts_r, bulk);
    if (ret < 0) {
      dbg("%s(%d), pkts_r alloc fail %d\n", __func__, s->idx, ret);
      rte_pktmbuf_free_bulk(&pkts[alloc_begin], alloc_bulk);
      rte_pktmbuf_free_bulk(pkts_rtp, pkts_bulk);
      return -STI_RTP_PKT_ALLOC_FAIL;
    }
  }
  return 0;
}

/* builds, stamps and counts a pkt on each leg from each app pkt (stats), then fills the
 * bulk with dummies */
static __rte_always_inline int tv_rtp_build_pkts(struct mtl_main_impl* impl,
                                                 struct st_tx_video_session_impl* s,
                                                 struct tv_bulk* b) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  struct rte_mbuf** pkts = b->pkts;
  struct rte_mbuf** pkts_r = b->pkts_r;
  struct rte_mbuf** pkts_rtp = b->pkts_rtp;
  bool send_r = b->send_r;
  unsigned int bulk = b->n;
  unsigned int pkts_bulk = b->rtp_n;

  for (unsigned int i = 0; i < pkts_bulk; i++) {
    if (s->tx_no_chain) {
      pkts[i] = pkts_rtp[i];
      tv_build_rtp(impl, s, pkts[i]);
    } else {
      tv_build_rtp_chain(impl, s, pkts[i], pkts_rtp[i]);
    }
    st_tx_mbuf_set_idx(pkts[i], s->st20_pkt_idx);
    tv_pacing_stamp(pkts[i], pacing);
    s->port_user_stats.common.port[MTL_SESSION_PORT_P].build++;

    if (send_r) {
      if (s->tx_no_chain)
        tv_build_st20_redundant(s, pkts_r[i], pkts[i]);
      else
        tv_build_rtp_redundant_chain(s, pkts_r[i], pkts[i]);
      st_tx_mbuf_set_idx(pkts_r[i], s->st20_pkt_idx);
      tv_pacing_stamp(pkts_r[i], pacing);
      s->port_user_stats.common.port[MTL_SESSION_PORT_R].build++;
    }

    tv_pacing_forward(pacing);
    s->st20_pkt_idx++;
  }

  /* build dummy bulk pkts to satisfy video transmitter which is bulk based */
  for (unsigned int i = pkts_bulk; i < bulk; i++) {
    st_tx_mbuf_set_idx(pkts[i], ST_TX_DUMMY_PKT_IDX);
    tv_pacing_stamp(pkts[i], pacing);
    if (send_r) {
      st_tx_mbuf_set_idx(pkts_r[i], ST_TX_DUMMY_PKT_IDX);
      tv_pacing_stamp(pkts_r[i], pacing);
    }
    s->port_user_stats.stat_pkts_dummy++;
  }
  return 0;
}

static const struct tv_format_ops tv_rtp_ops = {
    .alloc = tv_rtp_alloc_bulk,
    .packetize = tv_rtp_build_pkts,
    .codes =
        {
            .ring_full = STI_RTP_RING_FULL,
            .inflight = STI_RTP_INFLIGHT_ENQUEUE_FAIL,
            .inflight_r = STI_RTP_INFLIGHT_R_ENQUEUE_FAIL,
            .enqueue = STI_RTP_PKT_ENQUEUE_FAIL,
            .enqueue_r = STI_RTP_PKT_R_ENQUEUE_FAIL,
        },
};

static __rte_always_inline int tv_rtp_run(struct mtl_main_impl* impl,
                                          struct st_tx_video_session_impl* s) {
  return tv_session_run(impl, s, &tv_rtp_ops);
}

static int tv_build_rtp_burst(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s) {
  return tv_rtp_run(impl, s);
}

static int tv_st22_frame_init_meta(struct st_tx_video_session_impl* s,
                                   struct st22_tx_frame_meta* meta) {
  struct st20_tx_ops* ops = &s->ops;

  memset(meta, 0, sizeof(*meta));
  meta->width = ops->width;
  meta->height = ops->height;
  meta->fps = ops->fps;
  meta->codestream_size = s->st22_codestream_size;
  if (ops->interlaced) { /* init second_field but user still can customize also */
    meta->second_field = s->second_field;
  }
  /* point to next epoch */
  meta->epoch = tv_prev_epoch(s) + 1;
  meta->tfmt = ST10_TIMESTAMP_FMT_TAI;
  meta->timestamp = tv_tai_from_frame_count(s, meta->epoch);
  return 0;
}

static int tv_st22_usdt_dump_codestream(struct mtl_main_impl* impl,
                                        struct st_tx_video_session_impl* s,
                                        struct st_frame_trans* frame, size_t size) {
  struct st_tx_video_sessions_mgr* mgr = s->mgr;
  int idx = s->idx;
  int fd;
  char usdt_dump_path[64];
  struct st20_tx_ops* ops = &s->ops;
  uint64_t tsc_s = mt_get_tsc(impl);

  snprintf(usdt_dump_path, sizeof(usdt_dump_path),
           "imtl_usdt_st22tx_m%ds%d_%d_%d_XXXXXX.raw", mgr->idx, idx, ops->width,
           ops->height);
  fd = mt_mkstemps(usdt_dump_path, strlen(".raw"));
  if (fd < 0) {
    err("%s(%d), mkstemps %s fail %d\n", __func__, idx, usdt_dump_path, fd);
    return fd;
  }

  /* write frame to dump file */
  ssize_t n = write(fd, frame->addr, size);
  if ((size_t)n != size) {
    warn("%s(%d), write fail %" PRIu64 "\n", __func__, idx, n);
  } else {
    MT_USDT_ST22_TX_FRAME_DUMP(mgr->idx, s->idx, usdt_dump_path, frame->addr, n);
  }

  info("%s(%d), write %" PRIu64 " to %s(fd:%d), time %fms\n", __func__, idx, n,
       usdt_dump_path, fd, (float)(mt_get_tsc(impl) - tsc_s) / NS_PER_MS);
  close(fd);
  return 0;
}

/* asks the app for its next codestream (get_next_frame, timed); 0 or
 * -STI_ST22_APP_GET_FRAME_BUSY */
static int tv_st22_frame_next(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s, uint16_t* frame_idx,
                              struct st22_tx_frame_meta* meta) {
  uint64_t tsc_start = 0;
  int ret;

  tv_st22_frame_init_meta(s, meta);
  bool time_measure = mt_sessions_time_measure(impl);
  if (time_measure) tsc_start = mt_get_tsc(impl);
  ret = s->st22_info->get_next_frame(s->ops.priv, frame_idx, meta);
  if (time_measure) tv_stat_app_time(impl, tsc_start, &s->stat_max_next_frame_us);
  if (ret < 0) { /* no frame ready from app */
    if (tv_user_busy(s)) dbg("%s(%d), get_next_frame fail %d\n", __func__, s->idx, ret);
    return -STI_ST22_APP_GET_FRAME_BUSY;
  }
  return 0;
}

/* hands back (notify_frame_done) a codestream of no size or past the frame's;
 * -STI_ST22_APP_GET_FRAME_ERR_SIZE */
static int tv_st22_frame_check_size(struct st_tx_video_session_impl* s,
                                    uint16_t frame_idx,
                                    const struct st22_tx_frame_meta* meta) {
  size_t codestream_size = meta->codestream_size;

  if ((codestream_size <= s->st22_codestream_size) && codestream_size) return 0;
  err("%s(%d), invalid codestream size %" PRIu64 ", allowed %" PRIu64 "\n", __func__,
      s->idx, codestream_size, s->st22_codestream_size);
  struct st22_tx_frame_meta done = *meta;
  done.status = ST_FRAME_STATUS_DROPPED;
  tv_notify_meta_done(s, frame_idx, NULL, &done);
  return -STI_ST22_APP_GET_FRAME_ERR_SIZE;
}

/* the pkts of the boxes and the codestream */
static void tv_st22_frame_pkts(struct st_tx_video_session_impl* s,
                               size_t codestream_size) {
  struct st22_tx_video_info* st22_info = s->st22_info;
  size_t frame_size = codestream_size + s->st22_box_hdr_length;

  st22_info->st22_total_pkts = (int)(frame_size / s->st20_pkt_len);
  if (frame_size % s->st20_pkt_len) st22_info->st22_total_pkts++;
  s->st20_total_pkts = st22_info->st22_total_pkts;
  st22_info->cur_frame_size = frame_size;
}

/* sets the trs of the codestream and its start: the app's TAI for user pacing, else the
 * next epoch */
static void tv_st22_frame_sync(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s,
                               struct st_frame_trans* frame,
                               const struct st22_tx_frame_meta* meta) {
  uint64_t required_tai = tv_pacing_required_tai(s, meta->tfmt, meta->timestamp);

  tv_frames_count_field(s, frame->tx_st22_meta.second_field);
  tv_frames_next_field(s, frame->tx_st22_meta.second_field);
  tv_pacing_set_trs(s, s->st22_info->st22_total_pkts);
  tv_pacing_sync(impl, s, required_tai, frame->tx_st22_meta.second_field);
}

/* stamps the frame's meta as tv_st20_frame_stamp() does */
static void tv_st22_frame_stamp(struct st_tx_video_session_impl* s,
                                struct st_frame_trans* frame,
                                const struct st22_tx_frame_meta* meta) {
  struct st_tx_video_pacing* pacing = &s->pacing;

  frame->tx_st22_meta.tfmt = ST10_TIMESTAMP_FMT_TAI;
  frame->tx_st22_meta.timestamp = tv_pacing_rtp_stamp(s, meta->tfmt, meta->timestamp);
  frame->tx_st22_meta.epoch = pacing->cur_epochs;
  frame->tx_st22_meta.rtp_timestamp = pacing->rtp_time_stamp;
}

/* out of line to keep its locals off the burst's stack; the codestream's pkts follow from
 * the next visit */
static __rte_noinline int tv_st22_frame_begin(struct mtl_main_impl* impl,
                                              struct st_tx_video_session_impl* s) {
  struct st22_tx_video_info* st22_info = s->st22_info;
  struct st22_tx_frame_meta meta;
  uint16_t frame_idx;
  int ret;

  if (tv_frames_out(impl, s)) return -STI_FRAME_RECLAIM_WAIT;
  ret = tv_st22_frame_next(impl, s, &frame_idx, &meta);
  if (ret < 0) return ret;
  if (!tv_frames_check_free(s, frame_idx)) return -STI_ST22_APP_ERR_TX_FRAME;
  ret = tv_st22_frame_check_size(s, frame_idx, &meta);
  if (ret < 0) return ret;
  struct st_frame_trans* frame = &s->st20_frames[frame_idx];
  frame->tx_st22_meta = meta;
  tv_frames_take(s, frame, frame_idx);
  tv_st22_frame_pkts(s, meta.codestream_size);
  tv_st22_frame_sync(impl, s, frame, &meta);
  tv_st22_frame_stamp(s, frame, &meta);
  MT_USDT_ST22_TX_FRAME_NEXT(s->mgr->idx, s->idx, frame_idx, frame->addr,
                             s->pacing.rtp_time_stamp, meta.codestream_size);
  if (tv_frame_dump_due(s, MT_USDT_ST22_TX_FRAME_DUMP_ENABLED()))
    tv_st22_usdt_dump_codestream(impl, s, frame, st22_info->cur_frame_size);
  dbg("%s(%d), next_frame_idx %d(%d pkts) start\n", __func__, s->idx, frame_idx,
      s->st20_total_pkts);
  dbg("%s(%d), codestream_size %" PRId64 "(%d st22 pkts) time_stamp %u\n", __func__,
      s->idx, meta.codestream_size, st22_info->st22_total_pkts, s->pacing.rtp_time_stamp);
  return 1;
}

static __rte_always_inline bool tv_st22_frame_wait(struct mtl_main_impl* impl,
                                                   struct st_tx_video_session_impl* s,
                                                   const struct tv_bulk* b) {
  MTL_MAY_UNUSED(b);
  if (s->st20_pkt_idx || ST21_TX_STAT_SENDING_PKTS != s->st20_frame_stat) return false;
  uint64_t tsc_time_frame_start = s->pacing.tsc_time_frame_start;
  if (!tsc_time_frame_start) return false;
  if (mt_get_tsc(impl) < tsc_time_frame_start) return true;
  s->pacing.tsc_time_frame_start = 0; /* time reach, clear now */
  return false;
}

/* fills the bulk with references to each leg's pad, past the codestream (dummy stat) */
static __rte_always_inline void tv_st22_pad_pkts(struct st_tx_video_session_impl* s,
                                                 struct tv_bulk* b) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  struct rte_mbuf** pkts = b->pkts;
  struct rte_mbuf** pkts_r = b->pkts_r;
  bool send_r = b->send_r;
  unsigned int bulk = b->n;
  struct rte_mbuf* pad = s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL];
  struct rte_mbuf* pad_r = s->pad[MTL_SESSION_PORT_R][ST20_PKT_TYPE_NORMAL];

  for (unsigned int i = 0; i < bulk; i++) {
    dbg("%s(%d), pad on pkt %d\n", __func__, s->idx, s->st20_pkt_idx);
    pkts[i] = pad;
    rte_mbuf_refcnt_update(pad, 1);
    st_tx_mbuf_set_idx(pkts[i], s->st20_pkt_idx);
    tv_pacing_stamp(pkts[i], pacing);

    if (send_r) {
      pkts_r[i] = pad_r;
      rte_mbuf_refcnt_update(pad_r, 1);
      st_tx_mbuf_set_idx(pkts_r[i], s->st20_pkt_idx);
    }

    tv_pacing_forward(pacing);
    s->st20_pkt_idx++;
    s->port_user_stats.stat_pkts_dummy++;
  }
}

/* builds, stamps and counts the bulk's st22 pkts on each leg (stats); past the
 * codestream, dummies */
static __rte_always_inline void tv_st22_build_pkts(struct st_tx_video_session_impl* s,
                                                   struct tv_bulk* b) {
  struct st22_tx_video_info* st22_info = s->st22_info;
  struct st_tx_video_pacing* pacing = &s->pacing;
  struct rte_mbuf** pkts = b->pkts;
  struct rte_mbuf** pkts_chain = b->pkts_chain;
  struct rte_mbuf** pkts_r = b->pkts_r;
  bool send_r = b->send_r;
  unsigned int bulk = b->n;

  for (unsigned int i = 0; i < bulk; i++) {
    if (s->st20_pkt_idx >= st22_info->st22_total_pkts) {
      dbg("%s(%d), pad on pkt %d\n", __func__, s->idx, s->st20_pkt_idx);
      s->port_user_stats.stat_pkts_dummy++;
      if (!s->tx_no_chain) rte_pktmbuf_free(pkts_chain[i]);
      st_tx_mbuf_set_idx(pkts[i], ST_TX_DUMMY_PKT_IDX);
    } else {
      if (s->tx_no_chain)
        tv_build_st22(s, pkts[i]);
      else
        tv_build_st22_chain(s, pkts[i], pkts_chain[i]);
      st_tx_mbuf_set_idx(pkts[i], s->st20_pkt_idx);
      s->port_user_stats.common.port[MTL_SESSION_PORT_P].build++;
    }
    st_tx_mbuf_set_priv(pkts[i], &s->st20_frames[s->st20_frame_idx]);
    tv_pacing_stamp(pkts[i], pacing);

    if (send_r) {
      st_tx_mbuf_set_priv(pkts_r[i], &s->st20_frames[s->st20_frame_idx]);
      if (s->st20_pkt_idx >= st22_info->st22_total_pkts) {
        st_tx_mbuf_set_idx(pkts_r[i], ST_TX_DUMMY_PKT_IDX);
      } else {
        if (s->tx_no_chain)
          tv_build_st20_redundant(s, pkts_r[i], pkts[i]);
        else
          tv_build_st22_redundant_chain(s, pkts_r[i], pkts[i]);
        st_tx_mbuf_set_idx(pkts_r[i], s->st20_pkt_idx);
        s->port_user_stats.common.port[MTL_SESSION_PORT_R].build++;
      }
      tv_pacing_stamp(pkts_r[i], pacing);
    }

    tv_pacing_forward(pacing);
    s->st20_pkt_idx++;
  }
}

/* ends an st22 frame, the next codestream counted */
static __rte_always_inline void tv_st22_frame_end(struct mtl_main_impl* impl,
                                                  struct st_tx_video_session_impl* s) {
  s->st22_info->frame_idx++;
  tv_frame_end(impl, s);
}

static __rte_always_inline bool tv_st22_past_codestream(
    const struct st_tx_video_session_impl* s) {
  return s->st20_pkt_idx >= s->st22_info->st22_total_pkts;
}

/* past the codestream the bulk is the pad's, taken by tv_st22_packetize() */
static __rte_always_inline int tv_st22_alloc_bulk(struct st_tx_video_session_impl* s,
                                                  struct tv_bulk* b) {
  return tv_st22_past_codestream(s) ? 0 : tv_bulk_alloc(s, b);
}

static __rte_always_inline int tv_st22_packetize(struct mtl_main_impl* impl,
                                                 struct st_tx_video_session_impl* s,
                                                 struct tv_bulk* b) {
  MTL_MAY_UNUSED(impl);
  if (tv_st22_past_codestream(s))
    tv_st22_pad_pkts(s, b);
  else
    tv_st22_build_pkts(s, b);
  return 0;
}

static const struct tv_format_ops tv_st22_ops = {
    .frame_begin = tv_st22_frame_begin,
    .wait = tv_st22_frame_wait,
    .alloc = tv_st22_alloc_bulk,
    .packetize = tv_st22_packetize,
    .frame_end = tv_st22_frame_end,
    .codes =
        {
            .ring_full = STI_ST22_RING_FULL,
            .inflight = STI_ST22_INFLIGHT_ENQUEUE_FAIL,
            .inflight_r = STI_ST22_INFLIGHT_R_ENQUEUE_FAIL,
            .enqueue = STI_ST22_PKT_ENQUEUE_FAIL,
            .enqueue_r = STI_ST22_PKT_R_ENQUEUE_FAIL,
        },
};

static __rte_always_inline int tv_st22_run(struct mtl_main_impl* impl,
                                           struct st_tx_video_session_impl* s) {
  return tv_session_run(impl, s, &tv_st22_ops);
}

static int tv_build_st22_burst(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s) {
  return tv_st22_run(impl, s);
}

void tv_select_build_burst(struct st_tx_video_session_impl* s) {
  if (tv_is_st22_frame(s))
    s->build_burst = tv_build_st22_burst;
  else if (st20_is_frame_type(s->ops.type))
    s->build_burst = tv_build_st20_burst;
  else
    s->build_burst = tv_build_rtp_burst;
}

static int tv_st20_no_next_frame(void* priv, uint16_t* next_frame_idx,
                                 struct st20_tx_frame_meta* meta) {
  MTL_MAY_UNUSED(priv);
  MTL_MAY_UNUSED(meta);
  *next_frame_idx = 0;
  return -EBUSY;
}

static int tv_st22_no_next_frame(void* priv, uint16_t* next_frame_idx,
                                 struct st22_tx_frame_meta* meta) {
  MTL_MAY_UNUSED(priv);
  MTL_MAY_UNUSED(meta);
  *next_frame_idx = 0;
  return -EBUSY;
}

/* whether the builder can build no pkt more, but of a new frame or of new app pkts */
static bool tv_build_idle(const struct st_tx_video_session_impl* s) {
  if (tv_is_rtp(s)) {
    unsigned int have = rte_ring_count(s->packet_ring) + (s->rtp_pending_pkt ? 1 : 0);
    return have < tv_rtp_pkts_bulk(s, s->bulk);
  }
  /* a slice frame may wait for lines that the app never gives */
  return s->st20_frame_stat == ST21_TX_STAT_WAIT_FRAME ||
         s->stat_build_ret_code == -STI_FRAME_APP_SLICE_NOT_READY;
}

/* all pkts of the frames that the session took are with the port, under its lock */
bool tv_empty(struct st_tx_video_session_impl* s) {
  if (!s->active) return true;
  if (!tv_build_idle(s)) return false;
  for (int i = 0; i < s->ops.num_port; i++) {
    if (s->inflight[i][0] || s->trs_inflight_num[i] || s->trs_inflight_num2[i] ||
        !rte_ring_empty(s->ring[i]))
      return false;
    /* the NIC holds the pkts to their launch time, and the flush does not wait for it */
    if (s->pacing_way[i] == ST21_TX_PACING_WAY_TSN &&
        mt_get_ptp_time(s->impl, mt_port_logic2phy(s->port_maps, i)) <
            s->pacing.ptp_time_cursor)
      return false;
  }
  return true;
}

/* st_tx_drain(), under the session's lock */
bool tv_drained(struct st_tx_video_session_impl* s) {
  if (!s->active) return true;
  if (s->ops.get_next_frame != tv_st20_no_next_frame) {
    s->ops.get_next_frame = tv_st20_no_next_frame;
    /* only a visit from now on tells whether the app's last lines are built */
    s->stat_build_ret_code = 0;
  }
  if (s->st22_info) s->st22_info->get_next_frame = tv_st22_no_next_frame;
  return tv_empty(s);
}

/* receives each leg's rtcp pkts; the rtcp tx resends the pkts their nacks ask for */
static int tv_visit_rtcp(struct st_tx_video_session_impl* s) {
  struct rte_mbuf* mbuf[ST_TX_VIDEO_RTCP_BURST_SIZE];
  uint16_t rv;
  int num_port = s->ops.num_port;

  for (int s_port = 0; s_port < num_port; s_port++) {
    if (!s->rtcp_q[s_port]) continue;

    rv = mt_rxq_burst(s->rtcp_q[s_port], &mbuf[0], ST_TX_VIDEO_RTCP_BURST_SIZE);
    if (rv) {
      for (uint16_t i = 0; i < rv; i++) {
        // rte_pktmbuf_dump(stdout, mbuf[i], mbuf[i]->pkt_len);
        uint16_t data_len = rte_pktmbuf_data_len(mbuf[i]);
        if (data_len < sizeof(struct mt_udp_hdr)) continue; /* runt, no rtcp payload */
        struct mt_udp_hdr* hdr = rte_pktmbuf_mtod(mbuf[i], struct mt_udp_hdr*);
        /* the rtcp offset below is correct only for an ipv4 header with no options */
        if ((hdr->ipv4.version_ihl & RTE_IPV4_HDR_IHL_MASK) != RTE_IPV4_MIN_IHL) continue;
        uint16_t dgram_len = ntohs(hdr->udp.dgram_len);
        if (dgram_len < sizeof(struct rte_udp_hdr)) continue;
        /* a frame can hold ethernet padding after the udp datagram. Give the parser
         * only the bytes that the udp header declares and that the mbuf holds. */
        size_t rtcp_len = RTE_MIN((size_t)(data_len - sizeof(struct mt_udp_hdr)),
                                  (size_t)(dgram_len - sizeof(struct rte_udp_hdr)));
        struct mt_rtcp_hdr* rtcp = rte_pktmbuf_mtod_offset(mbuf[i], struct mt_rtcp_hdr*,
                                                           sizeof(struct mt_udp_hdr));
        mt_rtcp_tx_parse_rtcp_packet(s->rtcp_tx[s_port], rtcp, rtcp_len);
        if (s->rtcp_tx[s_port]->nack_drop_sampled) { /* the parser logged a sample */
          uint8_t* ip = (uint8_t*)&hdr->ipv4.src_addr;
          MTL_MAY_UNUSED(ip);
          dbg("%s(%d), invalid rtcp from %u.%u.%u.%u:%u, data_len %u dgram_len %u\n",
              __func__, s->idx, ip[0], ip[1], ip[2], ip[3], ntohs(hdr->udp.src_port),
              data_len, dgram_len);
        }
      }
      rte_pktmbuf_free_bulk(&mbuf[0], rv);
    }
  }

  return 0;
}

static int tv_poll_vsync(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s) {
  struct st_vsync_info* vsync = &s->vsync;
  uint64_t cur_tsc = mt_get_tsc(impl);

  if (cur_tsc > vsync->next_epoch_tsc) {
    uint64_t tsc_delta = cur_tsc - vsync->next_epoch_tsc;
    dbg("%s(%d), vsync with epochs %" PRIu64 "\n", __func__, s->idx, vsync->meta.epoch);
    s->ops.notify_event(s->ops.priv, ST_EVENT_VSYNC, &vsync->meta);
    st_vsync_calculate(impl, vsync); /* set next vsync */
    /* check tsc delta for status */
    if (tsc_delta > (uint64_t)NS_PER_MS) {
      s->port_user_stats.stat_vsync_mismatch++;
    }
  }

  return 0;
}

/* resyncs or drains the session's legs after a link change */
static __rte_always_inline void tv_visit_link(struct mtl_main_impl* impl,
                                              struct st_tx_video_session_impl* s) {
  if (unlikely(s->tx_link_resync)) tv_link_resync(impl, s);
  if (unlikely(s->tx_link_drain)) tv_link_drain(impl, s);
}

static inline void tv_visit_features(struct mtl_main_impl* impl,
                                     struct st_tx_video_session_impl* s) {
  if (s->ops.flags & ST20_TX_FLAG_ENABLE_RTCP) tv_visit_rtcp(s);
  if (s->ops.flags & ST20_TX_FLAG_ENABLE_VSYNC) tv_poll_vsync(impl, s);
}

static __rte_always_inline int tv_session_visit(struct mtl_main_impl* impl,
                                                struct st_tx_video_session_impl* s,
                                                bool time_measure) {
  uint64_t tsc_s = 0;
  int ret;

  tv_visit_link(impl, s);
  if (time_measure) tsc_s = mt_get_tsc(impl);
  tv_visit_features(impl, s);
  s->stat_build_ret_code = 0;
  ret = s->build_burst(impl, s);
  if (time_measure) {
    uint64_t delta_ns = mt_get_tsc(impl) - tsc_s;
    mt_stat_u64_update(&s->stat_time, delta_ns);
  }
  return ret;
}

int tvs_tasklet_handler(void* priv) {
  struct st_tx_video_sessions_mgr* mgr = priv;
  struct mtl_main_impl* impl = mgr->parent;
  struct st_tx_video_session_impl* s;
  int pending = MTL_TASKLET_ALL_DONE;
  bool time_measure = mt_sessions_time_measure(impl);

  mgr->build_tsc = mt_get_tsc(impl);
  for (int sidx = 0; sidx < mgr->max_idx; sidx++) {
    s = tx_video_session_dp_get(mgr, sidx);
    if (!s || !s->active) continue;
    pending += tv_session_visit(impl, s, time_measure);
  }
  tx_video_session_dp_done(mgr);

  return pending;
}

/* pkt 0 of the frame left on s_port: sends the user meta, which only st20 frames have */
int tv_frame_tx_start(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                      enum mtl_session_port s_port, struct st_frame_trans* frame) {
  if (!frame->user_meta_data_size) return 0;
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  /* tx the user meta */
  struct rte_mbuf* pkt;
  struct st_rfc4175_video_hdr* hdr;
  struct rte_ipv4_hdr* ipv4;
  struct st20_rfc4175_rtp_hdr* rtp;
  struct rte_udp_hdr* udp;

  struct rte_mempool* pool = mt_drv_no_sys_txq(impl, port)
                                 ? s->mbuf_mempool_hdr[s_port]
                                 : mt_sys_tx_mempool(impl, port);
  dbg("%s(%d,%d), start trans for frame %p\n", __func__, s->idx, port, frame);
  pkt = rte_pktmbuf_alloc(pool);
  if (!pkt) {
    err("%s(%d), pkt alloc fail\n", __func__, port);
    return -ENOMEM;
  }

  hdr = rte_pktmbuf_mtod(pkt, struct st_rfc4175_video_hdr*);
  ipv4 = &hdr->ipv4;
  rtp = &hdr->rtp;
  udp = &hdr->udp;

  /* copy the basic hdrs: eth, ip, udp, rtp */
  mt_memcpy(hdr, &s->s_hdr[s_port], sizeof(*hdr));

  /* set timestamp */
  rtp->base.tmstamp = htonl(s->pacing.rtp_time_stamp);
  /* indicate it's user meta pkt */
  rtp->row_length = htons(frame->user_meta_data_size | ST20_LEN_USER_META);

  /* init mbuf with ipv4 */
  mt_mbuf_init_ipv4(pkt);

  /* copy user meta */
  void* payload = (uint8_t*)rtp + sizeof(struct st20_rfc4175_rtp_hdr);
  mt_memcpy(payload, frame->user_meta, frame->user_meta_data_size);

  pkt->data_len = sizeof(struct st_rfc4175_video_hdr) + frame->user_meta_data_size;
  pkt->pkt_len = pkt->data_len;

  udp->dgram_len = htons(pkt->pkt_len - pkt->l2_len - pkt->l3_len);
  ipv4->total_length = htons(pkt->pkt_len - pkt->l2_len);
  if (!s->eth_ipv4_cksum_offload[s_port]) {
    /* generate cksum if no offload */
    ipv4->hdr_checksum = rte_ipv4_cksum(ipv4);
  }

  uint16_t send = mt_drv_no_sys_txq(impl, port)
                      ? mt_txq_burst_busy(s->queue[s_port], &pkt, 1, 10)
                      : mt_sys_queue_tx_burst(impl, port, &pkt, 1);
  if (send < 1) {
    err("%s(%d), tx fail\n", __func__, port);
    rte_pktmbuf_free(pkt);
    return -EIO;
  }
  s->port_user_stats.stat_user_meta_pkt_cnt++;

  return 0;
}
