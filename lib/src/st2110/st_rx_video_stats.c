/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "../mt_log.h"
#include "../mt_stat.h"
#include "st_rx_common.h"
#include "st_rx_timing_parser.h"
#include "st_rx_video_priv.h"

void rx_video_session_clear_cpu_busy(struct st_rx_video_session_impl* s) {
  rte_atomic32_set(&s->dma_previous_busy_cnt, 0);
  rte_atomic32_set(&s->cbs_incomplete_frame_cnt, 0);
  s->cpu_busy_score = 0;
  s->dma_busy_score = 0;
  s->imiss_busy_score = 0;
}

void rx_video_session_cal_cpu_busy(struct mtl_sch_impl* sch,
                                   struct st_rx_video_session_impl* s) {
  uint64_t avg_ns_per_loop = mt_sch_avg_ns_loop(sch);
  /* assume one taskelt can bulk 3 pkts */
  s->cpu_busy_score = (double)avg_ns_per_loop / 3 / s->trs * 100.0;
  dbg("%s(%d), avg_ns_per_loop %" PRIu64 ", trs %f, busy %f\n", __func__, s->idx,
      avg_ns_per_loop, s->trs, s->cpu_busy_score);
  s->stat_cpu_busy_score = s->cpu_busy_score;

  /* update imiss busy */
  int incomplete_frame_cnt = rte_atomic32_read(&s->cbs_incomplete_frame_cnt);
  rte_atomic32_set(&s->cbs_incomplete_frame_cnt, 0);
  if ((incomplete_frame_cnt > 0) && (s->cpu_busy_score > 8.0)) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, MTL_SESSION_PORT_P);
    struct mtl_port_status stats;
    memset(&stats, 0, sizeof(stats));
    mt_read_admin_port_stats(s->impl, port, &stats);
    if (stats.rx_hw_dropped_packets) {
      dbg("%s(%d,%d), incomplete %d and hw_dropped_pkts %" PRIu64 "\n", __func__,
          sch->idx, s->idx, incomplete_frame_cnt, stats.rx_hw_dropped_packets);
      s->imiss_busy_score += 40.0;
    }
    if (s->imiss_busy_score > 95.0) {
      notice("%s(%d,%d), imiss busy, incomplete %d and hw_dropped_pkts %" PRIu64 "\n",
             __func__, sch->idx, s->idx, incomplete_frame_cnt,
             stats.rx_hw_dropped_packets);
    }
  } else {
    s->imiss_busy_score = 0;
  }

  /* update dma busy */
  int dma_previous_busy_cnt = rte_atomic32_read(&s->dma_previous_busy_cnt);
  rte_atomic32_set(&s->dma_previous_busy_cnt, 0);
  if (dma_previous_busy_cnt) {
    s->dma_busy_score += 40.0;
    if (s->dma_busy_score > 100.0) {
      notice("%s(%d,%d), dma busy, cnt %d\n", __func__, sch->idx, s->idx,
             dma_previous_busy_cnt);
    }
  } else {
    s->dma_busy_score = 0;
  }
}

/* fps, packets and throughput over time_sec */
static void rv_stat_log_rate(struct st_rx_video_session_impl* s, int m_idx,
                             double time_sec, int frames_received) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  double framerate = frames_received / time_sec;
  uint64_t pkts_received =
      us->common.stat_pkts_received - snap->common.stat_pkts_received;
  uint64_t bytes_received = us->stat_bytes_received - snap->stat_bytes_received;
  uint64_t slices_received = us->stat_slices_received - snap->stat_slices_received;
  uint64_t pkts_redundant =
      us->common.stat_pkts_redundant - snap->common.stat_pkts_redundant;

  char extra_info[128] = "";
  if (slices_received || pkts_redundant) {
    int offset = 0;
    if (slices_received) {
      offset += snprintf(extra_info + offset, sizeof(extra_info) - offset,
                         " slices %" PRIu64, slices_received);
    }
    if (pkts_redundant) {
      offset +=
          snprintf(extra_info + offset, sizeof(extra_info) - offset,
                   "%sredundant %" PRIu64, slices_received ? " + " : " ", pkts_redundant);
    }
  }
  notice("RX_VIDEO_SESSION(%d,%d:%s): fps %f frames %d pkts %" PRIu64 "%s\n", m_idx, idx,
         s->ops_name, framerate, frames_received, pkts_received, extra_info);

  notice("RX_VIDEO_SESSION(%d,%d): throughput %f Mb/s, cpu busy %f\n", m_idx, idx,
         (double)bytes_received * 8 / time_sec / MTL_STAT_M_UNIT, s->stat_cpu_busy_score);
}

