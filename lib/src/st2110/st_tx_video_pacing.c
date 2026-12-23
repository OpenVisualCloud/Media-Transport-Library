/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st_tx_video_priv.h"

static int tv_i64_cmp(const void* a, const void* b) {
  const int64_t* ai = a;
  const int64_t* bi = b;

  return (*ai > *bi) - (*ai < *bi);
}

/* burst bucket of the port's RL shaper in bytes, 0 when unknown */
static uint32_t tv_rl_burst_size(struct mtl_main_impl* impl, enum mtl_port port) {
  uint32_t size = mt_get_user_params(impl)->port_params[port].rl_burst_size;

  switch (mt_if(impl, port)->drv_info.drv_type) {
    case MT_DRV_IAVF:
      return ST_TX_VIDEO_RL_VF_BURST_SIZE;
    case MT_DRV_ICE: {
      /* what ice_cfg_rl_burst_size() programs, its ice_round_to_num() rounding to the
       * nearest multiple; without the devarg the PMD keeps 15 KB */
      if (!size) return 0;
      uint32_t rounded = RTE_ALIGN_MUL_NEAR(size, 64);
      if (rounded <= 2047 * 64) return rounded;
      return RTE_MIN(RTE_ALIGN_MUL_NEAR(size, 1024), (uint32_t)(2047 * 1024));
    }
    default:
      return 0;
  }
}

/* the most tv_pacing_sync()'s nearest 90 kHz snap moves the target past epoch +
 * tr_offset - vrx * trs, over the phases the epochs take on the tick grid; an exact user
 * start time is not snapped, the frames without one are */
static long double tv_snap_loss_ns(struct st_tx_video_session_impl* s) {
  uint32_t rate = s->fps_tm.sampling_clock_rate;
  uint64_t a = (uint64_t)rate * s->fps_tm.den, b = s->fps_tm.mul;
  long double loss = 0;

  if (!tv_start_snaps(s) || !rate || !b) return 0;
  while (a % b) {
    uint64_t r = a % b;
    a = b;
    b = r;
  }
  uint64_t phases = s->fps_tm.mul / b;
  if (phases > 64) return (long double)NS_PER_S / rate / 2;
  for (uint64_t k = phases; k < 2 * phases; k++) {
    uint64_t start = tv_transmission_start_time(s, k);
    loss = RTE_MAX(loss, (long double)st_tai_round_to_media_clk_ns(start, rate) - start);
  }
  return loss;
}

/* how late of the target grid a pkt behind packet 0 leaves at most: the pad sawtooth,
 * (pad_interval / 2 + slice) / (pad_interval + 1) trs, the pads of a bulk following its
 * slices of up to 4 pkts, and one pad more where a frame's whole pads round up */
static long double tv_rl_sawtooth_ns(struct st_tx_video_session_impl* s,
                                     long double pad) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  unsigned int slice = RTE_MIN(s->bulk, (unsigned int)ST_SESSION_MAX_BULK);

  return (pacing->pad_interval / 2 + (float)slice) / (pacing->pad_interval + 1) *
             pacing->trs +
         pad;
}

/* the pre-arm's pads of an RL port: the uncut one, and the cut ones,
 * ST_TX_VIDEO_RL_TRIM_COARSE and _FINE bytes shorter */
int tv_init_trim_pads(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                      int i, enum mtl_port port, struct rte_mempool* pool) {
  const uint16_t trims[ST_TX_VIDEO_RL_TRIM_PAD_MAX] = {ST_TX_VIDEO_RL_TRIM_COARSE,
                                                       ST_TX_VIDEO_RL_TRIM_FINE};
  uint32_t normal = s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
  uint16_t size = st_tx_video_rl_pad_size(normal);

  if (s->pacing_way[i] != ST21_TX_PACING_WAY_RL) return 0;
  s->pre_arm_pad[i] = mt_build_pad(impl, pool, port, RTE_ETHER_TYPE_IPV4, size);
  if (!s->pre_arm_pad[i]) return -ENOMEM;
  for (int j = 0; j < ST_TX_VIDEO_RL_TRIM_PAD_MAX; j++) {
    s->trim_pad[i][j] =
        mt_build_pad(impl, pool, port, RTE_ETHER_TYPE_IPV4, (uint16_t)(size - trims[j]));
    if (!s->trim_pad[i][j]) return -ENOMEM;
  }
  return 0;
}

void tv_uinit_trim_pads(struct st_tx_video_session_impl* s, int i) {
  for (int j = 0; j < ST_TX_VIDEO_RL_TRIM_PAD_MAX; j++) {
    if (s->trim_pad[i][j]) {
      rte_pktmbuf_free(s->trim_pad[i][j]);
      s->trim_pad[i][j] = NULL;
    }
  }
  if (s->pre_arm_pad[i]) {
    rte_pktmbuf_free(s->pre_arm_pad[i]);
    s->pre_arm_pad[i] = NULL;
  }
}

