/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st_tx_video_priv.h"

struct tv_stat_dump {
  int m_idx;
  int idx;
  char ops_name[ST_MAX_NAME_LEN];
  double time_sec;
  struct st20_tx_user_stats us;
  struct st20_tx_user_stats snap;
  struct st_tx_video_rl_stat rl;
  int64_t vrx_budget_ns;
  /* the shortest lead its builder measured, see tv_pacing_lead_visit() */
  int64_t lead_ns;
  long double round_ns_max; /* its round budget, INFINITY while idle */
  int trs_inflight_cnt;
  int inflight_cnt;
  double cpu_busy_score;
  int pkts_burst;
  int pkts_burst_dummy;
  int pkts_link_down_drop;
  int build_ret_code;
  int trs_ret_code[MTL_SESSION_PORT_MAX];
  bool interlaced;
  bool frames_busy;
  int frames_in_trans;
  uint16_t framebuff_cnt;
  struct mt_stat_u64 stat_time;
  uint32_t max_next_frame_us;
  uint32_t max_notify_frame_us;
#ifdef MTL_HAS_IPMX
  uint32_t ipmx_pih_fail;
  bool ipmx_sr_on;
  struct ipmx_sr_stats ipmx_sr;
#endif
};

/* the tasklets skip the session while this holds its lock: copy and reset only, no log */
static void tv_stat_collect(struct st_tx_video_sessions_mgr* mgr,
                            struct st_tx_video_session_impl* s, struct tv_stat_dump* d) {
  uint64_t cur_time_ns = mt_get_monotonic_time();

  d->m_idx = mgr->idx;
  d->idx = s->idx;
  memcpy(d->ops_name, s->ops_name, sizeof(d->ops_name));
  d->time_sec = (double)(cur_time_ns - s->stat_last_time) / NS_PER_S;
  s->stat_last_time = cur_time_ns;

  d->us = s->port_user_stats;
  d->snap = s->stat_snapshot;
  s->stat_snapshot = s->port_user_stats;
  d->rl = s->stat_rl;
  memset(&s->stat_rl, 0, sizeof(s->stat_rl));
  d->vrx_budget_ns = tv_vrx_budget_ns(s);
  d->lead_ns = s->lead_min_ns;
  s->lead_min_ns = INT64_MAX;
  /* only a session that streamed in the period has a budget */
  bool streamed = d->us.common.port[MTL_SESSION_PORT_P].frames !=
                      d->snap.common.port[MTL_SESSION_PORT_P].frames ||
                  d->lead_ns != INT64_MAX;
  /* the frame-average round its builder keeps up with, adding a bulk a visit */
  d->round_ns_max = INFINITY;
  if (s->st20_total_pkts && streamed)
    d->round_ns_max = (long double)s->bulk * s->pacing.frame_time / s->st20_total_pkts;

  d->trs_inflight_cnt = s->trs_inflight_cnt[0];
  d->inflight_cnt = s->inflight_cnt[0];
  s->trs_inflight_cnt[0] = 0;
  s->inflight_cnt[0] = 0;
  d->cpu_busy_score = s->stat_cpu_busy_score;
  d->pkts_burst = s->stat_pkts_burst;
  s->stat_pkts_burst = 0;
  d->pkts_link_down_drop = s->stat_pkts_link_down_drop;
  s->stat_pkts_link_down_drop = 0;
  d->pkts_burst_dummy = s->stat_pkts_burst_dummy;
  if (d->us.stat_pkts_dummy != d->snap.stat_pkts_dummy) s->stat_pkts_burst_dummy = 0;
  d->build_ret_code = s->stat_build_ret_code;
  d->trs_ret_code[MTL_SESSION_PORT_P] = s->stat_trs_ret_code[MTL_SESSION_PORT_P];
  d->trs_ret_code[MTL_SESSION_PORT_R] = s->stat_trs_ret_code[MTL_SESSION_PORT_R];
  d->interlaced = s->ops.interlaced;

  d->frames_in_trans = 0;
  d->framebuff_cnt = s->ops.framebuff_cnt;
  if (s->st20_frames) {
    for (int i = 0; i < s->st20_frames_cnt; i++) {
      if (rte_atomic32_read(&s->st20_frames[i].refcnt)) d->frames_in_trans++;
    }
  }
  d->frames_busy = s->st20_frames &&
                   ((d->frames_in_trans > 2) || (d->frames_in_trans >= d->framebuff_cnt));

  d->stat_time = s->stat_time;
  mt_stat_u64_init(&s->stat_time);
  d->max_next_frame_us = s->stat_max_next_frame_us;
  d->max_notify_frame_us = s->stat_max_notify_frame_us;
  s->stat_max_next_frame_us = 0;
  s->stat_max_notify_frame_us = 0;
#ifdef MTL_HAS_IPMX
  d->ipmx_pih_fail = s->stat_ipmx_pih_fail;
  s->stat_ipmx_pih_fail = 0;
  d->ipmx_sr_on = s->ipmx_sr != NULL;
  if (s->ipmx_sr) ipmx_sr_stat_take(s->ipmx_sr, &d->ipmx_sr);
#endif
}