/* incomplete frames and the packets dropped for their index, offset or slot */
static void rv_stat_log_drops(struct st_rx_video_session_impl* s, int m_idx,
                              int frames_received, bool backpressure) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->stat_frames_incomplete - snap->stat_frames_incomplete;
  uint64_t pkts_idx_dropped = us->stat_pkts_idx_dropped - snap->stat_pkts_idx_dropped;
  uint64_t pkts_offset_dropped =
      us->stat_pkts_offset_dropped - snap->stat_pkts_offset_dropped;
  if (d || pkts_idx_dropped || pkts_offset_dropped) {
    uint64_t pkts_idx_oo_bitmap =
        us->stat_pkts_idx_oo_bitmap - snap->stat_pkts_idx_oo_bitmap;
    uint64_t pkts_unrecovered =
        us->common.stat_pkts_unrecovered - snap->common.stat_pkts_unrecovered;
    notice("RX_VIDEO_SESSION(%d,%d): incomplete frames %" PRIu64
           ", pkts (idx error: %" PRIu64
           ", offset "
           "error: %" PRIu64 ", idx out of bitmap: %" PRIu64 ", unrecovered: %" PRIu64
           ")\n",
           m_idx, idx, d, pkts_idx_dropped, pkts_offset_dropped, pkts_idx_oo_bitmap,
           pkts_unrecovered);
  }
  /* at least 3 frames, and more than half of the incomplete ones (d), show another
   * format: a damaged packet now and then is none */
  if (!frames_received && s->stat_frames_other_format > RTE_MAX(d / 2, 2u)) {
    warn(
        "RX_VIDEO_SESSION(%d,%d): no complete frame: the sender does not send %ux%u%s "
        "%s, "
        "check its size, scan and pixel format\n",
        m_idx, idx, s->ops.width, s->ops.height, s->ops.interlaced ? "i" : "p",
        st20_fmt_name(s->ops.fmt));
  }
  s->stat_frames_other_format = 0;
  d = us->stat_pkts_rtp_ring_full - snap->stat_pkts_rtp_ring_full;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): rtp dropped pkts %" PRIu64 " as ring full\n", m_idx,
           idx, d);
  }
  uint64_t d_pkts_no_slot = us->stat_pkts_no_slot - snap->stat_pkts_no_slot;
  if (d_pkts_no_slot) {
    if (backpressure) {
      info("RX_VIDEO_SESSION(%d,%d): %" PRIu64
           " pkts dropped: tmstamp outside OFO window (slot ring of %d full)\n",
           m_idx, idx, d_pkts_no_slot, ST_VIDEO_RX_REC_NUM_OFO);
    } else {
      notice("RX_VIDEO_SESSION(%d,%d): %" PRIu64
             " pkts dropped: tmstamp outside OFO window (slot ring of %d full)\n",
             m_idx, idx, d_pkts_no_slot, ST_VIDEO_RX_REC_NUM_OFO);
    }
  }
}