/* the pad tv_pacing_train() sends for pkt i of a frame */
static enum st20_packet_type tv_pacing_train_pad_type(struct st_tx_video_session_impl* s,
                                                      int i) {
  if (tv_is_rtp(s) || tv_is_st22(s)) return ST20_PKT_TYPE_NORMAL;
  /* a GPM_SL line ends in a shorter pkt unless its bytes split evenly */
  if (s->ops.packing == ST20_PACKING_GPM_SL)
    return (s->st20_pkt_info[ST20_PKT_TYPE_LINE_TAIL].number &&
            i % s->st20_pkts_in_line == s->st20_pkts_in_line - 1)
               ? ST20_PKT_TYPE_LINE_TAIL
               : ST20_PKT_TYPE_NORMAL;
  /* frame type, as tv_build_st20() packs it: the last pkt holds the rest of the frame */
  uint32_t offset = s->st20_pkt_len * i;
  if (offset + s->st20_pkt_len > s->st20_frame_size) return ST20_PKT_TYPE_FRAME_TAIL;
  return tv_pkt_has_extra_hdr(s, offset) ? ST20_PKT_TYPE_EXTRA : ST20_PKT_TYPE_NORMAL;
}

/* pads a tv_pacing_train() burst sends; one pad a call is CPU bound above ~38 Gb/s */
#define TV_TRAIN_BURST (32)

/* the pads of a frame tv_pacing_train() sends, the remain NORMAL ones included */
static void tv_pacing_train_mix(struct st_tx_video_session_impl* s,
                                struct mt_pacing_pad_mix* mix) {
  int total = s->st20_total_pkts;
  int remain = TV_TRAIN_BURST - (total % TV_TRAIN_BURST);

  mix->normal = s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
  mix->pkts = total + remain;
  mix->bytes = (uint64_t)remain * mix->normal;
  for (int i = 0; i < total; i++)
    mix->bytes += s->st20_pkt_info[tv_pacing_train_pad_type(s, i)].size;
}

/* measured only: the shaper sends pad_interval + 1 pkts in pad_interval trs */
static void tv_set_measured_pad_interval(struct st_tx_video_session_impl* s,
                                         enum mtl_session_port s_port,
                                         float pad_interval) {
  struct mt_pacing_pad_mix mix;

  tv_pacing_train_mix(s, &mix);
  s->pacing.pad_interval = pad_interval;
  /* the shaper drains a pad by its bytes: training measured the mean of a frame's pads,
   * this is the NORMAL one's */
  s->rl_plan[s_port].pad_ns = s->pacing.trs * pad_interval / (pad_interval + 1) *
                              mix.normal * mix.pkts / mix.bytes;
}

/* sets the pad interval of the user, the static profile or an earlier training at this
 * rate and mix; false when none has one. Fills mix for the training. */
static bool tv_pacing_train_lookup(struct mtl_main_impl* impl,
                                   struct st_tx_video_session_impl* s,
                                   enum mtl_session_port s_port,
                                   struct mt_pacing_pad_mix* mix) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  int idx = s->idx;
  float pad_interval;

  uint16_t resolved = s->ops.pad_interval;
  if (resolved) {
    s->pacing.pad_interval = resolved;
    info("%s(%d), user customized pad_interval %u\n", __func__, idx, resolved);
    return true;
  }
  if ((s->ops.flags & ST20_TX_FLAG_ENABLE_STATIC_PAD_P)) {
    resolved = st20_pacing_static_profiling(impl, s, s_port);
    if (resolved) {
      s->pacing.pad_interval = resolved;
      info("%s(%d), user static pad_interval %u\n", __func__, idx, resolved);
      return true;
    }
  }

  tv_pacing_train_mix(s, mix);
  if (mt_pacing_train_pad_result_search(impl, port, tv_rl_bps(s),
                                        tv_queue_bps(s->queue[s_port]), mix,
                                        &pad_interval) < 0)
    return false;
  tv_set_measured_pad_interval(s, s_port, pad_interval);
  info("%s(%d), use pre-train pad_interval %f\n", __func__, idx, pad_interval);
  return true;
}

/* fills the NIC ring with pads for the shaper to pace what follows; returns how many */
static int tv_pacing_train_fill(struct mtl_main_impl* impl,
                                struct st_tx_video_session_impl* s,
                                enum mtl_session_port s_port) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  int pad_pkts = mt_if_nb_tx_desc(impl, port) * 1;
  struct rte_mbuf* pad = s->pad[s_port][ST20_PKT_TYPE_NORMAL];

  for (int i = 0; i < pad_pkts; i++) {
    rte_mbuf_refcnt_update(pad, 1);
    mt_txq_burst_busy(s->queue[s_port], &pad, 1, 10);
  }
  return pad_pkts;
}

/* the PTP time of the trained rate may run this far from the TSC; more is a PTP step */
#define TV_TRAIN_PTP_PPM_MAX (500)
#define TV_TRAIN_PTP_TRIES (3)