static uint64_t tv_stat_frames(const struct tv_stat_dump* dump) {
  return dump->us.common.port[MTL_SESSION_PORT_P].frames -
         dump->snap.common.port[MTL_SESSION_PORT_P].frames;
}

/* frames, pkts and bytes per second, bursts and drops */
static void tv_stat_log_rates(const struct tv_stat_dump* dump) {
  int m_idx = dump->m_idx, idx = dump->idx;
  double time_sec = dump->time_sec;
  const struct st20_tx_user_stats* us = &dump->us;
  const struct st20_tx_user_stats* snap = &dump->snap;
  uint64_t frames = tv_stat_frames(dump);
  double framerate = (double)frames / time_sec;
  uint64_t d;

  uint64_t build_p = us->common.port[MTL_SESSION_PORT_P].build -
                     snap->common.port[MTL_SESSION_PORT_P].build;
  uint64_t build_r = us->common.port[MTL_SESSION_PORT_R].build -
                     snap->common.port[MTL_SESSION_PORT_R].build;
  uint64_t bytes_p = us->common.port[MTL_SESSION_PORT_P].bytes -
                     snap->common.port[MTL_SESSION_PORT_P].bytes;
  uint64_t bytes_r = us->common.port[MTL_SESSION_PORT_R].bytes -
                     snap->common.port[MTL_SESSION_PORT_R].bytes;

  notice("TX_VIDEO_SESSION(%d,%d:%s): fps %f frames %" PRIu64 " pkts %" PRIu64 ":%" PRIu64
         " inflight %d:%d\n",
         m_idx, idx, dump->ops_name, framerate, frames, build_p, build_r,
         dump->trs_inflight_cnt, dump->inflight_cnt);
  notice("TX_VIDEO_SESSION(%d,%d): throughput %f Mb/s: %f Mb/s, cpu busy %f\n", m_idx,
         idx, (double)bytes_p * 8 / time_sec / MTL_STAT_M_UNIT,
         (double)bytes_r * 8 / time_sec / MTL_STAT_M_UNIT, dump->cpu_busy_score);
  if (dump->pkts_burst > 0) {
    notice("TX_VIDEO_SESSION(%d,%d): pkts burst %d\n", m_idx, idx, dump->pkts_burst);
  }
  if (dump->pkts_link_down_drop > 0) {
    notice("TX_VIDEO_SESSION(%d,%d): pkts link down drop %d\n", m_idx, idx,
           dump->pkts_link_down_drop);
  }

  d = us->stat_pkts_dummy - snap->stat_pkts_dummy;
  if (d) {
    dbg("TX_VIDEO_SESSION(%d,%d): dummy pkts %" PRIu64 ", burst %u\n", m_idx, idx, d,
        dump->pkts_burst_dummy);
  }
}