/* per port arrivals and loss, and what redundancy saved */
static void rv_stat_log_ports(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  /* Per-port arrival line: port-balance visible at a glance.
   * port[].frames counts frames the port could have completed alone (got all
   * pkts).  frames_partial[] counts frames that needed the other port
   * to fill the gap.  Both incremented per side regardless of the other.
   */
  if (s->ops.num_port > 1) {
    uint64_t port_pkts_p = us->common.port[MTL_SESSION_PORT_P].packets -
                           snap->common.port[MTL_SESSION_PORT_P].packets;
    uint64_t port_pkts_r = us->common.port[MTL_SESSION_PORT_R].packets -
                           snap->common.port[MTL_SESSION_PORT_R].packets;
    uint64_t port_frames_p = us->common.port[MTL_SESSION_PORT_P].frames -
                             snap->common.port[MTL_SESSION_PORT_P].frames;
    uint64_t port_frames_r = us->common.port[MTL_SESSION_PORT_R].frames -
                             snap->common.port[MTL_SESSION_PORT_R].frames;
    uint64_t port_incomp_p =
        us->frames_partial[MTL_SESSION_PORT_P] - snap->frames_partial[MTL_SESSION_PORT_P];
    uint64_t port_incomp_r =
        us->frames_partial[MTL_SESSION_PORT_R] - snap->frames_partial[MTL_SESSION_PORT_R];
    notice("RX_VIDEO_SESSION(%d,%d): per-port arrivals P=%" PRIu64 " pkts (%" PRIu64
           " frames complete, %" PRIu64 " needed redundancy), R=%" PRIu64
           " pkts (%" PRIu64 " frames complete, %" PRIu64 " needed redundancy)\n",
           m_idx, idx, port_pkts_p, port_frames_p, port_incomp_p, port_pkts_r,
           port_frames_r, port_incomp_r);
  }
  d = us->common.stat_lost_packets - snap->common.stat_lost_packets;
  uint64_t pkts_unrec =
      us->common.stat_pkts_unrecovered - snap->common.stat_pkts_unrecovered;
  if (d) {
    uint64_t port_pkts_p = us->common.port[MTL_SESSION_PORT_P].packets -
                           snap->common.port[MTL_SESSION_PORT_P].packets;
    uint64_t port_pkts_r = us->common.port[MTL_SESSION_PORT_R].packets -
                           snap->common.port[MTL_SESSION_PORT_R].packets;
    uint64_t d_p = us->common.port[MTL_SESSION_PORT_P].lost_packets -
                   snap->common.port[MTL_SESSION_PORT_P].lost_packets;
    uint64_t d_r = us->common.port[MTL_SESSION_PORT_R].lost_packets -
                   snap->common.port[MTL_SESSION_PORT_R].lost_packets;
    if (s->ops.num_port > 1) {
      double pct_p =
          port_pkts_p ? 100.0 * (double)d_p / (double)(port_pkts_p + d_p) : 0.0;
      double pct_r =
          port_pkts_r ? 100.0 * (double)d_r / (double)(port_pkts_r + d_r) : 0.0;
      double save_rate =
          (d + pkts_unrec) ? 100.0 * (double)d / (double)(d + pkts_unrec) : 100.0;
      notice("RX_VIDEO_SESSION(%d,%d): per-port loss %" PRIu64 " of %" PRIu64
             " pkts (P:%" PRIu64 "=%.1f%%, R:%" PRIu64
             "=%.1f%%), unrecovered (lost on both) %" PRIu64 ", save_rate=%.1f%%\n",
             m_idx, idx, d, port_pkts_p + port_pkts_r + d, d_p, pct_p, d_r, pct_r,
             pkts_unrec, save_rate);
    } else {
      notice("RX_VIDEO_SESSION(%d,%d): per-port lost pkts %" PRIu64 "\n", m_idx, idx, d);
    }
  } else if (pkts_unrec) {
    /* unrecovered without per-port loss is unusual but possible (e.g. single-port */
    /* session): surface it explicitly so the user is not blindsided. */
    err("RX_VIDEO_SESSION(%d,%d): unrecovered pkts %" PRIu64 "\n", m_idx, idx,
        pkts_unrec);
  }
}