/* the mean of the frame times past the low_trim shortest and the up_trim longest */
static double tv_trimmed_mean_ns(int64_t* times_ns, int n, int low_trim, int up_trim) {
  double sum = 0;

  qsort(times_ns, n, sizeof(*times_ns), tv_i64_cmp);
  for (int i = low_trim; i < n - up_trim; i++) sum += (double)times_ns[i];
  return sum / (n - low_trim - up_trim);
}

/* the mean time of the middle 60 of 71 frames of pads on the TSC and on PTP */
static void tv_pacing_train_measure_frames(struct mtl_main_impl* impl,
                                           struct st_tx_video_session_impl* s,
                                           enum mtl_session_port s_port,
                                           double* tsc_mean_ns, double* ptp_mean_ns) {
  struct mt_txq_entry* queue = s->queue[s_port];
  int up_trim = 5;
  int low_trim = up_trim + 1;
  int loop_frame = 60 * 1 + up_trim + low_trim; /* the frames to be trained */
  int64_t tsc_ns[loop_frame];
  int64_t ptp_ns[loop_frame];
  int total = s->st20_total_pkts;
  int remain = TV_TRAIN_BURST - (total % TV_TRAIN_BURST);
  double share = (double)total / (total + remain);
  struct rte_mbuf* pads[TV_TRAIN_BURST];

  for (int loop = 0; loop < loop_frame; loop++) {
    uint64_t start = mt_get_tsc(impl);
    uint64_t ptp_start = mt_get_ptp_time(impl, MTL_PORT_P);
    for (int i = 0; i < total + remain; i += TV_TRAIN_BURST) {
      for (int j = 0; j < TV_TRAIN_BURST; j++) {
        enum st20_packet_type type =
            i + j < total ? tv_pacing_train_pad_type(s, i + j) : ST20_PKT_TYPE_NORMAL;
        pads[j] = s->pad[s_port][type];
        rte_mbuf_refcnt_update(pads[j], 1);
      }
      mt_txq_burst_busy(queue, pads, TV_TRAIN_BURST, 10);
    }
    uint64_t end = mt_get_tsc(impl);
    uint64_t ptp_end = mt_get_ptp_time(impl, MTL_PORT_P);
    tsc_ns[loop] = (int64_t)((double)(end - start) * share);
    ptp_ns[loop] = (int64_t)((double)(int64_t)(ptp_end - ptp_start) * share);
    dbg("%s(%d), frame_time_ns tsc %" PRId64 " ptp %" PRId64 "\n", __func__, s->idx,
        tsc_ns[loop], ptp_ns[loop]);
  }

  *tsc_mean_ns = tv_trimmed_mean_ns(tsc_ns, loop_frame, low_trim, up_trim);
  *ptp_mean_ns = tv_trimmed_mean_ns(ptp_ns, loop_frame, low_trim, up_trim);
}

/* The pkts/s in PTP time, the RTP clock of the VRX model (ST 2110-21 6.6.2); a PTP step
 * in a few frames is trimmed. *on_ptp false: PTP stepped in most frames, a TSC rate. */
static double tv_pacing_train_measure(struct mtl_main_impl* impl,
                                      struct st_tx_video_session_impl* s,
                                      enum mtl_session_port s_port, bool* on_ptp) {
  double tsc_mean_ns = 0;
  double ptp_mean_ns = 0;

  for (int i = 0; i < TV_TRAIN_PTP_TRIES; i++) {
    tv_pacing_train_measure_frames(impl, s, s_port, &tsc_mean_ns, &ptp_mean_ns);
    double ptp_per_tsc = tsc_mean_ns > 0 ? ptp_mean_ns / tsc_mean_ns : 0;
    if (fabs(ptp_per_tsc - 1) * 1000000 <= TV_TRAIN_PTP_PPM_MAX) {
      *on_ptp = true;
      return s->st20_total_pkts / (ptp_mean_ns / NS_PER_S);
    }
    warn("%s(%d), ptp ran %f ns for each tsc ns, measure again\n", __func__, s->idx,
         ptp_per_tsc);
  }
  warn("%s(%d), ptp steps, the rate is on the tsc and not kept\n", __func__, s->idx);
  *on_ptp = false;
  return s->st20_total_pkts / (tsc_mean_ns / NS_PER_S);
}

/* Sets the pad interval of the measured rate, or a corrected bps and returns 1 to train
 * again; -EINVAL past the trained range or retrained. Keeps either for later if keep. */