/* the troffset, warm-up, VRX and epoch counts of the pacing */
static void tv_stat_log_pacing(const struct tv_stat_dump* dump) {
  int m_idx = dump->m_idx, idx = dump->idx;
  const struct st20_tx_user_stats* us = &dump->us;
  const struct st20_tx_user_stats* snap = &dump->snap;
  const struct st_tx_video_rl_stat* rl = &dump->rl;
  uint64_t d;

  d = us->stat_epoch_troffset_mismatch - snap->stat_epoch_troffset_mismatch;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): mismatch epoch troffset %" PRIu64 "\n", m_idx, idx,
           d);
  }
  d = us->stat_trans_troffset_mismatch - snap->stat_trans_troffset_mismatch;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): transmitter mismatch troffset %" PRIu64 "\n", m_idx,
           idx, d);
  }
  d = us->stat_trans_recalculate_warmup - snap->stat_trans_recalculate_warmup;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): transmitter recalculate warmup %" PRIu64 "\n", m_idx,
           idx, d);
  }
  if (rl->vrx_frames || rl->start_late) {
    err("TX_VIDEO_SESSION(%d,%d): %" PRIu64
        " frames may break VRX >= 0, a pkt up to %.1fus past its target over the %.1fus "
        "budget: packet 0 %" PRIu64 " mid-frame %" PRIu64 "; %" PRIu64
        " frames started up to %.1fus late\n",
        m_idx, idx, rl->vrx_frames, (double)rl->vrx_late_max_ns / NS_PER_US,
        (double)dump->vrx_budget_ns / NS_PER_US, rl->vrx_pkt0,
        rl->vrx_frames - rl->vrx_pkt0, rl->start_late,
        (double)rl->start_late_max_ns / NS_PER_US);
  }
  if (rl->pre_arm_behind || rl->pads_left_out) {
    notice("TX_VIDEO_SESSION(%d,%d): queue behind its targets: %" PRIu64
           " frame starts found it still sending, %" PRIu64 " in-frame pads left out\n",
           m_idx, idx, rl->pre_arm_behind, rl->pads_left_out);
  }
  d = us->common.stat_epoch_drop - snap->common.stat_epoch_drop;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): epoch drop %" PRIu64 "\n", m_idx, idx, d);
  }
  d = us->common.stat_epoch_onward - snap->common.stat_epoch_onward;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): epoch onward %" PRIu64 "\n", m_idx, idx, d);
  }
  d = us->common.stat_exceed_frame_time - snap->common.stat_exceed_frame_time;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): build timeout frames %" PRIu64 "\n", m_idx, idx, d);
  }
  d = us->common.stat_error_user_timestamp - snap->common.stat_error_user_timestamp;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): error user timestamp %" PRIu64 "\n", m_idx, idx, d);
  }
}

/* what the app and the pools kept the builder waiting on, the build result without
 * frames, and the user meta */
static void tv_stat_log_app(const struct tv_stat_dump* dump) {
  int m_idx = dump->m_idx, idx = dump->idx;
  const struct st20_tx_user_stats* us = &dump->us;
  const struct st20_tx_user_stats* snap = &dump->snap;
  uint64_t d;

  d = us->stat_user_busy - snap->stat_user_busy;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): busy as no ready frame from user %" PRIu64 "\n",
           m_idx, idx, d);
  }
  d = us->stat_lines_not_ready - snap->stat_lines_not_ready;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): query new lines but app not ready %" PRIu64 "\n",
           m_idx, idx, d);
  }
  d = us->stat_vsync_mismatch - snap->stat_vsync_mismatch;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): vsync mismatch cnt %" PRIu64 "\n", m_idx, idx, d);
  }
  d = us->stat_pkts_chain_realloc_fail - snap->stat_pkts_chain_realloc_fail;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): chain pkt realloc fail cnt %" PRIu64 "\n", m_idx,
           idx, d);
    notice("TX_VIDEO_SESSION(%d,%d): SERIOUS MEMORY ISSUE!\n", m_idx, idx);
  }
  if (tv_stat_frames(dump) <= 0) {
    warn("TX_VIDEO_SESSION(%d,%d:%s): build ret %d, trs ret %d:%d\n", m_idx, idx,
         dump->ops_name, dump->build_ret_code, dump->trs_ret_code[MTL_SESSION_PORT_P],
         dump->trs_ret_code[MTL_SESSION_PORT_R]);
  }
  uint64_t d_meta = us->stat_user_meta_cnt - snap->stat_user_meta_cnt;
  uint64_t d_meta_pkt = us->stat_user_meta_pkt_cnt - snap->stat_user_meta_pkt_cnt;
  if (d_meta || d_meta_pkt) {
    notice("TX_VIDEO_SESSION(%d,%d): user meta %" PRIu64 " pkt %" PRIu64 "\n", m_idx, idx,
           d_meta, d_meta_pkt);
  }
}