/* packets dropped for their header or length, and the pkt lcore ring fallback */
static void rv_stat_log_hdr_drops(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->common.stat_pkts_wrong_pt_dropped - snap->common.stat_pkts_wrong_pt_dropped;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong hdr payload type dropped pkts %" PRIu64 "\n",
           m_idx, idx, d);
  }
  d = us->common.stat_pkts_wrong_ssrc_dropped - snap->common.stat_pkts_wrong_ssrc_dropped;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong hdr ssrc dropped pkts %" PRIu64 "\n", m_idx,
           idx, d);
  }
  d = us->stat_pkts_wrong_interlace_dropped - snap->stat_pkts_wrong_interlace_dropped;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong hdr interlace dropped pkts %" PRIu64 "\n",
           m_idx, idx, d);
  }
  d = us->stat_pkts_wrong_len_dropped - snap->stat_pkts_wrong_len_dropped;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong len dropped pkts %" PRIu64 "\n", m_idx, idx,
           d);
  }
  d = us->stat_pkts_enqueue_fallback - snap->stat_pkts_enqueue_fallback;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): lcore enqueue fallback pkts %" PRIu64 "\n", m_idx,
           idx, d);
  }
}

static void rv_stat_log_dma(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;

  if (!s->dma_dev) return;

  uint64_t d = us->stat_pkts_dma - snap->stat_pkts_dma;
  uint64_t d_flush_timeouts =
      s->stat_dma_flush_timeouts - s->stat_dma_flush_timeouts_snap;
  notice("RX_VIDEO_SESSION(%d,%d): pkts %" PRIu64
         " by dma copy, dma busy %f, flush timeouts %" PRIu64 "\n",
         m_idx, idx, d, s->dma_busy_score, d_flush_timeouts);
  s->stat_dma_flush_timeouts_snap = s->stat_dma_flush_timeouts;
}

/* slices, segments, header split and vsync */
static void rv_stat_log_paths(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->stat_pkts_slice_fail - snap->stat_pkts_slice_fail;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): pkts %" PRIu64 " drop as slice add fail\n", m_idx,
           idx, d);
  }
  d = us->stat_pkts_slice_merged - snap->stat_pkts_slice_merged;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): pkts %" PRIu64 " merged as slice\n", m_idx, idx, d);
  }
  d = us->stat_pkts_multi_segments_received - snap->stat_pkts_multi_segments_received;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): multi segments pkts %" PRIu64 "\n", m_idx, idx, d);
  }
  d = us->stat_pkts_not_bpm - snap->stat_pkts_not_bpm;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): not bpm hdr split pkts %" PRIu64 "\n", m_idx, idx,
           d);
  }
  d = us->stat_pkts_wrong_payload_hdr_split - snap->stat_pkts_wrong_payload_hdr_split;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong payload hdr split pkts %" PRIu64 "\n", m_idx,
           idx, d);
  }
  d = us->stat_mismatch_hdr_split_frame - snap->stat_mismatch_hdr_split_frame;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): hdr split mismatch frames %" PRIu64 "\n", m_idx, idx,
           d);
  }
  d = us->stat_pkts_copy_hdr_split - snap->stat_pkts_copy_hdr_split;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): hdr split copied pkts %" PRIu64 "\n", m_idx, idx, d);
  }
  d = us->stat_vsync_mismatch - snap->stat_vsync_mismatch;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): vsync mismatch cnt %" PRIu64 "\n", m_idx, idx, d);
  }
}