static int tv_pacing_train_result(struct mtl_main_impl* impl,
                                  struct st_tx_video_session_impl* s,
                                  enum mtl_session_port s_port,
                                  const struct mt_pacing_pad_mix* mix,
                                  double pkts_per_sec, bool keep, bool retrained,
                                  uint64_t train_start_time) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  struct mt_txq_entry* queue = s->queue[s_port];
  int idx = s->idx;
  uint64_t rl_bps = tv_rl_bps(s);
  uint64_t train_end_time;
  double measured_bps;
  uint64_t bps_to_set;
  float pad_interval;

  /* parse the pad interval */
  double pkts_per_frame = pkts_per_sec * s->fps_tm.den / s->fps_tm.mul;
  /* adjust as tr offset */
  double reactive = (1080.0 / 1125.0);
  if (s->ops.interlaced && s->ops.height <= 576) {
    reactive = (s->ops.height == 480) ? 487.0 / 525.0 : 576.0 / 625.0;
  }
  pkts_per_frame = pkts_per_frame * reactive;
  measured_bps = s->st20_pkt_size * pkts_per_sec * reactive;
  pad_interval =
      (float)((float)s->st20_total_pkts / (pkts_per_frame - s->st20_total_pkts));

  /* Padding is effective only when the actual throughput slightly exceeds the expected
   * value. The pad interval decreases as the measured throughput surpasses the expected
   * rate. If the difference is too significant, it indicates an issue. A minimum padding
   * value of 32 is chosen as a reasonable threshold. */
  if (measured_bps > (double)rl_bps && pad_interval > 32) {
    tv_set_measured_pad_interval(s, s_port, pad_interval);
    if (keep)
      mt_pacing_train_pad_result_add(impl, port, rl_bps, tv_queue_bps(queue), mix,
                                     pad_interval);
    train_end_time = mt_get_tsc(impl);
    info("%s(%d,%d), trained pad_interval %f pkts_per_frame %f with time %fs\n", __func__,
         idx, s_port, pad_interval, pkts_per_frame,
         (double)(train_end_time - train_start_time) / NS_PER_S);
    return 0;
  }
  if (measured_bps < (double)rl_bps) {
    info("%s(%d), measured bps %" PRIu64 " is lower than set bps %" PRIu64 "\n", __func__,
         idx, (uint64_t)measured_bps, rl_bps);
  } else {
    info("%s(%d), too small pad_interval %f pkts_per_frame %f, st20_total_pkts %d\n",
         __func__, idx, pad_interval, pkts_per_frame, s->st20_total_pkts);
  }

  if (!mt_pacing_train_bps_result_search(impl, port, rl_bps, &bps_to_set)) {
    err("%s(%d), measured speed is out of range on already trained bps\n", __func__, idx);
    return -EINVAL;
  }
  /* the bps record stops a second retrain only when it is kept */
  if (retrained) {
    err("%s(%d), measured speed is out of range after a retrain\n", __func__, idx);
    return -EINVAL;
  }

/* Slightly increase the target bitrate to compensate for measurement inaccuracies,
 * rounding errors, and system overhead. This helps ensure the actual transmission bitrate
 * meets or exceeds the required rate
 */
#define INCREASE_BPS_FACTOR 1.005
  bps_to_set = INCREASE_BPS_FACTOR * (double)rl_bps * (double)rl_bps / measured_bps;
  info("%s(%d), Retrain pacing with bps changed to %" PRIu64 "\n", __func__, idx,
       bps_to_set);
  if (keep) mt_pacing_train_bps_result_add(impl, port, rl_bps, bps_to_set);
  int ret = mt_txq_set_tx_bps(queue, bps_to_set);
  if (ret < 0) {
    err("%s(%d), port %d retrain rate not set %d\n", __func__, idx, s_port, ret);
    if (keep) mt_pacing_train_bps_result_del(impl, port, rl_bps, bps_to_set);
    return ret;
  }
  return 1;
}

/* the ring drain at the measured rate, at most 2x the drain at the queue rate or 1 s */
static unsigned int tv_pacing_train_drain_us(struct st_tx_video_session_impl* s,
                                             enum mtl_session_port s_port, int pad_pkts,
                                             double pkts_per_sec) {
  uint64_t bps = tv_queue_bps(s->queue[s_port]);
  double pad_bytes = s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
  double max_us = bps ? 2.0 * pad_pkts * pad_bytes / (double)bps * US_PER_S : US_PER_S;
  double us = (double)pad_pkts / pkts_per_sec * US_PER_S;

  if (!(us <= max_us)) us = max_us;
  return (unsigned int)us + 1;
}