/* the errors, the interlaced fields and the frames in transmission */
static void tv_stat_log_frames(const struct tv_stat_dump* dump) {
  int m_idx = dump->m_idx, idx = dump->idx;
  const struct st20_tx_user_stats* us = &dump->us;
  const struct st20_tx_user_stats* snap = &dump->snap;
  uint64_t d;

  d = us->common.stat_recoverable_error - snap->common.stat_recoverable_error;
  if (d) {
    notice("TX_VIDEO_SESSION(%d,%d): recoverable_error %" PRIu64 " \n", m_idx, idx, d);
  }
  d = us->common.stat_unrecoverable_error - snap->common.stat_unrecoverable_error;
  if (d) {
    err("TX_VIDEO_SESSION(%d,%d): unrecoverable_error %" PRIu64 " \n", m_idx, idx, d);
    /* not reset unrecoverable_error */
  }
  if (dump->interlaced) {
    uint64_t d_first = us->stat_interlace_first_field - snap->stat_interlace_first_field;
    uint64_t d_second =
        us->stat_interlace_second_field - snap->stat_interlace_second_field;
    notice("TX_VIDEO_SESSION(%d,%d): interlace first field %" PRIu64
           " second field %" PRIu64 "\n",
           m_idx, idx, d_first, d_second);
  }

  if (dump->frames_busy) {
    notice("TX_VIDEO_SESSION(%d,%d): %d frames are in trans, total %u\n", m_idx, idx,
           dump->frames_in_trans, dump->framebuff_cnt);
  }
}

/* the tasklet's time and the longest app calls */
static void tv_stat_log_time(const struct tv_stat_dump* dump) {
  int m_idx = dump->m_idx, idx = dump->idx;
  const struct mt_stat_u64* stat_time = &dump->stat_time;

  if (stat_time->cnt) {
    uint64_t avg_ns = stat_time->sum / stat_time->cnt;
    notice("TX_VIDEO_SESSION(%d,%d): tasklet time avg %.2fus max %.2fus min %.2fus\n",
           m_idx, idx, (float)avg_ns / NS_PER_US, (float)stat_time->max / NS_PER_US,
           (float)stat_time->min / NS_PER_US);
  }
  if (dump->max_next_frame_us > 8 || dump->max_notify_frame_us > 8) {
    notice("TX_VIDEO_SESSION(%d,%d): get next frame max %uus, notify done max %uus\n",
           m_idx, idx, dump->max_next_frame_us, dump->max_notify_frame_us);
  }
}

static void tv_stat_log(const struct tv_stat_dump* dump) {
  tv_stat_log_rates(dump);
  tv_stat_log_pacing(dump);
  tv_stat_log_app(dump);
  tv_stat_log_frames(dump);
  tv_stat_log_time(dump);
#ifdef MTL_HAS_IPMX
  if (dump->ipmx_pih_fail) {
    notice("TX_VIDEO_SESSION(%d,%d): ipmx jpeg xs header check dropped frames %u\n",
           dump->m_idx, dump->idx, dump->ipmx_pih_fail);
  }
  if (dump->ipmx_sr_on) ipmx_sr_stat_log(&dump->ipmx_sr, dump->m_idx, dump->idx);
#endif
}

/* Frames fall behind once the round averages past the tightest budget or a pkt met the
 * wire unbuilt (lead_ns < 0); round_ns 0 judges the lead only. With epochs dropped and
 * the round in budget, a frame the app gave late started late. */