/* frames the pool or the app could not give, and the back-pressure behind them */
static void rv_stat_log_frames(struct st_rx_video_session_impl* s, int m_idx,
                               bool backpressure, uint64_t d_slot_get_frame_fail,
                               uint64_t d_pool_empty) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->stat_slot_get_frame_fail - snap->stat_slot_get_frame_fail;
  if (d) {
    if (backpressure) {
      info("RX_VIDEO_SESSION(%d,%d): %" PRIu64
           " frames skipped: framebuff pool empty (raise framebuff_cnt)\n",
           m_idx, idx, d);
    } else {
      notice("RX_VIDEO_SESSION(%d,%d): %" PRIu64
             " frames skipped: framebuff pool empty (raise framebuff_cnt)\n",
             m_idx, idx, d);
    }
  }
  if (backpressure) {
    uint32_t framebuff_used = 0;
    for (int i = 0; i < s->st20_frames_cnt; i++) {
      if (rte_atomic32_read(&s->st20_frames[i].refcnt) > 0) framebuff_used++;
    }
    uint32_t total = (uint32_t)s->st20_frames_cnt;
    uint32_t free_cnt = (total > framebuff_used) ? (total - framebuff_used) : 0;
    char sustained[32];
    st_rx_backpressure_arm(&s->stat_consecutive_busy_intervals, sustained,
                           sizeof(sustained));
    warn(
        "RX_VIDEO_SESSION(%d,%d): back-pressure: framebuff pool empty (%u/%u free), "
        "dropped %" PRIu64 " frames / %" PRIu64
        " pkts in interval; raise framebuff_cnt or drain via "
        "st20_rx_put_framebuff%s\n",
        m_idx, idx, free_cnt, total, d_slot_get_frame_fail, d_pool_empty, sustained);
  } else {
    st_rx_backpressure_reset(&s->stat_consecutive_busy_intervals);
  }
  s->stat_pkts_pool_empty_snap = s->stat_pkts_pool_empty;
  d = us->stat_slot_query_ext_fail - snap->stat_slot_query_ext_fail;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): slot query ext fail %" PRIu64 "\n", m_idx, idx, d);
  }
}

/* simulated loss, user meta, retransmits, fields, st22 boxes and bursts */
static void rv_stat_log_features(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->stat_pkts_simulate_loss - snap->stat_pkts_simulate_loss;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): simulate loss drop %" PRIu64 "\n", m_idx, idx, d);
  }
  uint64_t d_user_meta = us->stat_pkts_user_meta - snap->stat_pkts_user_meta;
  uint64_t d_user_meta_err = us->stat_pkts_user_meta_err - snap->stat_pkts_user_meta_err;
  if (d_user_meta) {
    notice("RX_VIDEO_SESSION(%d,%d): user meta pkts %" PRIu64 " invalid %" PRIu64 "\n",
           m_idx, idx, d_user_meta, d_user_meta_err);
  }
  d = us->stat_pkts_retransmit - snap->stat_pkts_retransmit;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): retransmit pkts %" PRIu64 "\n", m_idx, idx, d);
  }
  if (s->ops.interlaced) {
    uint64_t d_first = us->stat_interlace_first_field - snap->stat_interlace_first_field;
    uint64_t d_second =
        us->stat_interlace_second_field - snap->stat_interlace_second_field;
    notice("RX_VIDEO_SESSION(%d,%d): interlace first field %" PRIu64
           " second field %" PRIu64 "\n",
           m_idx, idx, d_first, d_second);
  }
  d = us->stat_st22_boxes - snap->stat_st22_boxes;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): st22 video support boxes received %" PRIu64 " \n",
           m_idx, idx, d);
  }
  uint64_t burst_succ = us->stat_burst_succ_cnt - snap->stat_burst_succ_cnt;
  if (burst_succ) {
    uint64_t burst_max = us->stat_burst_pkts_max - snap->stat_burst_pkts_max;
    uint64_t burst_sum = us->stat_burst_pkts_sum - snap->stat_burst_pkts_sum;
    notice("RX_VIDEO_SESSION(%d,%d): succ burst max %" PRIu64 ", avg %f\n", m_idx, idx,
           burst_max, (float)burst_sum / burst_succ);
  }
}