/* the pad interval of the port's RL shaper, which the pre-arm and VRX checks build on */
static int tv_pacing_train_round(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s,
                                 enum mtl_session_port s_port, bool retrained) {
  struct mt_pacing_pad_mix mix;
  int ret;

  if (tv_pacing_train_lookup(impl, s, s_port, &mix)) return 0;

  /* wait ptp and tsc calibrate done */
  ret = mt_ptp_wait_stable(impl, MTL_PORT_P, 60 * 3 * MS_PER_S);
  if (ret < 0) return ret;
  mt_wait_tsc_stable(impl);

  uint64_t train_start_time = mt_get_tsc(impl);
  int pad_pkts = tv_pacing_train_fill(impl, s, s_port);
  bool on_ptp = false;
  double pkts_per_sec = tv_pacing_train_measure(impl, s, s_port, &on_ptp);
  /* the ring is still full of pads, the session paces as if its queue were idle */
  mt_sleep_us(tv_pacing_train_drain_us(s, s_port, pad_pkts, pkts_per_sec));
  if (!isfinite(pkts_per_sec) || pkts_per_sec <= 0) {
    err("%s(%d), measured pkts_per_sec %f is not valid\n", __func__, s->idx,
        pkts_per_sec);
    return -EIO;
  }

  ret = tv_pacing_train_result(impl, s, s_port, &mix, pkts_per_sec, on_ptp, retrained,
                               train_start_time);
  if (ret <= 0) return ret;
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  uint64_t rl_bps = tv_rl_bps(s), retrain_bps = 0;
  /* the rate's first result, which tv_pacing_train_result() just added */
  mt_pacing_train_bps_result_search(impl, port, rl_bps, &retrain_bps);
  ret = tv_pacing_train_round(impl, s, s_port, true);
  /* a retrain that failed must not program later queues of the rate */
  if (ret < 0) mt_pacing_train_bps_result_del(impl, port, rl_bps, retrain_bps);
  return ret;
}

static int tv_pacing_train(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                           enum mtl_session_port s_port) {
  return tv_pacing_train_round(impl, s, s_port, false);
}

/* plans the pre-arm of RL port i from the pad_ns training measured and the rate on its
 * queue; false when the port cannot pre-arm */
static bool tv_rl_plan_arm(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                           int i, long double slot) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  struct st_tx_video_rl_plan* plan = &s->rl_plan[i];
  uint32_t normal = s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
  uint16_t pad_size = st_tx_video_rl_pad_size(normal);
  enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
  uint32_t burst_size = tv_rl_burst_size(impl, port);
  uint64_t bps = tv_queue_bps(s->queue[i]);

  if (!pacing->warm_pkts || s->pacing_way[i] != ST21_TX_PACING_WAY_RL || !plan->pad_ns ||
      !burst_size || !bps || !s->pre_arm_pad[i])
    return false;
  /* the in-frame pad is NORMAL, the pre-arm's drains by its own bytes */
  long double normal_ns = plan->pad_ns;
  plan->pad_ns = st_tx_video_rl_pad_ns(normal_ns, normal, pad_size);
  /* the timeslot grid releases packet 0 up to a timeslot early: aim one late */
  long double aim = st_tx_video_rl_tokens(bps) * plan->pad_ns / pad_size;
  long double timeslot = st_tx_video_rl_timeslot_tokens(bps) * plan->pad_ns / pad_size;
  /* the bucket fills at the programmed rate, not the trained one */
  long double refill = (long double)burst_size * NS_PER_S / bps;
  plan->bucket_ns = refill + aim;
  /* Behind packet 0 the pkts run late of the grid by up to the sawtooth. Check 1 takes
   * packet 0 a fine trim and two aims late, its pads' and the timeslot's. The rest of the
   * slot may go to a stalled burst, or to what a late entry's tail cannot cut, within
   * what the grid and the cut leave of the launch budget. */
  long double late = tv_rl_sawtooth_ns(s, normal_ns);
  long double fine = plan->pad_ns * ST_TX_VIDEO_RL_TRIM_FINE / pad_size;
  long double lead = slot - late - 2 * aim - fine;
  plan->absorb_ns =
      RTE_MIN(ST_TX_VIDEO_RL_GRID_LATE_MAX_NS - aim - timeslot - fine, lead);
  plan->refill_ns = refill;
  /* the fewest pads that keep the shaper draining, past the bucket it sends at once,
   * through a tick in the next burst and that burst's own time to its doorbell */
  plan->anchor_pads =
      RTE_MIN(ceill((plan->bucket_ns + ST_TX_VIDEO_RL_TICK_NS + ST_TX_VIDEO_RL_STALL_NS) /
                    plan->pad_ns),
              ST_TX_VIDEO_RL_MAX_PADS_PER_BURST);
  long double window = pacing->warm_pkts * pacing->trs + plan->bucket_ns;
  /* from the previous frame's last pkt to the warm-up open */
  long double idle =
      pacing->frame_time * (1 - pacing->reactive) - pacing->warm_pkts * pacing->trs;
  /* the window fits half the ring, clear of the PMD's lazy cleanup */
  return window / plan->pad_ns + 1 <= mt_if_nb_tx_desc(impl, port) / 2 &&
         /* it holds the trim_pads; video_trs_rl_pre_arm() checks a late entry */
         window > (st_tx_video_rl_trim_pads(pad_size) - 1) * plan->pad_ns &&
         /* the bucket refills before the window opens */
         refill <= idle &&
         /* the grid releases packet 0 within a timeslot of target + aim */
         aim + timeslot <= ST_TX_VIDEO_RL_GRID_LATE_MAX_NS;
}