void tv_behind_err(int m_idx, uint64_t round_ns, long double round_ns_max,
                   int64_t lead_ns, uint64_t epoch_drop) {
  char round[64] = "", lead[32] = "";

  if (round_ns > round_ns_max)
    (void)snprintf(round, sizeof(round), " round %.1fus past the %.1Lfus budget,",
                   (double)round_ns / NS_PER_US, round_ns_max / NS_PER_US);
  if (lead_ns < 0)
    (void)snprintf(lead, sizeof(lead), " lead %.1fus,", (double)lead_ns / NS_PER_US);
  if (!round[0] && lead[0] && epoch_drop)
    err("TX_VIDEO_SESSION(%d):%s frames fall behind: the app gave a frame late, epoch "
        "drop %" PRIu64 "\n",
        m_idx, lead, epoch_drop);
  else if (round[0] || lead[0])
    err("TX_VIDEO_SESSION(%d):%s%s frames fall behind: move sessions off this "
        "scheduler\n",
        m_idx, round, lead);
}

static uint64_t tv_stat_epoch_drop(const struct tv_stat_dump* dump) {
  return dump->us.common.stat_epoch_drop - dump->snap.common.stat_epoch_drop;
}

/* the stats of the last period, the lead its builder measured */
void tv_stat_final(struct st_tx_video_sessions_mgr* mgr,
                   struct st_tx_video_session_impl* s) {
  struct tv_stat_dump dump;

  tv_stat_collect(mgr, s, &dump);
  tv_stat_log(&dump);
  tv_behind_err(mgr->idx, 0, INFINITY, dump.lead_ns, tv_stat_epoch_drop(&dump));
}

int tv_sessions_stat(void* priv) {
  struct st_tx_video_sessions_mgr* mgr = priv;
  struct mtl_sch_impl* sch = mt_sch_instance(mgr->parent, mgr->idx);
  struct st_tx_video_session_impl* s;
  struct tv_stat_dump dump;
  struct rte_mempool* idle[ST_TX_VIDEO_PARKED_MEMPOOLS];
  long double round_ns_max = INFINITY;
  int64_t lead_ns = INT64_MAX;
  uint64_t epoch_drop = 0;
  bool lead_without_drop = false;

  for (int j = 0; j < mgr->max_idx; j++) {
    s = tx_video_session_get_timeout(mgr, j, ST_TX_VIDEO_STAT_TIMEOUT_US);
    if (!s) continue;
    tv_stat_collect(mgr, s, &dump);
    /* the lock keeps a recovery from parking meanwhile */
    int n = tv_mempool_unpark(s, ST_TX_VIDEO_PARK_NS, idle);
    tx_video_session_put(mgr, j);
    for (int i = 0; i < n; i++) mt_mempool_free(idle[i]);
    tv_stat_log(&dump);
    round_ns_max = RTE_MIN(round_ns_max, dump.round_ns_max);
    lead_ns = RTE_MIN(lead_ns, dump.lead_ns);
    uint64_t s_drop = tv_stat_epoch_drop(&dump);
    if (dump.lead_ns < 0) {
      if (s_drop)
        epoch_drop += s_drop;
      else
        lead_without_drop = true;
    }
  }

  /* a sleeping scheduler's loop avg holds its sleeps */
  tv_behind_err(mgr->idx, sch->allow_sleep ? 0 : mt_sch_avg_ns_loop(sch), round_ns_max,
                lead_ns, lead_without_drop ? 0 : epoch_drop);

  return 0;
}

void tx_video_session_clear_cpu_busy(struct st_tx_video_session_impl* s) {
  s->cpu_busy_score = 0;
  rte_atomic32_set(&s->cbs_build_timeout, 0);
}

void tx_video_session_cal_cpu_busy(struct mtl_sch_impl* sch,
                                   struct st_tx_video_session_impl* s) {
  uint64_t avg_ns_per_loop = mt_sch_avg_ns_loop(sch);
  int cbs_build_timeout;

  s->cpu_busy_score = (double)((double)avg_ns_per_loop / s->bulk / s->pacing.trs * 100.0);

  /* build timeout check */
  cbs_build_timeout = rte_atomic32_read(&s->cbs_build_timeout);
  rte_atomic32_set(&s->cbs_build_timeout, 0);
  if (cbs_build_timeout > 10) {
    s->cpu_busy_score = 100.0; /* mark as busy */
    notice("%s(%d), mask as busy as build time out %d\n", __func__, s->idx,
           cbs_build_timeout);
  }

  s->stat_cpu_busy_score = s->cpu_busy_score;
}