/* the timing parser, the tasklet time and the app's frame callback time */
static void rv_stat_log_time(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st_rx_video_tp* tp = s->tp;

  if (tp && tp->stat_untrusted_pkts) {
    info("%s(%d), untrusted %u pkts time for timing parser\n", __func__, idx,
         tp->stat_untrusted_pkts);
    tp->stat_untrusted_pkts = 0;
  }
  if (s->enable_timing_parser_stat) rv_tp_stat(s);

  struct mt_stat_u64* stat_time = &s->stat_time;
  if (stat_time->cnt) {
    uint64_t avg_ns = stat_time->sum / stat_time->cnt;
    notice("RX_VIDEO_SESSION(%d,%d): tasklet time avg %.2fus max %.2fus min %.2fus\n",
           m_idx, idx, (float)avg_ns / NS_PER_US, (float)stat_time->max / NS_PER_US,
           (float)stat_time->min / NS_PER_US);
    mt_stat_u64_init(stat_time);
  }
  if (s->stat_max_notify_frame_us > 8) {
    notice("RX_VIDEO_SESSION(%d,%d): notify frame max %uus\n", m_idx, idx,
           s->stat_max_notify_frame_us);
  }
  s->stat_max_notify_frame_us = 0;
}

/* logs the session's stats of the period since the last call, then snaps them */
void rv_stat(struct st_rx_video_sessions_mgr* mgr, struct st_rx_video_session_impl* s) {
  int m_idx = mgr->idx;
  uint64_t cur_time_ns = mt_get_monotonic_time();
  double time_sec = (double)(cur_time_ns - s->stat_last_time) / NS_PER_S;
  int frames_received = rte_atomic32_read(&s->stat_frames_received);
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;

  rte_atomic32_set(&s->stat_frames_received, 0);
  rv_stat_log_rate(s, m_idx, time_sec, frames_received);
  s->stat_last_time = cur_time_ns;

  /* Back-pressure detector: stat_pkts_pool_empty isolates the consumer
   * back-pressure cause (rv_frames_get() pool exhaustion) from the wider
   * stat_pkts_no_slot which also bumps on past-ts and DMA-busy paths. */
  uint64_t d_slot_get_frame_fail =
      us->stat_slot_get_frame_fail - snap->stat_slot_get_frame_fail;
  uint64_t d_pool_empty = s->stat_pkts_pool_empty - s->stat_pkts_pool_empty_snap;
  bool backpressure = (d_pool_empty > 0);
  rv_stat_log_drops(s, m_idx, frames_received, backpressure);
  rv_stat_log_ports(s, m_idx);
  rv_stat_log_hdr_drops(s, m_idx);
  rv_stat_log_dma(s, m_idx);
  rv_stat_log_paths(s, m_idx);
  rv_stat_log_frames(s, m_idx, backpressure, d_slot_get_frame_fail, d_pool_empty);
  rv_stat_log_features(s, m_idx);
  memcpy(snap, us, sizeof(*snap));
  rv_stat_log_time(s, m_idx);

  for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
    struct mt_rx_pcap* pcap = &s->pcap[s_port];
    if (pcap->pcap) {
      MT_USDT_ST20_RX_PCAP_DUMP(m_idx, s->idx, s_port, pcap->file_name,
                                pcap->dumped_pkts);
    }
  }
}

int rv_sessions_stat(void* priv) {
  struct st_rx_video_sessions_mgr* mgr = priv;
  struct st_rx_video_session_impl* s;

  if (!mgr) return -EINVAL;

  for (int j = 0; j < mgr->max_idx; j++) {
    s = rx_video_session_get_timeout(mgr, j, ST_SESSION_STAT_TIMEOUT_US);
    if (!s) continue;
    rv_stat(mgr, s);
    rx_video_session_put(mgr, j);
  }

  return 0;
}