/* A pkt that leaves the shaper up to this budget and its vrx_room_ns past its target
 * still reaches the receiver by its slot, the sawtooth taken too; EBU LIST reads VRX 0
 * one trs later. Without a plan a pad drains within a trs. st22 sets its trs per frame,
 * and a budget below 0 would flag every frame: neither is judged. A port with no budget
 * warns, as does an armed one with no stall limit. */
static void tv_rl_plan_vrx_budget(struct st_tx_video_session_impl* s, int i,
                                  long double slot, bool armed, long double normal_ns) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  struct st_tx_video_rl_plan* plan = &s->rl_plan[i];

  if (s->pacing_way[i] != ST21_TX_PACING_WAY_RL || !pacing->vrx || tv_is_st22(s)) return;
  plan->vrx_budget_ns =
      RTE_MAX(0, (int64_t)(slot - tv_rl_sawtooth_ns(s, armed ? normal_ns : pacing->trs)));
  if (!plan->vrx_budget_ns)
    warn("%s[%02d], port %d vrx %u leaves no VRX budget, VRX not judged\n", __func__,
         s->idx, i, pacing->vrx);
  else if (armed && plan->absorb_ns <= 0)
    warn("%s[%02d], port %d vrx %u leaves no stall limit, frames may be flagged\n",
         __func__, s->idx, i, pacing->vrx);
}

static void tv_rl_plan_drop(struct st_tx_video_session_impl* s, int i) {
  struct st_tx_video_rl_plan* plan = &s->rl_plan[i];

  plan->pad_ns = 0;
  plan->bucket_ns = 0;
  plan->absorb_ns = 0;
  plan->refill_ns = 0;
  plan->armed = false;
}

static void tv_rl_plan_keep(struct mtl_main_impl* impl,
                            struct st_tx_video_session_impl* s, int i) {
  struct st_tx_video_rl_plan* plan = &s->rl_plan[i];
  enum mtl_port port = mt_port_logic2phy(s->port_maps, i);

  plan->pad_size = st_tx_video_rl_pad_size(s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size);
  plan->trim_pads = st_tx_video_rl_trim_pads(plan->pad_size);
  plan->armed = true;
  info("%s[%02d], port %d rl plan, pad_ns %Lf bucket_ns %Lf burst size %u bps %" PRIu64
       " pad_size %u\n",
       __func__, s->idx, i, plan->pad_ns, plan->bucket_ns, tv_rl_burst_size(impl, port),
       tv_queue_bps(s->queue[i]), plan->pad_size);
}

/* Plans the RL pre-arm of each port. Runs after tv_init_hw() built the trim pads, once
 * warm_pkts and the pacing ways are final. */
static void tv_rl_plan_init(struct mtl_main_impl* impl,
                            struct st_tx_video_session_impl* s) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  long double snap_loss = tv_snap_loss_ns(s);
  /* Packet j must reach the receiver by its drain slot, vrx trs after its place on the
   * target grid (ST 2110-21 6.6.2). The 90 kHz snap moves that grid later by up to
   * snap_loss, and the NIC and the wire take their share after the shaper. */
  long double slot = pacing->vrx * pacing->trs - snap_loss - ST_TX_VIDEO_RL_WIRE_NS;

  pacing->snap_loss_ns = (int32_t)snap_loss;
  for (int i = 0; i < s->ops.num_port; i++) {
    /* training measured the NORMAL pad, which the in-frame pads and the budget keep */
    long double normal_ns = s->rl_plan[i].pad_ns;
    bool armed = tv_rl_plan_arm(impl, s, i, slot);

    tv_rl_plan_vrx_budget(s, i, slot, armed, normal_ns);
    if (armed) {
      tv_rl_plan_keep(impl, s, i);
      continue;
    }
    tv_rl_plan_drop(s, i);
    if (s->pacing_way[i] == ST21_TX_PACING_WAY_RL)
      warn("%s[%02d], port %d no rl plan, holds packet 0, VRX at risk if late\n",
           __func__, s->idx, i);
  }
}

/* sets whether the builder stamps every pkt: RL transmitters read only a frame's first */
static void tv_init_stamp_all(struct st_tx_video_session_impl* s) {
  s->stamp_all =
      s->pacing_way[MTL_SESSION_PORT_P] != ST21_TX_PACING_WAY_RL ||
      (s->ops.num_port > 1 && s->pacing_way[MTL_SESSION_PORT_R] != ST21_TX_PACING_WAY_RL);
}

/* the frame time, tr offset and trs of the format, ST 2110-21 */
static void tv_init_pacing_times(struct st_tx_video_session_impl* s) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  int idx = s->idx;

  double frame_time = (double)1000000000.0 * s->fps_tm.den / s->fps_tm.mul;
  pacing->frame_time = frame_time;
  pacing->frame_time_sampling =
      (double)(s->fps_tm.sampling_clock_rate) * s->fps_tm.den / s->fps_tm.mul;
  pacing->reactive = 1080.0 / 1125.0;

  /* calculate tr offset */
  pacing->tr_offset =
      s->ops.height >= 1080 ? frame_time * (43.0 / 1125.0) : frame_time * (28.0 / 750.0);
  if (s->ops.interlaced) {
    if (s->ops.height <= 576)
      pacing->reactive = (s->ops.height == 480) ? 487.0 / 525.0 : 576.0 / 625.0;
    if (s->ops.height == 480) {
      pacing->tr_offset = frame_time * (20.0 / 525.0) * 2;
    } else if (s->ops.height == 576) {
      pacing->tr_offset = frame_time * (26.0 / 625.0) * 2;
    } else {
      pacing->tr_offset = frame_time * (22.0 / 1125.0) * 2;
    }
  }
  pacing->trs = frame_time * pacing->reactive / s->st20_total_pkts;
  pacing->frame_idle_time =
      frame_time - pacing->tr_offset - frame_time * pacing->reactive;
  dbg("%s[%02d], frame_idle_time %Lf\n", __func__, idx, pacing->frame_idle_time);
  if (pacing->frame_idle_time < 0) {
    warn("%s[%02d], error frame_idle_time %Lf\n", __func__, idx, pacing->frame_idle_time);
    pacing->frame_idle_time = 0;
  }
  pacing->max_onward_epochs = (uint32_t)((double)NS_PER_S / frame_time); /* 1s */
  dbg("%s[%02d], max_onward_epochs %u\n", __func__, idx, pacing->max_onward_epochs);
  /* default VRX compensate as rl accuracy, update later in tv_pacing_train */
  pacing->pad_interval = (float)s->st20_total_pkts;
}

/* trains each RL port; one whose training fails paces by TSC under auto, or fails the
 * session */
static int tv_pacing_train_ports(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s) {
  bool fallback = mt_user_auto_pacing(impl);

  for (int i = 0; i < s->ops.num_port; i++) {
    if (s->pacing_way[i] != ST21_TX_PACING_WAY_RL) continue;
    int ret = tv_pacing_train(impl, s, i);
    if (ret < 0 && !fallback) {
      err("%s(%d), port %d rl training fail %d\n", __func__, s->idx, i, ret);
      return ret;
    }
    if (ret < 0) {
      err("%s(%d), port %d rl training fail %d, fallback to tsc pacing\n", __func__,
          s->idx, i, ret);
      s->pacing_way[i] = ST21_TX_PACING_WAY_TSC;
      /* TSC runs unshaped */
      ret = mt_txq_set_tx_bps(s->queue[i], 0);
      if (ret == -EBUSY) {
        /* the average rate of the frame sends the last packets after their TPR */
        err("%s(%d), port %d queue keeps its rl rate, no tsc pacing on it\n", __func__,
            s->idx, i);
        return ret;
      }
      if (ret < 0)
        warn("%s(%d), port %d queue keeps its rl rate %d, tsc may be capped\n", __func__,
             s->idx, i, ret);
    }
  }
  return 0;
}

/* The RL bulk for an all-RL frame-level session whose ring (ring_count - 1 deep) takes
 * it, where the Sapphire Rapids tuning is on, by default on Sapphire Rapids and later
 * Xeons (mt_cpu_spr_or_newer()): TSC spends bulk - 1 of the vrx, and a slice-level bulk
 * waits for its lines. */
unsigned int tv_bulk(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s) {
  RTE_BUILD_BUG_ON(ST_TX_VIDEO_MAX_BULK % ST_SESSION_MAX_BULK);
  RTE_BUILD_BUG_ON(ST_TX_VIDEO_RL_BULK > ST_TX_VIDEO_MAX_BULK);
  if (s->ops.flags & ST20_TX_FLAG_DISABLE_BULK) return 1;
  if (!mt_spr_tuning(impl) || s->s_type != MT_HANDLE_TX_VIDEO ||
      s->ops.type != ST20_TYPE_FRAME_LEVEL || s->ring_count <= ST_TX_VIDEO_RL_BULK)
    return ST_SESSION_MAX_BULK;
  for (int i = 0; i < s->ops.num_port; i++)
    if (s->pacing_way[i] != ST21_TX_PACING_WAY_RL) return ST_SESSION_MAX_BULK;
  return ST_TX_VIDEO_RL_BULK;
}

/* both legs pace one way: TSC when they differ */
static void tv_pacing_unify_ways(struct st_tx_video_session_impl* s) {
  if (s->ops.num_port <= 1 ||
      s->pacing_way[MTL_SESSION_PORT_P] == s->pacing_way[MTL_SESSION_PORT_R])
    return;
  warn("%s(%d), different pacing detected, all set to tsc\n", __func__, s->idx);
  s->pacing_way[MTL_SESSION_PORT_P] = ST21_TX_PACING_WAY_TSC;
  s->pacing_way[MTL_SESSION_PORT_R] = ST21_TX_PACING_WAY_TSC;
}

static uint32_t tv_pacing_pkts_in_tr_offset(const struct st_tx_video_pacing* pacing) {
  return (uint32_t)(pacing->tr_offset / pacing->trs);
}

/* the RL warm-up pkts and the VRX of the P port's pacing way; st22 has none */
static void tv_init_pacing_pkts(struct st_tx_video_session_impl* s) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  enum st21_tx_pacing_way way = s->pacing_way[MTL_SESSION_PORT_P];
  uint32_t warm_pkts = 0;

  if (way == ST21_TX_PACING_WAY_RL) {
    /* 80 percent tr offset time as warmup pkts for rl */
    warm_pkts = tv_pacing_pkts_in_tr_offset(pacing);
    warm_pkts = warm_pkts * 8 / 10;
    warm_pkts = RTE_MIN(warm_pkts, (uint32_t)128); /* limit to 128 pkts */
  }
  pacing->warm_pkts = warm_pkts;

  pacing->vrx = s->st21_vrx_narrow;
  if (way == ST21_TX_PACING_WAY_RL) {
    pacing->vrx -= 2; /* VRX compensate to rl burst(max_burst_size=2048) */
    pacing->vrx -= 2; /* leave VRX space for deviation */
    if (s->ops.height <= 576) {
      pacing->warm_pkts = 8; /* fix me */
      pacing->vrx = s->st21_vrx_narrow;
    }
  } else if (way == ST21_TX_PACING_WAY_TSC_NARROW) {
    /* tsc narrow use single bulk for better accuracy */
    s->bulk = 1;
  } else {
    pacing->vrx -= (s->bulk - 1); /* compensate for bulk */
  }

  if (tv_is_st22(s)) {
    /* not sure the pacing for st22, none now */
    pacing->vrx = 0;
    pacing->warm_pkts = 0;
  }
}

/* the VRX the user's start_vrx or wide pacing sets */
static void tv_init_pacing_start(struct st_tx_video_session_impl* s) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  uint32_t pkts_in_tr_offset = tv_pacing_pkts_in_tr_offset(pacing);
  int idx = s->idx;

  if (s->ops.start_vrx) {
    if (s->ops.start_vrx >= pkts_in_tr_offset) {
      err("%s[%02d], use start_vrx %u larger than pkts in tr offset %u\n", __func__, idx,
          s->ops.start_vrx, pkts_in_tr_offset);
    } else {
      info("%s[%02d], use start_vrx %u from user\n", __func__, idx, s->ops.start_vrx);
      pacing->vrx = s->ops.start_vrx;
    }
  } else if (s->ops.pacing == ST21_PACING_WIDE) {
    uint32_t wide_vrx = pkts_in_tr_offset * 8 / 10;
    uint32_t max_vrx = s->st21_vrx_wide * 8 / 10;
    pacing->vrx = RTE_MIN(max_vrx, wide_vrx);
    pacing->warm_pkts = 0; /* no need warmup for wide */
    info("%s[%02d], wide pacing\n", __func__, idx);
  }
}

int tv_init_pacing(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  int ret;

  tv_init_pacing_times(s);
  ret = tv_pacing_train_ports(impl, s);
  if (ret < 0) return ret;
  tv_pacing_unify_ways(s);
  /* a fallback from RL shrinks the bulk the pools were sized for */
  s->bulk = RTE_MIN(s->bulk, tv_bulk(impl, s));
  tv_init_stamp_all(s);
  tv_init_pacing_pkts(s);
  tv_init_pacing_start(s);
  st_tx_video_pacing_sync(pacing);
  tv_rl_plan_init(impl, s);
  info("%s[%02d], trs %Lf trOffset %Lf vrx %u warm_pkts %u frame time %Lfms fps %f\n",
       __func__, s->idx, pacing->trs, pacing->tr_offset, pacing->vrx, pacing->warm_pkts,
       pacing->frame_time / NS_PER_MS, st_frame_rate(s->ops.fps));
  return 0;
}

int tv_select_pacing_bursts(struct st_tx_video_session_impl* s) {
  for (int i = 0; i < s->ops.num_port; i++) {
    int ret = st_video_trs_select_pacing_burst(s, i);
    if (ret < 0) return ret;
  }
  return 0;
}

int tv_reset_pacing_epoch(struct mtl_main_impl* impl,
                          struct st_tx_video_session_impl* s) {
  uint64_t ptp_time = mt_get_ptp_time(impl, MTL_PORT_P);
  struct st_tx_video_pacing* pacing = &s->pacing;
  pacing->cur_epochs = st_tai_to_epoch(ptp_time, s->fps_tm.mul, s->fps_tm.den);
  pacing->exact_start_tai = 0;
  pacing->user_start_tai = 0;
  return 0;
}
