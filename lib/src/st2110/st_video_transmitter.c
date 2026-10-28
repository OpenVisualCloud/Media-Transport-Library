/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st_video_transmitter.h"

#include <math.h>

#include "../datapath/mt_queue.h"
#ifdef MTL_HAS_IPMX
#include "../ipmx/ipmx_sr.h"
#endif
#include "../mt_log.h"
#include "../mt_ptp.h"
#include "../mt_rtcp.h"
#include "st_err.h"
#include "st_tx_link.h"
#include "st_tx_video_session.h"

/* the ring took nb_tx_desc pkts since the link up: it freed each pkt of the down */
static void video_trs_link_unpin(struct st_tx_video_session_impl* s,
                                 enum mtl_session_port s_port, uint16_t tx) {
  uint8_t pin = 1 << s_port;

  s->trs_link_fence[s_port] -= RTE_MIN(s->trs_link_fence[s_port], tx);
  if (s->trs_link_fence[s_port]) return;
  for (uint16_t i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    for (int j = 0; j < ST_FT_SH_INFO_MAX; j++) {
      if (!(frame->sh_pins[j] & pin)) continue;
      frame->sh_pins[j] &= ~pin;
      struct rte_mbuf_ext_shared_info* sh = &frame->sh_info[j];
      if (!rte_mbuf_ext_refcnt_update(sh, -1)) sh->free_cb(frame->addr, sh->fcb_opaque);
    }
  }
}

/* True to drop the burst: while the link flag of the port says down, and after the up
 * until a packet 0 first of a burst, at least the drain of a full NIC ring later. So the
 * stale pkts leave first, and the leg starts again at a frame start, with its warm-up or
 * pre-arm. A change restarts the hang time and drops the queue end, as the ring's pkts
 * leave at no known time; to down, the builder starts over. */
static inline bool video_trs_link_down(struct mtl_main_impl* impl,
                                       struct st_tx_video_session_impl* s,
                                       enum mtl_session_port s_port,
                                       struct rte_mbuf* first) {
  struct st_tx_link* link = &s->tx_link[s_port];
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);

  if (unlikely(st_tx_link_changed(impl, port, link, __func__, s->idx, s_port))) {
    uint16_t nb_tx_desc = mt_if_nb_tx_desc(impl, port);

    s->last_burst_succ_time_tsc[s_port] = link->tsc;
    s->trs_link_fence[s_port] = 0;
    s->trs_link_resume_tsc[s_port] = 0;
    s->trs_rl_queue[s_port].end_tsc = 0;
    if (link->down) {
      /* before the drop below: it may free the last pkt of the frame the ring holds */
      if (s->tx_direct_chain) {
        st_tx_video_frame_link_pin(s->trs_frame_started[s_port], s_port);
        s->trs_frame_started[s_port] = NULL;
      }
      s->tx_link_resync |= 1 << s_port;
    } else {
      /* a descriptor of the ring leaves within a trs, a pkt or a pad at its rate;
       * on RL, warm-up pads enter warm_pkts * trs before packet 0 and an armed plan
       * needs refill_ns after the drain to refill its shaper bucket */
      uint64_t warm_ns = s->pacing_way[s_port] == ST21_TX_PACING_WAY_RL
                             ? (uint64_t)(s->pacing.warm_pkts * s->pacing.trs +
                                          s->rl_plan[s_port].refill_ns)
                             : 0;
      s->trs_link_resume_tsc[s_port] =
          link->tsc + (uint64_t)(nb_tx_desc * s->pacing.trs) + warm_ns;
      if (s->tx_direct_chain) s->trs_link_fence[s_port] = nb_tx_desc;
    }
  }
  if (unlikely(s->trs_link_resume_tsc[s_port]) && first && !st_tx_mbuf_get_idx(first) &&
      st_tx_mbuf_get_tsc(first) >= s->trs_link_resume_tsc[s_port])
    s->trs_link_resume_tsc[s_port] = 0;
  return link->down || s->trs_link_resume_tsc[s_port];
}

/* frees the pkts as if the NIC took them, so each later pkt still leaves at its time */
static uint16_t video_trs_link_down_drop(struct st_tx_video_session_impl* s,
                                         struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  rte_pktmbuf_free_bulk(tx_pkts, nb_pkts);
  s->stat_pkts_link_down_drop += nb_pkts;
  return nb_pkts;
}

static uint16_t video_trs_xmit_fail(struct st_tx_video_session_impl* s,
                                    enum mtl_session_port s_port, uint64_t cur_tsc) {
  uint64_t fail_duration = cur_tsc - s->last_burst_succ_time_tsc[s_port];

  if (fail_duration > s->tx_hang_detect_time_thresh) {
    err("%s(%d,%d), hang duration %" PRIu64 " ms\n", __func__, s->idx, s_port,
        fail_duration / NS_PER_MS);
    s->tx_queue_recovery_pending[s_port] = true;
    s->last_burst_succ_time_tsc[s_port] = cur_tsc;
  }

  return 0;
}

/* counts the pkts the NIC took and stamps the xmit's return, reading the clock */
static inline void video_trs_xmit_succ(struct mtl_main_impl* impl,
                                       struct st_tx_video_session_impl* s,
                                       enum mtl_session_port s_port, uint16_t tx) {
  if (unlikely(s->trs_link_fence[s_port])) video_trs_link_unpin(s, s_port, tx);
  s->stat_pkts_burst += tx;
  s->last_burst_succ_time_tsc[s_port] = mt_get_tsc(impl);
}

/* writes why the burst stopped into stat_trs_ret_code, and returns tasklet_ret */
static __rte_always_inline int video_trs_ret(struct st_tx_video_session_impl* s,
                                             enum mtl_session_port s_port, int code,
                                             int tasklet_ret) {
  s->stat_trs_ret_code[s_port] = code;
  return tasklet_ret;
}

/* a wait of delta shorter than the scheduler's sleep keeps the tasklet pending */
static __rte_always_inline int video_trs_pending(struct mtl_main_impl* impl,
                                                 uint64_t delta) {
  return delta < mt_sch_schedule_ns(impl) ? MTL_TASKLET_HAS_PENDING
                                          : MTL_TASKLET_ALL_DONE;
}

/* the ns from now to target, 0 once due; errs, naming the caller's step, on a target
 * over a second ahead, which is wrong, and returns UINT64_MAX for it */
static __rte_always_inline uint64_t
video_trs_wait_ns(const struct st_tx_video_session_impl* s, const char* step,
                  uint64_t now, uint64_t target) {
  if (now >= target) return 0;
  uint64_t delta = target - now;
  if (likely(delta <= NS_PER_S)) return delta;
  err("%s(%d), invalid target, cur %" PRIu64 " target %" PRIu64 "\n", step, s->idx, now,
      target);
  return UINT64_MAX;
}

/* keeps n pkts the burst does not send now in inflight, for the next visit */
static __rte_always_inline void video_trs_inflight_save(
    struct st_tx_video_session_impl* s, enum mtl_session_port s_port,
    struct rte_mbuf** pkts, unsigned int n) {
  s->trs_inflight_num[s_port] = n;
  s->trs_inflight_idx[s_port] = 0;
  s->trs_inflight_cnt[s_port]++;
  for (unsigned int i = 0; i < n; i++) s->trs_inflight[s_port][i] = pkts[i];
}

/* frees the dummies that fill up a frame's last bulk and counts them */
static __rte_always_inline void video_trs_drop_dummy(struct st_tx_video_session_impl* s,
                                                     struct rte_mbuf** pkts,
                                                     unsigned int n) {
  rte_pktmbuf_free_bulk(pkts, n);
  s->stat_pkts_burst_dummy = (int)(s->stat_pkts_burst_dummy + n);
}

static __rte_always_inline bool video_trs_ring_empty(struct rte_ring* ring,
                                                     struct rte_mbuf** pkts,
                                                     unsigned int bulk) {
  return !mt_rte_ring_sc_dequeue_bulk(ring, (void**)pkts, bulk, NULL);
}

static inline uint64_t video_trs_pkts_bytes(struct rte_mbuf* const* pkts,
                                            uint16_t nb_pkts) {
  uint64_t bytes = 0;
  for (uint16_t i = 0; i < nb_pkts; i++) bytes += pkts[i]->pkt_len;
  return bytes;
}

/* Sent bytes from a burst whose queued_bytes were summed before tx_burst.
 * Accepted mbufs belong to the PMD and may already be freed; only the unsent
 * tail remains caller-owned, so subtract its length. */
static inline uint64_t video_trs_sent_bytes(uint64_t queued_bytes,
                                            struct rte_mbuf* const* unsent,
                                            uint16_t nb_unsent) {
  if (likely(!nb_unsent)) return queued_bytes;
  return queued_bytes - video_trs_pkts_bytes(unsent, nb_unsent);
}

/* writes the port's bytes and pkts stats of the tx pkts the NIC took */
static __rte_always_inline void video_trs_sent_stats(struct st_tx_video_session_impl* s,
                                                     enum mtl_session_port s_port,
                                                     uint64_t queued_bytes,
                                                     struct rte_mbuf** pkts,
                                                     uint16_t nb_pkts, uint16_t tx) {
  s->port_user_stats.common.port[s_port].bytes +=
      video_trs_sent_bytes(queued_bytes, &pkts[tx], (uint16_t)(nb_pkts - tx));
  s->port_user_stats.common.port[s_port].packets += tx;
}

/* What a burst needs of its pkts, read before the NIC owns them: the first pkt's index,
 * packet 0's frame, and the bytes of all of them */
struct video_trs_pkts {
  uint32_t idx;
  struct st_frame_trans* frame;
  uint64_t queued_bytes;
};

/* Reads the pkts of a burst (at most a bulk) before the NIC owns them, and takes an RTCP
 * reference on them. */
static inline void video_trs_pkts_prepare(struct st_tx_video_session_impl* s,
                                          enum mtl_session_port s_port,
                                          struct rte_mbuf** pkts, uint16_t nb_pkts,
                                          struct video_trs_pkts* p) {
  p->idx = st_tx_mbuf_get_idx(pkts[0]);
  p->frame = p->idx ? NULL : st_tx_mbuf_get_priv(pkts[0]);
  if (!p->idx) {
    /* the frame before's pkts retried from inflight2 went first, judged as its own */
    s->trs_pkt0_tsc[s_port] = st_tx_mbuf_get_tsc(pkts[0]);
    s->trs_vrx_room_ns[s_port] = st_tx_mbuf_get_vrx_room(pkts[0]);
    s->trs_vrx_late[s_port] = false;
  }
  p->queued_bytes = video_trs_pkts_bytes(pkts, nb_pkts);
  if (s->rtcp_tx[s_port]) mt_mbuf_refcnt_inc_bulk(pkts, nb_pkts);
}

/* Flags the frame when the first pkt of a burst may reach the receiver past its drain
 * slot. It left by the burst's return, unless behind pkts on time; packet 0 also by the
 * end of the pads ahead of it, a timeslot late. */
static inline void video_trs_vrx_check(struct st_tx_video_session_impl* s,
                                       enum mtl_session_port s_port,
                                       const struct video_trs_pkts* p) {
  const struct st_tx_video_rl_plan* plan = &s->rl_plan[s_port];
  if (!plan->vrx_budget_ns) return;

  /* an all-RL builder stamps packet 0 only; its cursor moves a trs a pkt */
  uint64_t target_tsc = s->trs_pkt0_tsc[s_port] + (uint64_t)(p->idx * s->pacing.trs);
  int64_t late = (int64_t)(s->last_burst_succ_time_tsc[s_port] - target_tsc);
  if (!p->idx)
    late = RTE_MAX(late, (int64_t)(s->trs_rl_pads_end[s_port] + plan->bucket_ns -
                                   plan->refill_ns - target_tsc));
  int32_t room = s->trs_vrx_room_ns[s_port];
  if (room == ST_TX_VIDEO_RL_ROOM_START_LATE) return;
  /* past the frame's own target and its room, as start_late is past its target */
  int64_t over = late - room;
  if (over <= plan->vrx_budget_ns) return;
  if ((uint64_t)over > s->stat_rl.vrx_late_max_ns) s->stat_rl.vrx_late_max_ns = over;
  if (s->trs_vrx_late[s_port]) return;

  s->trs_vrx_late[s_port] = true;
  s->stat_rl.vrx_frames++;
  if (!p->idx) s->stat_rl.vrx_pkt0++;
  MT_USDT_ST20_TX_RL_EVENT(s->mgr->idx, s->idx, ST_TX_VIDEO_RL_CAUSE_VRX, over, p->idx);
}

/* After the NIC took the first tx pkts: RTCP buffers them, packet 0 starts its frame and
 * the port counts them. */
static inline void video_trs_pkts_sent(struct mtl_main_impl* impl,
                                       struct st_tx_video_session_impl* s,
                                       enum mtl_session_port s_port,
                                       struct rte_mbuf** pkts, uint16_t nb_pkts,
                                       uint16_t tx, const struct video_trs_pkts* p) {
  if (tx) video_trs_vrx_check(s, s_port, p);
  if (s->rtcp_tx[s_port]) {
    if (tx) mt_rtcp_tx_buffer_rtp_packets(s->rtcp_tx[s_port], pkts, tx);
    rte_pktmbuf_free_bulk(pkts, nb_pkts);
  }
  if (!tx) return;
  if (p->frame) {
    s->trs_frame_started[s_port] = p->frame;
    tv_frame_tx_start(impl, s, s_port, p->frame);
  }
  video_trs_sent_stats(s, s_port, p->queued_bytes, pkts, nb_pkts, tx);
}

/* video_trs_xmit() of a port whose link is up: one copy, which each caller calls after
 * its inline link check */
static __rte_noinline uint16_t video_trs_xmit_up(struct mtl_main_impl* impl,
                                                 struct st_tx_video_session_impl* s,
                                                 enum mtl_session_port s_port,
                                                 struct rte_mbuf** tx_pkts,
                                                 uint16_t nb_pkts) {
#ifdef MTL_HAS_IPMX
  if (s->ipmx_sr &&
      !ipmx_sr_tx_before_burst(s->ipmx_sr, s_port, s->queue[s_port], tx_pkts[0]))
    return video_trs_xmit_fail(s, s_port, mt_get_tsc(impl));
#endif
  uint32_t pkt_idx = st_tx_mbuf_get_idx(tx_pkts[0]);
  struct st_frame_trans* frame = (0 == pkt_idx) ? st_tx_mbuf_get_priv(tx_pkts[0]) : NULL;
  uint64_t queued_bytes = video_trs_pkts_bytes(tx_pkts, nb_pkts);
  if (s->rtcp_tx[s_port]) mt_mbuf_refcnt_inc_bulk(tx_pkts, nb_pkts);
  uint16_t tx = mt_txq_burst(s->queue[s_port], tx_pkts, nb_pkts);
  if (!tx) {
    if (s->rtcp_tx[s_port]) rte_pktmbuf_free_bulk(tx_pkts, nb_pkts);
    return video_trs_xmit_fail(s, s_port, mt_get_tsc(impl));
  }
  video_trs_xmit_succ(impl, s, s_port, tx);

  if (s->rtcp_tx[s_port]) {
    mt_rtcp_tx_buffer_rtp_packets(s->rtcp_tx[s_port], tx_pkts, tx);
    rte_pktmbuf_free_bulk(tx_pkts, nb_pkts);
  }

  if (0 == pkt_idx) {
    s->trs_frame_started[s_port] = frame;
    if (frame) tv_frame_tx_start(impl, s, s_port, frame);
  }

  video_trs_sent_stats(s, s_port, queued_bytes, tx_pkts, nb_pkts, tx);
  return tx;
}

/* sends pkts of a TSC, PTP or TSN port, or drops them while the link is down; packet 0
 * starts its frame (tv_frame_tx_start()), RTCP buffers them, the port counts them */
static __rte_always_inline uint16_t video_trs_xmit(struct mtl_main_impl* impl,
                                                   struct st_tx_video_session_impl* s,
                                                   enum mtl_session_port s_port,
                                                   struct rte_mbuf** tx_pkts,
                                                   uint16_t nb_pkts) {
  if (!nb_pkts) return 0;
  if (unlikely(video_trs_link_down(impl, s, s_port, tx_pkts[0])))
    return video_trs_link_down_drop(s, tx_pkts, nb_pkts);
  return video_trs_xmit_up(impl, s, s_port, tx_pkts, nb_pkts);
}

/* the fewest bytes of n consecutive pkts of a frame: NORMAL ones, pad_size bytes, but for
 * at most ceil(n * number / total) + 1 of each smaller type */
static uint64_t video_trs_rl_pkts_bytes_min(const struct st_tx_video_session_impl* s,
                                            uint16_t pad_size, uint64_t n) {
  const struct st20_packet_group_info* info = s->st20_pkt_info;
  uint64_t total = 0, bytes = n * pad_size;

  for (int i = 0; i < ST20_PKT_TYPE_MAX; i++) total += info[i].number;
  for (int i = 0; i < ST20_PKT_TYPE_MAX; i++) {
    if (!info[i].number || info[i].size >= pad_size) continue;
    uint64_t most = RTE_MIN(n, (n * info[i].number + total - 1) / total + 1);
    bytes -= RTE_MIN(bytes, most * (pad_size - info[i].size));
  }
  return bytes;
}

/* The queue end of a port with a plan and a deep queue, set with its reclaim batch; an
 * RTP-level session's pkts may be smaller than the size it gives, so it holds none. A
 * byte takes pad_ns / pad_size. At a refusal the PMD keeps less than an rs batch done:
 * a full ring counts nb_tx_desc less 3 rs batches, 2 descriptors a pkt, less a pad of
 * pre-arm cuts and the bucket the shaper may have refilled meanwhile to send at once.
 * The other 2 batches less 4 pkts are the margin a stall inside the call may take; the 4
 * stay 4 for a bulk of 16, as the PMD checks the ring pkt by pkt. */
static __rte_noinline void video_trs_rl_queue_init(struct mtl_main_impl* impl,
                                                   struct st_tx_video_session_impl* s,
                                                   enum mtl_session_port s_port,
                                                   enum mtl_port port, uint16_t rs) {
  struct st_tx_video_rl_queue* q = &s->trs_rl_queue[s_port];
  const struct st_tx_video_rl_plan* plan = &s->rl_plan[s_port];
  int descs = mt_if_nb_tx_desc(impl, port) - 3 * rs;
  uint64_t k = descs > 0 ? (uint64_t)descs / 2 : 0;

  memset(q, 0, sizeof(*q));
  s->trs_rl_stall_ns[s_port] = 0;
  if (!plan->armed || !k || !plan->pad_size || rs <= ST_SESSION_MAX_BULK ||
      s->ops.type == ST20_TYPE_RTP_LEVEL)
    return;
  uint64_t bytes = video_trs_rl_pkts_bytes_min(s, plan->pad_size, k);
  bytes -= RTE_MIN(bytes, (uint64_t)plan->pad_size);
  q->byte_q16 = (uint32_t)(plan->pad_ns * 65536 / plan->pad_size);
  uint64_t ring_ns = bytes * q->byte_q16 >> 16,
           bucket_ns = (uint64_t)ceill(plan->bucket_ns);
  q->ring_ns = ring_ns > bucket_ns ? (uint32_t)(ring_ns - bucket_ns) : 0;
  s->trs_rl_stall_ns[s_port] =
      (uint32_t)(video_trs_rl_pkts_bytes_min(s, plan->pad_size,
                                             rs - ST_SESSION_MAX_BULK) *
                     q->byte_q16 >>
                 16);
  s->trs_rl_trs_q16 = (uint64_t)ceill(s->pacing.trs * 65536);
}

/* Holds the queue end a full ring after a refused burst of video pkts returned at now.
 * Past the margin after the floor, the later of the call's start and last (the port's
 * return before this burst), both before its ring check, it counts from the floor. */
static inline void video_trs_rl_queue_full(struct st_tx_video_session_impl* s,
                                           enum mtl_session_port s_port, uint64_t now,
                                           uint64_t last) {
  struct st_tx_video_rl_queue* q = &s->trs_rl_queue[s_port];

  if (!q->ring_ns) return;
  uint64_t floor_tsc = RTE_MIN(RTE_MAX(s->mgr->visit_tsc, last), now);
  uint64_t full =
      (now - floor_tsc <= s->trs_rl_stall_ns[s_port] ? now : floor_tsc) + q->ring_ns;
  if (full > q->end_tsc) q->end_tsc = full;
}

/* The bytes the NIC took at now queue behind a held queue end. A held end not past now
 * may have let the shaper run dry, so that they start at a doorbell only the return
 * bounds: it is dropped. */
static inline void video_trs_rl_queue_add(struct st_tx_video_session_impl* s,
                                          enum mtl_session_port s_port, uint64_t bytes,
                                          uint64_t now) {
  struct st_tx_video_rl_queue* q = &s->trs_rl_queue[s_port];

  if (!q->end_tsc) return;
  if (q->end_tsc <= now)
    q->end_tsc = 0;
  else
    q->end_tsc += bytes * q->byte_q16 >> 16;
}

/* st22 has no VRX to keep: no reclaim, refusal, catch-up or packet 0 scans on its RL */
static __rte_always_inline bool video_trs_rl_plain(
    const struct st_tx_video_session_impl* s) {
  return s->s_type == MT_ST22_HANDLE_TX_VIDEO;
}

/* Counts the tx_bursts of an RL port against the rs batches the wire makes done: the PMD
 * frees the oldest done batch in a tx_burst, an empty one too, while more than 2 batches
 * are in use. A batch holds at least rs_thresh / 2 pkts, so one is done at most each
 * batch time. A call at or after trs_reclaim_tsc goes for that batch; the next is due a
 * batch time on. A burst passes idle_tsc 0, an idle visit its time: it calls only for a
 * due batch. */
static inline void video_trs_rl_reclaim(struct mtl_main_impl* impl,
                                        struct st_tx_video_session_impl* s,
                                        enum mtl_session_port s_port, uint64_t idle_tsc) {
  uint64_t now = idle_tsc ? idle_tsc : s->last_burst_succ_time_tsc[s_port];
  uint64_t next = s->trs_reclaim_tsc[s_port];
  if (now < next) return;
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  uint16_t rs = mt_if_tx_reclaim_rs_thresh(impl, port);
  if (!rs || video_trs_rl_plain(s)) return;
  if (idle_tsc) mt_txq_reclaim(s->queue[s_port]);
  uint64_t batch_ns = s->trs_reclaim_batch_ns[s_port];
  if (!batch_ns) {
    const struct st_tx_video_rl_plan* plan = &s->rl_plan[s_port];
    uint32_t normal = s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
    long double pkt_ns = plan->armed
                             ? st_tx_video_rl_pad_ns(plan->pad_ns, plan->pad_size, normal)
                             : s->pacing.trs;
    batch_ns = (uint64_t)(rs / 2 * pkt_ns);
    s->trs_reclaim_batch_ns[s_port] = batch_ns;
    s->trs_reclaim_ring_ns[s_port] =
        (uint64_t)mt_if_nb_tx_desc(impl, port) / rs * batch_ns;
    video_trs_rl_queue_init(impl, s, s_port, port, rs);
  }
  uint64_t behind = s->trs_reclaim_ring_ns[s_port];
  s->trs_reclaim_tsc[s_port] = RTE_MAX(next, now > behind ? now - behind : 0) + batch_ns;
}

/* an idle visit's reclaim: only a port that reclaims reads the clock for it */
static inline void video_trs_rl_reclaim_idle(struct mtl_main_impl* impl,
                                             struct st_tx_video_session_impl* s,
                                             enum mtl_session_port s_port) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  if (mt_if_tx_reclaim_rs_thresh(impl, port) && !video_trs_rl_plain(s))
    video_trs_rl_reclaim(impl, s, s_port, mt_get_tsc(impl));
}

/* mt_txq_burst() of an RL port: every RL transmitter burst goes through here, so each
 * counts as a free call (video_trs_rl_reclaim()). It stamps a burst the NIC took and
 * reports a refused one (video_trs_xmit_fail()), which holds the queue end for a burst
 * of video pkts (video_trs_rl_queue_full()). One the NIC took short or not at all found
 * the oldest batch not done, so none is due before its return. */
static inline uint16_t video_trs_rl_txq_xmit(struct mtl_main_impl* impl,
                                             struct st_tx_video_session_impl* s,
                                             enum mtl_session_port s_port,
                                             struct rte_mbuf** tx_pkts, uint16_t nb_pkts,
                                             bool video) {
  uint64_t last = s->last_burst_succ_time_tsc[s_port];
  uint16_t tx = mt_txq_burst(s->queue[s_port], tx_pkts, nb_pkts);
  uint64_t now;
  if (tx) {
    video_trs_xmit_succ(impl, s, s_port, tx);
    video_trs_rl_reclaim(impl, s, s_port, 0);
    now = s->last_burst_succ_time_tsc[s_port];
  } else {
    now = mt_get_tsc(impl);
    video_trs_xmit_fail(s, s_port, now);
  }
  if (tx < nb_pkts) s->trs_reclaim_tsc[s_port] = RTE_MAX(s->trs_reclaim_tsc[s_port], now);
  if (video && tx < nb_pkts) video_trs_rl_queue_full(s, s_port, now, last);
  return tx;
}

/* Moves trs_rl_pads_end past the tx pads just sent, and an IPMX SR ahead of packet 0,
 * and returns their bytes. The shaper starts them at the burst's return less refill_ns,
 * or after the pads before, and drains them by their bytes: pad_ns per pre-arm pad, or
 * trs per NORMAL one without a plan. */
static inline uint32_t video_trs_pads_end(struct st_tx_video_session_impl* s,
                                          enum mtl_session_port s_port,
                                          struct rte_mbuf** pads, uint16_t tx) {
  const struct st_tx_video_rl_plan* plan = &s->rl_plan[s_port];
  long double pad_ns = plan->armed ? plan->pad_ns : s->pacing.trs;
  uint32_t pad_size =
      plan->armed ? plan->pad_size : s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
  long double start = (long double)s->last_burst_succ_time_tsc[s_port] - plan->refill_ns;
  uint32_t bytes = 0;

  for (uint16_t i = 0; i < tx; i++) bytes += pads[i]->pkt_len;
  s->trs_rl_pads_end[s_port] =
      RTE_MAX(s->trs_rl_pads_end[s_port], start) + pad_ns * bytes / pad_size;
  return bytes;
}

/* sends pads on an RL port, or drops them on a link down; moves trs_rl_pads_end */
static uint16_t video_trs_xmit_pads(struct mtl_main_impl* impl,
                                    struct st_tx_video_session_impl* s,
                                    enum mtl_session_port s_port,
                                    struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  if (unlikely(video_trs_link_down(impl, s, s_port, NULL)))
    return video_trs_link_down_drop(s, tx_pkts, nb_pkts);
  uint16_t tx = video_trs_rl_txq_xmit(impl, s, s_port, tx_pkts, nb_pkts, false);
  if (tx)
    video_trs_rl_queue_add(s, s_port, video_trs_pads_end(s, s_port, tx_pkts, tx),
                           s->last_burst_succ_time_tsc[s_port]);
  return tx;
}

#ifdef MTL_HAS_IPMX
/* The SR of packet 0's frame ahead of it on an RL port, timed as a pad. False when the
 * NIC refused it: packet 0 waits, the SR retries ahead of it. */
static bool video_trs_rl_sr_xmit(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s,
                                 enum mtl_session_port s_port, struct rte_mbuf* pkt0) {
  if (likely(!ipmx_sr_tx_has_pending(s->ipmx_sr, s_port))) return true;
  struct rte_mbuf* sr = ipmx_sr_tx_pending_get(s->ipmx_sr, s_port, pkt0);
  if (!sr) return true;
  uint16_t tx = video_trs_xmit_pads(impl, s, s_port, &sr, 1);
  ipmx_sr_tx_pending_done(s->ipmx_sr, s_port, tx);
  return tx;
}
#endif

/* video_trs_xmit() of an RL port, which reads the pkts before the NIC owns them and
 * keeps the wire end */
static uint16_t video_trs_rl_xmit(struct mtl_main_impl* impl,
                                  struct st_tx_video_session_impl* s,
                                  enum mtl_session_port s_port, struct rte_mbuf** tx_pkts,
                                  uint16_t nb_pkts) {
  struct video_trs_pkts p;

  if (unlikely(video_trs_link_down(impl, s, s_port, NULL)))
    return video_trs_link_down_drop(s, tx_pkts, nb_pkts);
#ifdef MTL_HAS_IPMX
  if (s->ipmx_sr && nb_pkts && !video_trs_rl_sr_xmit(impl, s, s_port, tx_pkts[0]))
    return 0;
#endif
  video_trs_pkts_prepare(s, s_port, tx_pkts, nb_pkts, &p);
  uint16_t tx = video_trs_rl_txq_xmit(impl, s, s_port, tx_pkts, nb_pkts, true);
  if (!tx) {
    video_trs_pkts_sent(impl, s, s_port, tx_pkts, nb_pkts, 0, &p);
    return 0;
  }
  if (tx == nb_pkts)
    video_trs_rl_queue_add(s, s_port, p.queued_bytes,
                           s->last_burst_succ_time_tsc[s_port]);
  s->trs_wire_tsc[s_port] =
      RTE_MAX(s->trs_wire_tsc[s_port], s->last_burst_succ_time_tsc[s_port]) +
      st_tx_video_pacing_tx_trs(&s->pacing, tx);
  video_trs_pkts_sent(impl, s, s_port, tx_pkts, nb_pkts, tx, &p);
  return tx;
}

/* the trs slots from the clock's now to target_tsc, negative when overdue */
static inline int64_t video_trs_rl_pkts_needed(struct mtl_main_impl* impl,
                                               uint64_t target_tsc, long double trs) {
  uint64_t cur_tsc = mt_get_tsc(impl);
  /* Keep overdue targets negative. */
  int64_t delta = (int64_t)(target_tsc - cur_tsc);
  return (int64_t)((delta + trs - 1) / trs);
}

/* warm start for the first packet */
static __rte_noinline void video_trs_rl_warm_up(struct mtl_main_impl* impl,
                                                struct st_tx_video_session_impl* s,
                                                enum mtl_session_port s_port) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  uint64_t target_tsc = s->trs_target_tsc[s_port];
  struct rte_mbuf* pad = s->pad[s_port][ST20_PKT_TYPE_NORMAL];
  int64_t pkts_needed;
  unsigned int tx;
  int sent = 0;
  MTL_MAY_UNUSED(sent);

  if (!target_tsc) {
    err("%s(%d), target_tsc is zero\n", __func__, s->idx);
    return;
  }

  pkts_needed = video_trs_rl_pkts_needed(impl, target_tsc, pacing->trs);
  if (pkts_needed < 0 || pkts_needed > pacing->warm_pkts) {
    dbg("%s(%d), mismatch timing with %ld\n", __func__, s->idx, pkts_needed);
    s->port_user_stats.stat_trans_troffset_mismatch++;
    return;
  }

  /* Each attempted pad consumes one interval from the bounded plan. */
  while (pkts_needed > 0) {
    rte_mbuf_refcnt_update(pad, 1);
    tx = video_trs_xmit_pads(impl, s, s_port, &s->pad[s_port][ST20_PKT_TYPE_NORMAL], 1);
    if (tx < 1) {
      s->trs_pad_inflight_num[s_port]++;
      s->trs_pad_inflight[s_port] = pad;
    }
    sent++;

    int64_t remaining = video_trs_rl_pkts_needed(impl, target_tsc, pacing->trs);
    if (remaining < pkts_needed - 1) {
      s->port_user_stats.stat_trans_recalculate_warmup++;
      dbg("%s(%d), recalculated pkts_needed %ld -> %ld after %d pkts\n", __func__, s->idx,
          pkts_needed - 1, remaining, sent);
    }
    pkts_needed = RTE_MIN(pkts_needed - 1, remaining);
  }
}

/* the burst's first coarse pads become the coarse trim pad, the next fine ones the fine
 */
static void video_trs_rl_trim(struct st_tx_video_session_impl* s,
                              enum mtl_session_port s_port, struct rte_mbuf** pads,
                              const struct st_tx_video_rl_burst* b) {
  for (unsigned int i = 0; i < b->coarse + b->fine; i++)
    pads[i] = s->trim_pad[s_port][i < b->coarse ? ST_TX_VIDEO_RL_TRIM_PAD_COARSE
                                                : ST_TX_VIDEO_RL_TRIM_PAD_FINE];
}

/* one update per mbuf, as each same-mbuf atomic ahead of the doorbell delays packet 0 */
static inline void video_trs_rl_pads_ref(struct st_tx_video_session_impl* s,
                                         enum mtl_session_port s_port, int16_t coarse,
                                         int16_t fine, int16_t uncut) {
  struct rte_mbuf** trim_pad = s->trim_pad[s_port];

  if (coarse) rte_mbuf_refcnt_update(trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_COARSE], coarse);
  if (fine) rte_mbuf_refcnt_update(trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_FINE], fine);
  if (uncut) rte_mbuf_refcnt_update(s->pre_arm_pad[s_port], uncut);
}

/* drops the pads the NIC refused, which wait to retry ahead of packet 0 */
static __rte_noinline void video_trs_rl_pads_drop(struct st_tx_video_session_impl* s,
                                                  enum mtl_session_port s_port) {
  if (s->trs_pad_inflight_num[s_port])
    rte_mbuf_refcnt_update(s->trs_pad_inflight[s_port],
                           (int16_t)-s->trs_pad_inflight_num[s_port]);
  s->trs_pad_inflight_num[s_port] = 0;
}

/* Whether an RL port is refused: at IDLE, its last burst found the NIC TX ring full and
 * packet 0 is still first in its inflight pkts. This follows a pre-arm, or a packet 0
 * dequeued past its target. Its visit retries the burst, and packet 0 is as late as that
 * retry. Tail ports keep trs_target_tsc and wait in the release scans instead. */
static inline bool video_trs_rl_refused(const struct st_tx_video_session_impl* s,
                                        int s_port) {
  int ret = s->stat_trs_ret_code[s_port];
  if (ret != -STI_RLTRS_BURST_INFLIGHT_FAIL && ret != -STI_RLTRS_BURST_PAD_INFLIGHT_FAIL)
    return false;
  if (s->pacing_way[s_port] != ST21_TX_PACING_WAY_RL || video_trs_rl_plain(s) ||
      s->rl_state[s_port] != ST_TX_VIDEO_RL_STATE_IDLE || s->trs_target_tsc[s_port] ||
      !s->trs_inflight_num[s_port])
    return false;
  return !st_tx_mbuf_get_idx(s->trs_inflight[s_port][s->trs_inflight_idx[s_port]]);
}

/* Notes, after the session in slot sidx ran, which of its RL ports are refused, for the
 * late entries of the other sessions to read without touching it. */
static inline void video_trs_rl_note_refused(struct st_tx_video_sessions_mgr* mgr,
                                             int sidx,
                                             const struct st_tx_video_session_impl* s) {
  uint8_t ports = 0;

  for (int p = 0; p < s->ops.num_port; p++) ports |= video_trs_rl_refused(s, p) << p;
  atomic_store_explicit(&mgr->trs_refused[sidx], ports, memory_order_relaxed);
}

/* Whether a port of another session of mgr is refused, unless the control plane holds
 * that session, as its own visit would skip it. */
static bool video_trs_rl_any_refused(struct st_tx_video_sessions_mgr* mgr, int own) {
  for (int sidx = 0; sidx < mgr->max_idx; sidx++) {
    /* a flag read just before a writer clears it costs one hold more: later, never early
     */
    if (sidx != own &&
        atomic_load_explicit(&mgr->trs_refused[sidx], memory_order_relaxed) &&
        !rte_spinlock_is_locked(&mgr->mutex[sidx]))
      return true;
  }
  return false;
}

/* whether a pre-arm fits before target_tsc behind the pads of a stalled burst */
static inline bool video_trs_rl_fits(const struct st_tx_video_session_impl* s,
                                     enum mtl_session_port s_port, uint64_t target_tsc) {
  const struct st_tx_video_rl_plan* plan = &s->rl_plan[s_port];

  return ceill((target_tsc - s->trs_rl_pads_end[s_port]) / plan->pad_ns) >=
         plan->trim_pads;
}

/* Queues pre-arm pads for packet 0 to launch behind, timed so that a shaper with the
 * plan's bucket ends them at the target within a fine trim; the real bucket is an aim
 * smaller, so the real shaper ends them an aim later. Returns false to hold packet 0
 * until its target, or with *again to start over at a later visit, once the pads of a
 * burst stalled past absorb_ns have drained. trs_rl_tail: packet 0 goes with the last
 * burst, sized from trs_rl_drained. */
static __rte_noinline bool video_trs_rl_pre_arm(struct mtl_main_impl* impl,
                                                struct st_tx_video_session_impl* s,
                                                enum mtl_session_port s_port,
                                                bool* again) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  const struct st_tx_video_rl_plan* plan = &s->rl_plan[s_port];
  uint64_t target_tsc = s->trs_target_tsc[s_port];
  long double drain = plan->pad_ns;
  long double credit = plan->bucket_ns;
  uint16_t pad_size = plan->pad_size;
  int64_t trim_pads = plan->trim_pads;
  struct rte_mbuf* pad = s->pre_arm_pad[s_port];
  struct rte_mbuf* pads[ST_TX_VIDEO_RL_MAX_PADS_PER_BURST];
  struct st_tx_video_rl_burst b;
  int64_t gap;
  long double drained;
  bool tail = false;
  unsigned int tx;
  int sent = 0;
  bool hold = false;

  s->trs_rl_tail[s_port] = false;
  *again = false;
  if (!target_tsc) {
    err("%s(%d), target_tsc is zero\n", __func__, s->idx);
    return false;
  }
#ifdef MTL_HAS_IPMX
  /* an armed plan ends the pads the SR's shaper time early, packet 0 keeps its launch */
  if (s->ipmx_sr) target_tsc -= ipmx_sr_tx_rl_lead_ns(s->ipmx_sr, s_port, plan);
#endif

  gap = (int64_t)(target_tsc - mt_get_tsc(impl));
  /* the lower bound is video_trs_rl_warm_up()'s pkts_needed < 0 */
  if (gap > pacing->warm_pkts * pacing->trs || gap <= 1 - 2 * pacing->trs) {
    dbg("%s(%d), mismatch timing with gap %" PRId64 "\n", __func__, s->idx, gap);
    /* a port starting over is late by a stall it counted, as a held one is */
    if (!s->trs_rl_pads_end[s_port]) s->port_user_stats.stat_trans_troffset_mismatch++;
    return false;
  }
  if (gap <= 0) return false;

  /* when the shaper finishes what is queued: an idle one sends the plan's bucket, credit
   * ns, at once */
  drained = target_tsc - gap - credit;
  /* the pads of a stalled burst may still be queued, or the bucket not full again */
  if (drained < s->trs_rl_pads_end[s_port]) {
    *again = video_trs_rl_fits(s, s_port, target_tsc);
    return false;
  }
  /* a held queue end past the shaper's start: the pads go behind the frame before */
  uint64_t queue_end = s->trs_rl_queue[s_port].end_tsc;
  if (queue_end && queue_end > drained) {
    drained = queue_end;
    if (queue_end > target_tsc - gap && s->trs_rl_behind_tsc[s_port] != target_tsc) {
      s->trs_rl_behind_tsc[s_port] = target_tsc;
      s->stat_rl.pre_arm_behind++;
    }
  }
  /* Late entry: too few pads fit before the target to trim packet 0 onto it. Packet 0
   * then goes with the last pads in one call, up to a pad late, if that is within
   * absorb_ns; else it is held. */
  if (ceill((target_tsc - drained) / drain) < trim_pads) {
    dbg("%s(%d), late entry with gap %" PRId64 "\n", __func__, s->idx, gap);
    /* Refused pads, of its other port or of another session, are retried first: one
     * call more than the hold makes would delay that retry. */
    if ((s->ops.num_port > 1 && video_trs_rl_refused(s, !s_port)) ||
        video_trs_rl_any_refused(s->mgr, s->idx))
      return false;
    /* behind a held queue end past the target no pad is queued: packet 0 is held to
     * its target, so that it is never early whatever the bound */
    if (drained >= target_tsc) return false;
    /* with a pad past absorb_ns, only a port late already when the transmitter call
     * began goes as a tail */
    if (drain > plan->absorb_ns) {
      if (ceill((target_tsc - s->mgr->visit_tsc + credit) / drain) >= trim_pads)
        return false;
      b = st_tx_video_rl_next_burst(drain, pad_size, trim_pads, target_tsc, drained);
      if (st_tx_video_rl_cut_short(&b, drain, pad_size, target_tsc, drained) >
          plan->absorb_ns)
        return false;
    }
    tail = true;
  }

  /* Each burst is sized from a fresh tsc. Pads the NIC refuses are retried ahead of
   * packet 0, so counting them as queued now can only make the launch later. */
  while (true) {
    long double start = mt_get_tsc(impl) - credit;
    bool idle = drained <= start;
    if (drained < start) {
      drained = start;
      if (sent) {
        s->port_user_stats.stat_trans_recalculate_warmup++;
        dbg("%s(%d), shaper idle after %d pkts\n", __func__, s->idx, sent);
        /* the rest no longer fits trim_pads: hold packet 0 behind the queued pads */
        if (ceill((target_tsc - drained) / drain) < trim_pads) {
          dbg("%s(%d), too few pads left, hold\n", __func__, s->idx);
          hold = true;
          break;
        }
      }
    }
    if (target_tsc <= drained) break;

    b = st_tx_video_rl_next_burst(drain, pad_size, trim_pads, target_tsc, drained);
    if (tail && !hold && b.last) break;
    /* the last pads cannot cut packet 0 onto its target: a late entry, tail within
     * absorb_ns, else hold */
    if (b.last && !hold) {
      long double cut_short =
          st_tx_video_rl_cut_short(&b, drain, pad_size, target_tsc, drained);
      if (cut_short >= drain * ST_TX_VIDEO_RL_TRIM_FINE / pad_size) {
        hold = cut_short > plan->absorb_ns;
        tail = !hold;
        break;
      }
    }
    if (idle && !b.last) b.n = RTE_MIN(b.n, plan->anchor_pads);
    for (unsigned int i = 0; i < b.n; i++) pads[i] = pad;
    video_trs_rl_trim(s, s_port, pads, &b);
    video_trs_rl_pads_ref(s, s_port, (int16_t)b.coarse, (int16_t)b.fine,
                          (int16_t)(b.n - b.coarse - b.fine));
    tx = video_trs_xmit_pads(impl, s, s_port, pads, b.n);
    /* a refused trim pad is retried as an uncut one: later, never early */
    if (tx < b.coarse + b.fine) {
      int16_t coarse = (int16_t)(b.coarse - RTE_MIN(b.coarse, tx));
      int16_t fine = (int16_t)(b.coarse + b.fine - RTE_MAX(b.coarse, tx));
      video_trs_rl_pads_ref(s, s_port, (int16_t)-coarse, (int16_t)-fine,
                            (int16_t)(coarse + fine));
    }
    s->trs_pad_inflight_num[s_port] += b.n - tx;
    if (tx < b.n) s->trs_pad_inflight[s_port] = pad;

    /* A burst returning ST_TX_VIDEO_RL_STALL_NS past the plan stalled: its doorbell
     * found the shaper idle at a time only its return bounds. Planned on, the pads end
     * late by up to the gap, never early: within absorb_ns they go on. Past it none
     * follow, and the pre-arm starts over once these have drained, if it still fits. */
    long double latest = s->last_burst_succ_time_tsc[s_port] - credit;
    if (tx && drained + ST_TX_VIDEO_RL_STALL_NS < latest) {
      s->port_user_stats.stat_trans_recalculate_warmup++;
      dbg("%s(%d), burst stalled after %d pkts\n", __func__, s->idx, sent);
      if (latest - drained > plan->absorb_ns) {
        video_trs_rl_pads_drop(s, s_port);
        *again = video_trs_rl_fits(s, s_port, target_tsc);
        return false;
      }
    }
    drained += st_tx_video_rl_burst_ns(&b, drain, pad_size);
    sent += (int)b.n;
    if (b.last) break;
  }

  s->trs_rl_tail[s_port] = tail && !hold;
  s->trs_rl_drained[s_port] = drained;
  return !hold;
}

static inline unsigned int video_trs_rl_due_slices(int pkt_idx, float pad_interval,
                                                   unsigned int n);

/* The last pre-arm burst, sized now from the drain end the pre-arm left, and the
 * inflight pkts of packet 0 behind it, in one call. Pads that would leave packet 0 past
 * absorb_ns are not sent: before its target it returns 0 at IDLE, for the caller to hold
 * it, and after it packet 0 goes alone. An IPMX SR goes between the pads and the pkts.
 * Returns the pkts sent and sets *pads_tx; refused pads, and a refused SR, retry ahead
 * of the pkts. */
static __rte_noinline uint16_t video_trs_rl_xmit_tail(struct mtl_main_impl* impl,
                                                      struct st_tx_video_session_impl* s,
                                                      enum mtl_session_port s_port,
                                                      uint64_t target_tsc,
                                                      uint16_t* pads_tx) {
  const struct st_tx_video_rl_plan* plan = &s->rl_plan[s_port];
#ifdef MTL_HAS_IPMX
  struct rte_mbuf* tx_pkts[ST_TX_VIDEO_RL_MAX_PADS_PER_BURST + 1 + ST_TX_VIDEO_MAX_BULK];
  struct rte_mbuf* sr = NULL;
#else
  struct rte_mbuf* tx_pkts[ST_TX_VIDEO_RL_MAX_PADS_PER_BURST + ST_TX_VIDEO_MAX_BULK];
#endif
  struct rte_mbuf** pkts = &s->trs_inflight[s_port][s->trs_inflight_idx[s_port]];
  uint16_t nb_pkts = s->trs_inflight_num[s_port];
  struct st_tx_video_rl_burst b = {0};
  struct video_trs_pkts p;

  s->trs_rl_tail[s_port] = false;
  /* a bulk of 16 up to its first due slice after packet 0's, which pads none */
  if (nb_pkts > ST_SESSION_MAX_BULK) {
    unsigned int due = video_trs_rl_due_slices(
        ST_SESSION_MAX_BULK, s->pacing.pad_interval, nb_pkts - ST_SESSION_MAX_BULK);
    if (due) nb_pkts = (uint16_t)(ST_SESSION_MAX_BULK * (1 + rte_bsf32(due)));
  }
  /* no pads: packet 0 and the pkts behind it go as the NIC took them */
  if (unlikely(video_trs_link_down(impl, s, s_port, NULL)))
    return video_trs_link_down_drop(s, pkts, nb_pkts);
#ifdef MTL_HAS_IPMX
  /* the pads end the SR's shaper time early, as video_trs_rl_pre_arm() planned them */
  if (s->ipmx_sr) target_tsc -= ipmx_sr_tx_rl_lead_ns(s->ipmx_sr, s_port, plan);
#endif
  uint64_t now = mt_get_tsc(impl);
  long double drained = RTE_MAX(s->trs_rl_drained[s_port], now - plan->bucket_ns);

  if (target_tsc > drained) {
    b = st_tx_video_rl_next_burst(plan->pad_ns, plan->pad_size, plan->trim_pads,
                                  target_tsc, drained);
    /* behind pads short of the last burst packet 0 would be early, or past absorb_ns:
     * hold to the target, or after it go alone */
    if (!b.last || st_tx_video_rl_cut_short(&b, plan->pad_ns, plan->pad_size, target_tsc,
                                            drained) > plan->absorb_ns) {
      if (now < target_tsc) return 0;
      b = (struct st_tx_video_rl_burst){0};
    }
  }
  struct rte_mbuf* pad = s->pre_arm_pad[s_port];
  for (unsigned int i = 0; i < b.n; i++) tx_pkts[i] = pad;
  video_trs_rl_trim(s, s_port, tx_pkts, &b);
  video_trs_rl_pads_ref(s, s_port, (int16_t)b.coarse, (int16_t)b.fine,
                        (int16_t)(b.n - b.coarse - b.fine));
  uint16_t head = b.n;
#ifdef MTL_HAS_IPMX
  if (s->ipmx_sr) sr = ipmx_sr_tx_pending_get(s->ipmx_sr, s_port, pkts[0]);
  if (sr) tx_pkts[head++] = sr;
#endif
  for (uint16_t i = 0; i < nb_pkts; i++) tx_pkts[head + i] = pkts[i];
  video_trs_pkts_prepare(s, s_port, pkts, nb_pkts, &p);

  uint16_t tx = video_trs_rl_txq_xmit(impl, s, s_port, tx_pkts, head + nb_pkts, false);
#ifdef MTL_HAS_IPMX
  if (sr) ipmx_sr_tx_pending_done(s->ipmx_sr, s_port, tx > b.n);
#endif
  *pads_tx = RTE_MIN(tx, b.n);
  uint16_t pkts_tx = tx > head ? tx - head : 0;
  if (*pads_tx < b.coarse + b.fine) {
    int16_t coarse = (int16_t)(b.coarse - RTE_MIN(b.coarse, *pads_tx));
    int16_t fine = (int16_t)(b.coarse + b.fine - RTE_MAX(b.coarse, *pads_tx));
    video_trs_rl_pads_ref(s, s_port, (int16_t)-coarse, (int16_t)-fine,
                          (int16_t)(coarse + fine));
  }
  if (!tx) {
    /* A full ring took none: drop the pads and hold packet 0 to its target, which costs
     * no call until then, as the hold. */
    video_trs_rl_pads_ref(s, s_port, 0, 0, (int16_t)-b.n);
    s->rl_state[s_port] = ST_TX_VIDEO_RL_STATE_WAIT_TARGET;
    video_trs_pkts_sent(impl, s, s_port, pkts, nb_pkts, 0, &p);
    return 0;
  }
  s->trs_pad_inflight_num[s_port] += b.n - *pads_tx;
  if (*pads_tx < b.n) s->trs_pad_inflight[s_port] = pad;
  uint64_t bytes =
      video_trs_pads_end(s, s_port, tx_pkts, RTE_MIN(tx, head)) +
      video_trs_sent_bytes(p.queued_bytes, &pkts[pkts_tx], nb_pkts - pkts_tx);
  video_trs_rl_queue_add(s, s_port, bytes, s->last_burst_succ_time_tsc[s_port]);
  /* a stall before the doorbell, as video_trs_rl_pre_arm() counts one */
  long double latest = s->last_burst_succ_time_tsc[s_port] - plan->bucket_ns;
  if (*pads_tx && drained + ST_TX_VIDEO_RL_STALL_NS < latest)
    s->port_user_stats.stat_trans_recalculate_warmup++;
  video_trs_pkts_sent(impl, s, s_port, pkts, nb_pkts, pkts_tx, &p);
  return pkts_tx;
}

/* Whether a held queue end is more than a trs past pkt idx's target: behind its targets
 * the NIC leaves a due pad's time to the pkts. The trs covers the aim packet 0 leaves
 * after its own target. */
static inline bool video_trs_rl_behind(const struct st_tx_video_session_impl* s,
                                       enum mtl_session_port s_port, uint32_t idx) {
  const struct st_tx_video_rl_queue* q = &s->trs_rl_queue[s_port];

  return q->end_tsc &&
         q->end_tsc > s->trs_pkt0_tsc[s_port] + ((idx + 1) * s->trs_rl_trs_q16 >> 16);
}

/* fmodf(pkt_idx + 1 + pad_interval / 2, pad_interval) < bulk: below 2^28 the double
 * quotient of two floats truncates to the exact integer part */
static inline bool video_trs_rl_pad_due(int pkt_idx, float pad_interval, int bulk) {
  double y = (double)pad_interval;
  double x = (double)((float)(pkt_idx + 1) + pad_interval * 0.5f);
  if (unlikely(y <= 0.0 || x / y >= 268435456.0))
    return fmodf((float)x, pad_interval) < (float)bulk;
  return (float)(x - __builtin_trunc(x / y) * y) < (float)bulk;
}

/* Bit j: video_trs_rl_pad_due() of slice j of the n pkts from frame index pkt_idx. The
 * slices' remainders lie 4 apart, so unless the first lies within the float rounding of
 * x, under 2^-3 below 2^21, of 0 or of a wrap before the last slice, only the first can
 * be due: one division decides most bulks. */
static inline unsigned int video_trs_rl_due_slices(int pkt_idx, float pad_interval,
                                                   unsigned int n) {
  const unsigned int slice = ST_SESSION_MAX_BULK;
  RTE_ASSERT(n > 0);
  unsigned int last = (n - 1) / slice;
  unsigned int due;
  double y = (double)pad_interval;
  double x = (double)((float)(pkt_idx + 1) + pad_interval * 0.5f);

  if (likely(y > 0.0 && x < 2097152.0 && x / y < 268435456.0)) {
    double r = x - __builtin_trunc(x / y) * y;
    due = (float)r < (float)RTE_MIN(n, slice);
    if (likely(r >= 0.5 && r + (double)(slice * last) < y - 0.5)) return due;
  } else {
    due = video_trs_rl_pad_due(pkt_idx, pad_interval, (int)RTE_MIN(n, slice));
  }
  for (unsigned int j = 1; j <= last; j++) {
    unsigned int q = j * slice;
    due |= (unsigned int)video_trs_rl_pad_due(pkt_idx + (int)q, pad_interval,
                                              (int)RTE_MIN(slice, n - q))
           << j;
  }
  return due;
}

/* Bursts the n pkts of an RL bulk of 16 with a pad after each slice of 4 that bulk 4 pads
 * after, from the first slice if *new_slice, else from the next. It stops at a short
 * burst, which pads its slice at once, and at a refused pad, so that no pkt passes it:
 * then *new_slice says the rest starts at an untried slice. */
static unsigned int video_trs_rl_slices(struct mtl_main_impl* impl,
                                        struct st_tx_video_session_impl* s,
                                        enum mtl_session_port s_port,
                                        struct rte_mbuf** pkts, unsigned int n,
                                        bool* new_slice) {
  struct rte_mbuf** pad = &s->pad[s_port][ST20_PKT_TYPE_NORMAL];
  int pkt_idx = (int)st_tx_mbuf_get_idx(pkts[0]);
  unsigned int first =
      *new_slice ? 0 : ST_SESSION_MAX_BULK - (unsigned int)pkt_idx % ST_SESSION_MAX_BULK;
  unsigned int due = first < n
                         ? video_trs_rl_due_slices(pkt_idx + (int)first,
                                                   s->pacing.pad_interval, n - first)
                         : 0;
  unsigned int sent = 0;

  *new_slice = false;
  while (due) {
    unsigned int q = first + (unsigned int)rte_bsf32(due) * ST_SESSION_MAX_BULK;
    unsigned int end = RTE_MIN(q + ST_SESSION_MAX_BULK, n);
    unsigned int nb = end - sent;
    unsigned int tx = video_trs_rl_xmit(impl, s, s_port, &pkts[sent], (uint16_t)nb);

    due &= due - 1;
    sent += tx;
    if (sent < q) return sent;
    if (unlikely(video_trs_rl_behind(s, s_port, (uint32_t)pkt_idx + end))) {
      s->stat_rl.pads_left_out++;
    } else {
      rte_mbuf_refcnt_update(*pad, 1);
      if (!video_trs_xmit_pads(impl, s, s_port, pad, 1)) {
        s->trs_pad_inflight_num[s_port]++;
        s->trs_pad_inflight[s_port] = *pad;
        *new_slice = tx == nb;
        return sent;
      }
    }
    if (tx < nb) return sent;
  }
  if (sent < n)
    sent += video_trs_rl_xmit(impl, s, s_port, &pkts[sent], (uint16_t)(n - sent));
  return sent;
}

/* sends a bulk on an RL port, keeps what the NIC refused in inflight, or in inflight2
 * with use_two, and inserts the in-frame pad when one is due; a bulk of 16 pads its
 * slices as it goes */
static void video_trs_rl_send_bulk(struct mtl_main_impl* impl,
                                   struct st_tx_video_session_impl* s,
                                   enum mtl_session_port s_port, struct rte_mbuf** pkts,
                                   int bulk, bool use_two) {
  struct st_tx_video_pacing* pacing = &s->pacing;
  bool slices = s->bulk > ST_SESSION_MAX_BULK && !use_two;
  bool new_slice = true;
  int tx = slices ? (int)video_trs_rl_slices(impl, s, s_port, pkts, (unsigned int)bulk,
                                             &new_slice)
                  : video_trs_rl_xmit(impl, s, s_port, &pkts[0], bulk);

  if (tx < bulk) {
    unsigned int remaining = bulk - tx;

    if (!use_two) {
      video_trs_inflight_save(s, s_port, &pkts[tx], remaining);
      s->trs_inflight_new_slice[s_port] = new_slice;
    } else {
      s->trs_inflight_num2[s_port] = remaining;
      s->trs_inflight_idx2[s_port] = 0;
      s->trs_inflight_cnt2[s_port]++;
      for (unsigned int i = 0; i < remaining; i++)
        s->trs_inflight2[s_port][i] = pkts[tx + i];
    }
  }
  if (slices) return;

  int pkt_idx = (int)st_tx_mbuf_get_idx(pkts[0]);
  if (video_trs_rl_pad_due(pkt_idx, pacing->pad_interval, bulk)) {
    if (unlikely(video_trs_rl_behind(s, s_port, pkt_idx + bulk))) {
      s->stat_rl.pads_left_out++;
    } else {
      struct rte_mbuf* pad = s->pad[s_port][ST20_PKT_TYPE_NORMAL];
      rte_mbuf_refcnt_update(pad, 1);
      tx = video_trs_xmit_pads(impl, s, s_port, &pad, 1);
      if (tx < 1) {
        s->trs_pad_inflight_num[s_port]++;
        s->trs_pad_inflight[s_port] = pad;
      }
    }
  }
}

/* true while cur_tsc is short of target_tsc, or the target is over a second ahead:
 * writes TARGET_TSC_NOT_REACH and the tasklet return */
static bool video_trs_rl_target_wait(struct mtl_main_impl* impl,
                                     struct st_tx_video_session_impl* s,
                                     enum mtl_session_port s_port, uint64_t cur_tsc,
                                     uint64_t target_tsc, int* tasklet_ret) {
  uint64_t wait = video_trs_wait_ns(s, __func__, cur_tsc, target_tsc);
  if (!wait) return false;
  /* a wrong target leaves the tasklet idle */
  *tasklet_ret = video_trs_ret(
      s, s_port, -STI_RLTRS_TARGET_TSC_NOT_REACH,
      wait == UINT64_MAX ? MTL_TASKLET_ALL_DONE : video_trs_pending(impl, wait));
  return true;
}

static inline void video_trs_rl_set_idle(struct st_tx_video_session_impl* s,
                                         enum mtl_session_port s_port) {
  s->rl_state[s_port] = ST_TX_VIDEO_RL_STATE_IDLE;
  s->trs_target_tsc[s_port] = 0;
}

/* The state a port goes to once the warm-up window of packet 0 opens. Without a plan it
 * sends the warm-up pads and waits for the target. With one it pre-arms the shaper,
 * which then releases packet 0, unless the pre-arm starts over, or fails and it waits. */
static __rte_noinline enum st_tx_video_rl_state video_trs_rl_window_open(
    struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
    enum mtl_session_port s_port, bool* again) {
  *again = false;
  if (!s->rl_plan[s_port].armed) {
    video_trs_rl_warm_up(impl, s, s_port);
    return ST_TX_VIDEO_RL_STATE_WAIT_TARGET;
  }
  if (!video_trs_rl_pre_arm(impl, s, s_port, again))
    return *again ? ST_TX_VIDEO_RL_STATE_WAIT_WARMUP : ST_TX_VIDEO_RL_STATE_WAIT_TARGET;
  /* a packet 0 that goes with the tail keeps its target for the call that sends it */
  if (!s->trs_rl_tail[s_port]) s->trs_target_tsc[s_port] = 0;
  return ST_TX_VIDEO_RL_STATE_IDLE;
}

/* sends the pads the NIC refused ahead of packet 0 again, up to a burst of them */
static __rte_noinline int video_trs_rl_retry_pads(struct mtl_main_impl* impl,
                                                  struct st_tx_video_session_impl* s,
                                                  enum mtl_session_port s_port) {
  struct rte_mbuf* pads[ST_TX_VIDEO_RL_MAX_PADS_PER_BURST];
  unsigned int n = s->rl_plan[s_port].armed
                       ? RTE_MIN(s->trs_pad_inflight_num[s_port],
                                 (unsigned int)ST_TX_VIDEO_RL_MAX_PADS_PER_BURST)
                       : 1;
  dbg("%s(%d), inflight padding pkts %d\n", __func__, s->idx,
      s->trs_pad_inflight_num[s_port]);
  struct rte_mbuf* pad = s->trs_pad_inflight[s_port];
  for (unsigned int i = 0; i < n; i++) pads[i] = pad;
  unsigned int tx = video_trs_xmit_pads(impl, s, s_port, pads, n);
  s->trs_pad_inflight_num[s_port] -= tx;
  if (tx > 0) return video_trs_ret(s, s_port, 1, MTL_TASKLET_HAS_PENDING);
  return video_trs_ret(s, s_port, -STI_RLTRS_BURST_PAD_INFLIGHT_FAIL,
                       MTL_TASKLET_ALL_DONE);
}

/* writes the RL status of a step that sent, or fail, and returns the tasklet return */
static __rte_always_inline int video_trs_rl_status(struct st_tx_video_session_impl* s,
                                                   enum mtl_session_port s_port,
                                                   bool sent, int fail) {
  if (sent) return video_trs_ret(s, s_port, 1, MTL_TASKLET_HAS_PENDING);
  return video_trs_ret(s, s_port, fail, MTL_TASKLET_ALL_DONE);
}

/* sends the pkts of the frame before packet 0 the NIC refused, which go ahead of it */
static __rte_always_inline int video_trs_rl_inflight2_xmit(
    struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
    enum mtl_session_port s_port) {
  unsigned int tx = video_trs_rl_xmit(
      impl, s, s_port, &s->trs_inflight2[s_port][s->trs_inflight_idx2[s_port]],
      s->trs_inflight_num2[s_port]);
  s->trs_inflight_num2[s_port] -= tx;
  s->trs_inflight_idx2[s_port] += tx;
  return video_trs_rl_status(s, s_port, tx > 0, -STI_RLTRS_BURST_INFLIGHT2_FAIL);
}

/* Pads refused ahead of an unsent packet 0 count as queued. Once those the NIC took have
 * drained and the bucket refilled, they would launch it late by that wait: they are
 * dropped, and a pre-arm they ended starts over. This must run before a pre-arm can
 * refuse pads, so those never join NORMAL ones under one trs_pad_inflight. */
static __rte_always_inline void video_trs_rl_drop_late_pads(
    struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
    enum mtl_session_port s_port) {
  const struct st_tx_video_rl_plan* plan = &s->rl_plan[s_port];
  if (s->trs_pad_inflight_num[s_port] && plan->armed && s->trs_inflight_num[s_port] &&
      !st_tx_mbuf_get_idx(s->trs_inflight[s_port][s->trs_inflight_idx[s_port]]) &&
      mt_get_tsc(impl) - plan->bucket_ns >= s->trs_rl_pads_end[s_port]) {
    video_trs_rl_pads_drop(s, s_port);
    if (s->rl_state[s_port] == ST_TX_VIDEO_RL_STATE_IDLE) {
      s->port_user_stats.stat_trans_recalculate_warmup++;
      s->trs_target_tsc[s_port] =
          st_tx_mbuf_get_tsc(s->trs_inflight[s_port][s->trs_inflight_idx[s_port]]);
      s->rl_state[s_port] = ST_TX_VIDEO_RL_STATE_WAIT_WARMUP;
    }
  }
}

/* true at WAIT_WARMUP until the warm-up window of target_tsc opens, and when the pre-arm
 * the window starts (video_trs_rl_window_open(), which sends the pads) starts over */
static __rte_always_inline bool video_trs_rl_warm_up_wait(
    struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
    enum mtl_session_port s_port, uint64_t target_tsc, int* tasklet_ret) {
  uint64_t warmup_ns = st_tx_video_pacing_warmup_ns(&s->pacing);
  uint64_t warmup_tsc = target_tsc > warmup_ns ? target_tsc - warmup_ns : 0;
  uint64_t now = mt_get_tsc(impl);
  /* also as the window opens: a due batch goes ahead of the pre-arm's pads */
  video_trs_rl_reclaim(impl, s, s_port, now);
  if (video_trs_rl_target_wait(impl, s, s_port, now, warmup_tsc, tasklet_ret))
    return true;
  bool again;
  s->rl_state[s_port] = video_trs_rl_window_open(impl, s, s_port, &again);
  if (again) {
    video_trs_rl_reclaim_idle(impl, s, s_port);
    *tasklet_ret = MTL_TASKLET_HAS_PENDING;
    return true;
  }
  return false;
}

/* After packet 0 at target_tsc went, or the pkts after it: a target is kept only while
 * packet 0 heads the inflight pkts. */
static __rte_always_inline void video_trs_rl_inflight_sent(
    struct st_tx_video_session_impl* s, enum mtl_session_port s_port, uint64_t target_tsc,
    unsigned int tx) {
  if (tx && target_tsc) {
    uint64_t back = s->last_burst_succ_time_tsc[s_port];
    s->trs_target_tsc[s_port] = 0;
    s->trs_wire_tsc[s_port] =
        RTE_MAX(s->trs_wire_tsc[s_port],
                RTE_MAX(target_tsc, back) + st_tx_video_pacing_tx_trs(&s->pacing, tx));
  }
  s->trs_inflight_num[s_port] -= tx;
  s->trs_inflight_idx[s_port] += tx;
}

/* sends the inflight pkts, packet 0 at target_tsc with the last pads of its pre-arm when
 * it planned a tail, else alone */
static __rte_always_inline int video_trs_rl_inflight_xmit(
    struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
    enum mtl_session_port s_port, uint64_t target_tsc) {
  uint16_t pads_tx = 0;
  bool tail = s->trs_rl_tail[s_port];
  unsigned int tx;
  int tasklet_ret;

  if (tail) {
    tx = video_trs_rl_xmit_tail(impl, s, s_port, s->trs_target_tsc[s_port], &pads_tx);
    /* held to its target: report it as the hold, for a scheduler that sleeps */
    if (!tx && !pads_tx && s->rl_state[s_port] == ST_TX_VIDEO_RL_STATE_IDLE) {
      s->rl_state[s_port] = ST_TX_VIDEO_RL_STATE_WAIT_TARGET;
      if (video_trs_rl_target_wait(impl, s, s_port, mt_get_tsc(impl), target_tsc,
                                   &tasklet_ret))
        return tasklet_ret;
      /* the target passed since the tail's read: packet 0 goes now, alone */
      video_trs_rl_set_idle(s, s_port);
      tail = false;
    }
  }
  if (!tail) {
    struct rte_mbuf** inflight = &s->trs_inflight[s_port][s->trs_inflight_idx[s_port]];
    tx = s->bulk > ST_SESSION_MAX_BULK
             ? video_trs_rl_slices(impl, s, s_port, inflight, s->trs_inflight_num[s_port],
                                   &s->trs_inflight_new_slice[s_port])
             : video_trs_rl_xmit(impl, s, s_port, inflight, s->trs_inflight_num[s_port]);
  } else if (s->bulk > ST_SESSION_MAX_BULK) {
    /* the tail stops at a slice start only before a due slice, or none is due after */
    s->trs_inflight_new_slice[s_port] = tx && !(tx % ST_SESSION_MAX_BULK);
  }
  video_trs_rl_inflight_sent(s, s_port, target_tsc, tx);
  /* the NIC taking only pads ahead of packet 0 still counts as work */
  return video_trs_rl_status(s, s_port, tx > 0 || pads_tx > 0,
                             -STI_RLTRS_BURST_INFLIGHT_FAIL);
}

/* sends the frame before's pkts ahead of packet 0 first (refused ones to inflight2);
 * past its target packet 0 warms up at once */
static __rte_always_inline bool video_trs_rl_pkt0_wait(struct mtl_main_impl* impl,
                                                       struct st_tx_video_session_impl* s,
                                                       enum mtl_session_port s_port,
                                                       struct rte_mbuf** pkts, int pos,
                                                       unsigned int bulk,
                                                       int* tasklet_ret) {
  uint64_t cur_tsc = mt_get_tsc(impl);
  if (pos) video_trs_rl_send_bulk(impl, s, s_port, pkts, pos, true);
  uint64_t target_tsc = st_tx_mbuf_get_tsc(pkts[pos]);
#ifdef MTL_HAS_IPMX
  if (s->ipmx_sr)
    ipmx_sr_tx_frame_start(s->ipmx_sr, s_port, pkts[pos], cur_tsc >= target_tsc);
#endif
  dbg("%s(%d), first pkt, ts cur %" PRIu64 " target %" PRIu64 "\n", __func__, s->idx,
      cur_tsc, target_tsc);
  /* before its pads: this frame start may end the drop after a link up */
  video_trs_link_down(impl, s, s_port, pkts[pos]);
  s->trs_rl_pads_end[s_port] = 0;
  /* a partial pre-boundary burst left the frame before in inflight2: packet 0, overdue
   * or not, waits until those older pkts are retried */
  bool behind = s->trs_inflight_num2[s_port];
  uint64_t wait = behind ? 0 : video_trs_wait_ns(s, __func__, cur_tsc, target_tsc);
  if (likely(behind || (wait && wait != UINT64_MAX))) {
    int64_t delta = (int64_t)(target_tsc - cur_tsc);
    s->trs_target_tsc[s_port] = target_tsc;
    s->rl_state[s_port] = ST_TX_VIDEO_RL_STATE_WAIT_WARMUP;
    /* save it on inflight, its first slice pads none */
    video_trs_inflight_save(s, s_port, &pkts[pos], bulk - pos);
    s->trs_inflight_new_slice[s_port] = false;
    *tasklet_ret =
        video_trs_ret(s, s_port, -STI_RLTRS_1ST_PKT_TSC,
                      delta < (int64_t)mt_sch_schedule_ns(impl) ? MTL_TASKLET_HAS_PENDING
                                                                : MTL_TASKLET_ALL_DONE);
    return true;
  }
  if (!wait) {
    s->trs_target_tsc[s_port] = target_tsc;
    video_trs_rl_warm_up(impl, s, s_port);
    video_trs_rl_set_idle(s, s_port);
  }
  return false;
}

/* an RL port's empty ring: it reclaims only for a batch due when the transmitter call
 * began; the port's next NIC call takes one due since */
static __rte_always_inline int video_trs_rl_ring_idle(struct mtl_main_impl* impl,
                                                      struct st_tx_video_session_impl* s,
                                                      enum mtl_session_port s_port) {
  if (s->trs_reclaim_tsc[s_port] <= s->mgr->visit_tsc)
    video_trs_rl_reclaim_idle(impl, s, s_port);
  return video_trs_ret(s, s_port, -STI_RLTRS_DEQUEUE_FAIL, MTL_TASKLET_ALL_DONE);
}

/* the pkts of a bulk ahead of packet 0 or of the dummies that end a frame; writes the
 * index of the pkt it stops at, or of the last, to stop_idx */
static __rte_always_inline int video_trs_rl_valid_bulk(
    struct st_tx_video_session_impl* s, struct rte_mbuf* (*pkts)[ST_TX_VIDEO_MAX_BULK],
    unsigned int bulk, uint32_t* stop_idx) {
  int valid_bulk = bulk;
  uint32_t pkt_idx = 0;

  MTL_MAY_UNUSED(s);
  for (int i = 0; (unsigned int)i < bulk; i++) {
    pkt_idx = st_tx_mbuf_get_idx((*pkts)[i]);
    if ((pkt_idx == 0) || (pkt_idx == ST_TX_DUMMY_PKT_IDX)) {
      valid_bulk = i;
      break;
    }
  }
  dbg("%s(%d), pkt_idx %u valid_bulk %d\n", __func__, s->idx, pkt_idx, valid_bulk);
  *stop_idx = pkt_idx;
  return valid_bulk;
}

/* sends the n pkts of a frame's last bulk ahead of its dummies, and frees the dummies */
static __rte_always_inline int video_trs_rl_last_bulk(struct mtl_main_impl* impl,
                                                      struct st_tx_video_session_impl* s,
                                                      enum mtl_session_port s_port,
                                                      struct rte_mbuf** pkts, int n,
                                                      unsigned int bulk) {
  video_trs_rl_send_bulk(impl, s, s_port, pkts, n, false);
  video_trs_drop_dummy(s, &pkts[n], bulk - n);
  return video_trs_ret(s, s_port, -STI_RLTRS_BURST_HAS_DUMMY, MTL_TASKLET_HAS_PENDING);
}

/* one pass of an RL port's pacing (writes stat_trs_ret_code, > 0 when it sent): the
 * shaper paces the pkts, the pass holds packet 0 to its warm-up and its target */
static int video_trs_rl_pace(struct mtl_main_impl* impl,
                             struct st_tx_video_session_impl* s,
                             enum mtl_session_port s_port) {
  unsigned int bulk = s->bulk;
  struct rte_ring* ring = s->ring[s_port];
  int tasklet_ret;

  if (s->trs_inflight_num2[s_port] > 0)
    return video_trs_rl_inflight2_xmit(impl, s, s_port);
  video_trs_rl_drop_late_pads(impl, s, s_port);
  /* the target of the packet 0 the port holds, which the warm-up window may clear */
  uint64_t target_tsc = s->trs_target_tsc[s_port];
  if (s->rl_state[s_port] == ST_TX_VIDEO_RL_STATE_WAIT_WARMUP &&
      video_trs_rl_warm_up_wait(impl, s, s_port, target_tsc, &tasklet_ret))
    return tasklet_ret;
  if (unlikely(s->trs_pad_inflight_num[s_port] > 0))
    return video_trs_rl_retry_pads(impl, s, s_port);
  if (s->rl_state[s_port] == ST_TX_VIDEO_RL_STATE_WAIT_TARGET) {
    if (video_trs_rl_target_wait(impl, s, s_port, mt_get_tsc(impl), target_tsc,
                                 &tasklet_ret))
      return tasklet_ret;
    video_trs_rl_set_idle(s, s_port);
  }
  if (s->trs_inflight_num[s_port] > 0)
    return video_trs_rl_inflight_xmit(impl, s, s_port, target_tsc);
  /* zeroed for the static analyzer only, as the dequeue is all or nothing and no read
   * reaches bulk: a bulk of 1 or 4 zeroes only the first 4 entries */
  struct rte_mbuf* pkts[ST_TX_VIDEO_MAX_BULK];
  memset(pkts, 0, sizeof(struct rte_mbuf*) * ST_SESSION_MAX_BULK);
  if (bulk > ST_SESSION_MAX_BULK)
    memset(&pkts[ST_SESSION_MAX_BULK], 0,
           sizeof(struct rte_mbuf*) * (ST_TX_VIDEO_MAX_BULK - ST_SESSION_MAX_BULK));
  if (video_trs_ring_empty(ring, pkts, bulk))
    return video_trs_rl_ring_idle(impl, s, s_port);
  uint32_t stop_idx;
  int n = video_trs_rl_valid_bulk(s, &pkts, bulk, &stop_idx);
  if (unlikely(stop_idx == ST_TX_DUMMY_PKT_IDX))
    return video_trs_rl_last_bulk(impl, s, s_port, pkts, n, bulk);
  if (unlikely(!stop_idx) &&
      video_trs_rl_pkt0_wait(impl, s, s_port, pkts, n, bulk, &tasklet_ret))
    return tasklet_ret;
  /* past the pkts ahead of packet 0, which video_trs_rl_pkt0_wait() sent */
  int pos = ((unsigned int)n == bulk) ? 0 : n;
  video_trs_rl_send_bulk(impl, s, s_port, &pkts[pos], (int)(bulk - pos), false);
  return video_trs_ret(s, s_port, 1, MTL_TASKLET_HAS_PENDING);
}

/* paces an RL port in one or two passes (writes stat_trs_ret_code).
 * A second pass, when the first sent, gives the NIC two bulks on the critical path. */
static int video_trs_rl_burst(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s,
                              enum mtl_session_port s_port) {
  int pending = MTL_TASKLET_ALL_DONE;

  /* a pass that writes no status leaves 0 */
  video_trs_ret(s, s_port, 0, 0);
  pending += video_trs_rl_pace(impl, s, s_port);
  if (s->stat_trs_ret_code[s_port] > 0) {
    video_trs_ret(s, s_port, 0, 0);
    pending += video_trs_rl_pace(impl, s, s_port);
  }
  return pending;
}

/* sends pkts of a TSN port, and keeps the launch TSC of the last as the wire end before
 * the NIC owns it, so tv_link_up_drain_tsc() waits past its hardware launch time */
static inline uint16_t video_trs_tsn_xmit(struct mtl_main_impl* impl,
                                          struct st_tx_video_session_impl* s,
                                          enum mtl_session_port s_port,
                                          struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  uint64_t last_tsc = st_tx_mbuf_get_tsc(tx_pkts[nb_pkts - 1]);
  uint16_t tx = video_trs_xmit(impl, s, s_port, tx_pkts, nb_pkts);
  if (tx && likely(!s->tx_link[s_port].down && !s->trs_link_resume_tsc[s_port]) &&
      last_tsc > s->trs_wire_tsc[s_port])
    s->trs_wire_tsc[s_port] = last_tsc;
  return tx;
}

typedef uint16_t (*video_trs_xmit_fn)(struct mtl_main_impl* impl,
                                      struct st_tx_video_session_impl* s,
                                      enum mtl_session_port s_port,
                                      struct rte_mbuf** tx_pkts, uint16_t nb_pkts);

typedef uint64_t (*video_trs_clock_fn)(struct mtl_main_impl* impl);

typedef uint64_t (*video_trs_target_fn)(struct rte_mbuf* pkt);

static __rte_always_inline uint64_t video_trs_tsc_now(struct mtl_main_impl* impl) {
  return mt_get_tsc(impl);
}

static __rte_always_inline uint64_t video_trs_ptp_now(struct mtl_main_impl* impl) {
  return mt_get_ptp_time(impl, MTL_PORT_P);
}

/* true while the port holds its inflight pkts to a target ahead on its clock; a target
 * over a second ahead errs, and they go now */
static __rte_always_inline bool video_trs_target_wait(struct mtl_main_impl* impl,
                                                      struct st_tx_video_session_impl* s,
                                                      enum mtl_session_port s_port,
                                                      video_trs_clock_fn clock,
                                                      int* tasklet_ret) {
  uint64_t target = s->trs_target_tsc[s_port];
  if (!target) return false;
  uint64_t wait = video_trs_wait_ns(s, __func__, clock(impl), target);
  if (wait && wait != UINT64_MAX) {
    *tasklet_ret = video_trs_ret(s, s_port, -STI_TSCTRS_TARGET_TSC_NOT_REACH,
                                 video_trs_pending(impl, wait));
    return true;
  }
  s->trs_target_tsc[s_port] = 0;
  return false;
}

/* sends the inflight pkts the NIC refused before */
static __rte_always_inline int video_trs_inflight_xmit(struct mtl_main_impl* impl,
                                                       struct st_tx_video_session_impl* s,
                                                       enum mtl_session_port s_port,
                                                       video_trs_xmit_fn xmit) {
  uint16_t tx =
      xmit(impl, s, s_port, &s->trs_inflight[s_port][s->trs_inflight_idx[s_port]],
           s->trs_inflight_num[s_port]);
  s->trs_inflight_num[s_port] -= tx;
  s->trs_inflight_idx[s_port] += tx;
  if (tx > 0) return MTL_TASKLET_HAS_PENDING;
  return video_trs_ret(s, s_port, -STI_TSCTRS_BURST_INFLIGHT_FAIL, MTL_TASKLET_ALL_DONE);
}

/* the pkts of a bulk ahead of the dummies that fill up a frame's last bulk; frees the
 * dummies and writes HAS_DUMMY for them */
static __rte_always_inline unsigned int video_trs_valid_bulk(
    struct st_tx_video_session_impl* s, enum mtl_session_port s_port,
    struct rte_mbuf* (*pkts)[ST_SESSION_MAX_BULK], unsigned int bulk) {
  unsigned int n = bulk;
  uint32_t pkt_idx = 0;

  /* indexed as the caller's array, so the scan of at most ST_SESSION_MAX_BULK unrolls */
  for (unsigned int i = 0; i < bulk; i++) {
    pkt_idx = st_tx_mbuf_get_idx((*pkts)[i]);
    if (pkt_idx == ST_TX_DUMMY_PKT_IDX) {
      n = i;
      break;
    }
  }
  if (unlikely(pkt_idx == ST_TX_DUMMY_PKT_IDX)) {
    video_trs_drop_dummy(s, &(*pkts)[n], bulk - n);
    video_trs_ret(s, s_port, -STI_TSCTRS_BURST_HAS_DUMMY, 0);
  }
  return n;
}

static __rte_always_inline bool video_trs_starts_frame(struct rte_mbuf** pkts, int n) {
  return n > 0 && !st_tx_mbuf_get_idx(pkts[0]);
}

/* true when it holds the n pkts in inflight until target, the time of the first on the
 * clock that reads now; a target over a second ahead errs, and they go now */
static __rte_always_inline bool video_trs_hold(struct mtl_main_impl* impl,
                                               struct st_tx_video_session_impl* s,
                                               enum mtl_session_port s_port,
                                               struct rte_mbuf** pkts, int n,
                                               uint64_t now, uint64_t target,
                                               int* tasklet_ret) {
  uint64_t wait = video_trs_wait_ns(s, __func__, now, target);
  if (!wait || wait == UINT64_MAX) return false;
  s->trs_target_tsc[s_port] = target;
  video_trs_inflight_save(s, s_port, pkts, n);
  *tasklet_ret = video_trs_ret(s, s_port, -STI_TSCTRS_TARGET_TSC_NOT_REACH,
                               video_trs_pending(impl, wait));
  return true;
}

/* sends the n pkts, and keeps those the NIC refused in inflight */
static __rte_always_inline void video_trs_send(struct mtl_main_impl* impl,
                                               struct st_tx_video_session_impl* s,
                                               enum mtl_session_port s_port,
                                               struct rte_mbuf** pkts, int n,
                                               video_trs_xmit_fn xmit) {
  int tx = xmit(impl, s, s_port, pkts, n);
  if (tx < n) video_trs_inflight_save(s, s_port, &pkts[tx], n - tx);
}

/* writes the launch time of each pkt, its PTP time, into its TX descriptor fields */
static __rte_always_inline void video_trs_tsn_stamp(struct mtl_main_impl* impl,
                                                    struct st_tx_video_session_impl* s,
                                                    enum mtl_session_port s_port,
                                                    struct rte_mbuf** pkts, int n) {
  struct mt_interface* inf = mt_if(impl, mt_port_logic2phy(s->port_maps, s_port));

  for (int i = 0; i < n; i++) {
    uint64_t target_ptp = st_tx_mbuf_get_ptp(pkts[i]);
    pkts[i]->ol_flags |= inf->tx_launch_time_flag;
    *RTE_MBUF_DYNFIELD(pkts[i], inf->tx_dynfield_offset, uint64_t*) = target_ptp;
  }
}

/* hands a TSN bulk to the NIC, which holds each pkt to the launch time it stamps; the
 * last bulk of a frame ends the visit */
static __rte_always_inline int video_trs_launch(struct mtl_main_impl* impl,
                                                struct st_tx_video_session_impl* s,
                                                enum mtl_session_port s_port,
                                                struct rte_mbuf** pkts, int n,
                                                unsigned int bulk,
                                                video_trs_xmit_fn xmit) {
  if (n > 0) {
    video_trs_tsn_stamp(impl, s, s_port, pkts, n);
    video_trs_send(impl, s, s_port, pkts, n, xmit);
  }
  return (unsigned int)n < bulk ? MTL_TASKLET_ALL_DONE : MTL_TASKLET_HAS_PENDING;
}

/* the jobs of a port's visit that differ by pacing way */
struct video_trs_way_ops {
  /* the clock of the targets; NULL where the NIC holds each pkt (TSN) */
  video_trs_clock_fn clock;
  video_trs_target_fn target_of;
  video_trs_xmit_fn xmit;
  /* paces packet 0 only, a pkt at a time (BE) */
  bool pkt0_only;
};

/* one visit of a TSC, BE, PTP or TSN port (writes stat_trs_ret_code) */
static __rte_always_inline int video_trs_pace(struct mtl_main_impl* impl,
                                              struct st_tx_video_session_impl* s,
                                              enum mtl_session_port s_port,
                                              const struct video_trs_way_ops* way) {
  unsigned int bulk = way->pkt0_only ? 1 : s->bulk;
  /* its pkts[] and inflight retries take a bulk of 4 at most */
  RTE_ASSERT(bulk <= ST_SESSION_MAX_BULK);
  int tasklet_ret;

  if (way->clock && video_trs_target_wait(impl, s, s_port, way->clock, &tasklet_ret))
    return tasklet_ret;
  if (s->trs_inflight_num[s_port] > 0)
    return video_trs_inflight_xmit(impl, s, s_port, way->xmit);
  struct rte_mbuf* pkts[ST_SESSION_MAX_BULK] = {NULL};
  if (video_trs_ring_empty(s->ring[s_port], pkts, bulk))
    return video_trs_ret(s, s_port, -STI_TSCTRS_DEQUEUE_FAIL, MTL_TASKLET_ALL_DONE);
  int n = (int)video_trs_valid_bulk(s, s_port, &pkts, bulk);
  bool begins = video_trs_starts_frame(pkts, n);
  bool paced = way->clock && (!way->pkt0_only || begins);
  uint64_t now = paced ? way->clock(impl) : 0;
  /* "|| begins" changes no result, but without it GCC spills more in the BE burst */
  uint64_t target = paced || begins ? way->target_of(pkts[0]) : 0;
#ifdef MTL_HAS_IPMX
  /* TSN reads no clock to pace: its packet 0 is late on the PTP time it launches on */
  if (s->ipmx_sr && begins)
    ipmx_sr_tx_frame_start(s->ipmx_sr, s_port, pkts[0],
                           (paced ? now : video_trs_ptp_now(impl)) >= target);
#endif
  if (paced && video_trs_hold(impl, s, s_port, pkts, n, now, target, &tasklet_ret))
    return tasklet_ret;
  if (!way->clock) return video_trs_launch(impl, s, s_port, pkts, n, bulk, way->xmit);
  video_trs_send(impl, s, s_port, pkts, n, way->xmit);
  return MTL_TASKLET_HAS_PENDING;
}

static const struct video_trs_way_ops video_trs_tsc_ops = {
    .clock = video_trs_tsc_now,
    .target_of = st_tx_mbuf_get_tsc,
    .xmit = video_trs_xmit,
};

static const struct video_trs_way_ops video_trs_be_ops = {
    .clock = video_trs_tsc_now,
    .target_of = st_tx_mbuf_get_tsc,
    .xmit = video_trs_xmit,
    .pkt0_only = true,
};

static const struct video_trs_way_ops video_trs_ptp_ops = {
    .clock = video_trs_ptp_now,
    .target_of = st_tx_mbuf_get_ptp,
    .xmit = video_trs_xmit,
};

static const struct video_trs_way_ops video_trs_tsn_ops = {
    .target_of = st_tx_mbuf_get_ptp,
    .xmit = video_trs_tsn_xmit,
};

/* the level between the instance and the run function: it folds the constant table, so
 * the instance calls each job directly and inlines it early */
static __rte_always_inline int video_trs_tsc_pace(struct mtl_main_impl* impl,
                                                  struct st_tx_video_session_impl* s,
                                                  enum mtl_session_port s_port) {
  return video_trs_pace(impl, s, s_port, &video_trs_tsc_ops);
}

static __rte_always_inline int video_trs_be_pace(struct mtl_main_impl* impl,
                                                 struct st_tx_video_session_impl* s,
                                                 enum mtl_session_port s_port) {
  return video_trs_pace(impl, s, s_port, &video_trs_be_ops);
}

static __rte_always_inline int video_trs_ptp_pace(struct mtl_main_impl* impl,
                                                  struct st_tx_video_session_impl* s,
                                                  enum mtl_session_port s_port) {
  return video_trs_pace(impl, s, s_port, &video_trs_ptp_ops);
}

static __rte_always_inline int video_trs_tsn_pace(struct mtl_main_impl* impl,
                                                  struct st_tx_video_session_impl* s,
                                                  enum mtl_session_port s_port) {
  return video_trs_pace(impl, s, s_port, &video_trs_tsn_ops);
}

/* also TSC_NARROW */
static int video_trs_tsc_burst(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s,
                               enum mtl_session_port s_port) {
  return video_trs_tsc_pace(impl, s, s_port);
}

static int video_trs_be_burst(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s,
                              enum mtl_session_port s_port) {
  return video_trs_be_pace(impl, s, s_port);
}

static int video_trs_ptp_burst(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s,
                               enum mtl_session_port s_port) {
  return video_trs_ptp_pace(impl, s, s_port);
}

static int video_trs_tsn_burst(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s,
                               enum mtl_session_port s_port) {
  return video_trs_tsn_pace(impl, s, s_port);
}

/* The target of the packet 0 an RL port holds, or keeps while its pre-arm waits to start
 * over; 0 if none, or for st22, whose hold only its own visit releases. */
static inline uint64_t video_trs_rl_pkt0_tsc(const struct st_tx_video_session_impl* s,
                                             int s_port) {
  if (s->pacing_way[s_port] != ST21_TX_PACING_WAY_RL || video_trs_rl_plain(s)) return 0;
  /* trs_rl_pads_end is 0 from the dequeue of packet 0 to its first pad */
  if (s->rl_state[s_port] == ST_TX_VIDEO_RL_STATE_WAIT_WARMUP &&
      !s->trs_rl_pads_end[s_port])
    return 0;
  return s->trs_target_tsc[s_port];
}

static inline uint64_t video_trs_rl_pkt0_first(uint64_t a, uint64_t b) {
  return a && (!b || a < b) ? a : b;
}

/* Sends the packets 0 past their target, each port at most once a call. Runs before the
 * visit of session next_sidx, or after the last visit with mgr->max_idx. */
static int video_trs_rl_release(struct mtl_main_impl* impl,
                                struct st_video_transmitter_impl* trs, int next_sidx) {
  struct st_tx_video_sessions_mgr* mgr = trs->mgr;
  int pending = MTL_TASKLET_ALL_DONE;
  uint64_t now, next = 0, blocked_next = 0;
  bool blocked = false;

  /* the refused port may have gone in its session's visit, just before */
  if (next_sidx == trs->refused_sidx + 1) {
    trs->pkt0_tsc = video_trs_rl_pkt0_first(trs->pkt0_tsc, trs->blocked_tsc);
    trs->blocked_tsc = 0;
  }
  if (!trs->pkt0_tsc) return pending;
  now = mt_get_tsc(impl);
  if (now < trs->pkt0_tsc) return pending;
  for (int sidx = 0; sidx < mgr->max_idx; sidx++) {
    struct st_tx_video_session_impl* s = tx_video_session_dp_get(mgr, sidx);
    if (!s) {
      /* a held session keeps the scans' targets for the next call's first scan only */
      if (rte_spinlock_is_locked(&mgr->mutex[sidx]))
        trs->locked_tsc = video_trs_rl_pkt0_first(
            trs->locked_tsc, video_trs_rl_pkt0_first(trs->pkt0_tsc, trs->blocked_tsc));
      continue;
    }
    if (!s->active) continue;
    for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
      uint64_t target = video_trs_rl_pkt0_tsc(s, s_port);
      /* Nothing of the ports after a refused one goes ahead of its retry, in its
       * session's visit; a port the NIC never drains blocks them until hang detection
       * recovers it, within tx_hang_detect_time_thresh (1 s). */
      if (target && blocked)
        blocked_next = video_trs_rl_pkt0_first(blocked_next, target);
      else if (target > now)
        next = video_trs_rl_pkt0_first(next, target);
      else if (target && s->trs_released[s_port] != trs->visit && s->queue[s_port] &&
               !s->tx_queue_recovery_pending[s_port]) {
        s->trs_released[s_port] = trs->visit;
        pending += s->pacing_burst[s_port](impl, s, s_port);
        /* the scan's own sends may carry it past the targets of the ports after */
        now = mt_get_tsc(impl);
      }
      if (!blocked && video_trs_rl_refused(s, s_port)) {
        blocked = true;
        trs->refused_sidx = sidx;
      }
    }
    video_trs_rl_note_refused(mgr, sidx, s);
  }
  trs->pkt0_tsc = next;
  trs->blocked_tsc = blocked_next;
  return pending;
}

/* An RL port mid-frame whose last call sent pkts, with pkts or pads left to send (a
 * catch-up cannot top up one with none), and whose NIC TX queue holds less than the
 * scheduler may be away, mt_sch_schedule_ns(). */
static bool video_trs_rl_short(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s, int s_port) {
  if (s->tx_link[s_port].down || s->trs_link_resume_tsc[s_port]) return false;
  if (s->pacing_way[s_port] != ST21_TX_PACING_WAY_RL || s->stat_trs_ret_code[s_port] <= 0)
    return false;
  if (video_trs_rl_plain(s) || s->rl_state[s_port] != ST_TX_VIDEO_RL_STATE_IDLE ||
      s->trs_target_tsc[s_port])
    return false;
  if (!s->trs_inflight_num[s_port] && !s->trs_inflight_num2[s_port] &&
      !s->trs_pad_inflight_num[s_port] && rte_ring_empty(s->ring[s_port]))
    return false;
  return s->trs_wire_tsc[s_port] <
         s->last_burst_succ_time_tsc[s_port] + mt_sch_schedule_ns(impl);
}

/* Where a held st20 RL packet 0 of the port becomes near: two of its warm-up windows
 * before its target, as its window opens within one. */
static inline uint64_t video_trs_rl_near_tsc(const struct st_tx_video_session_impl* s,
                                             int s_port) {
  uint64_t target = s->trs_target_tsc[s_port];
  uint64_t window = st_tx_video_pacing_near_lead_ns(&s->pacing);
  return target > window ? target - window : 0;
}

/* Tops the short ports up a bulk each in turn, so none waits on another's whole
 * catch-up, until each holds mt_sch_schedule_ns(), its NIC or builder ring stops it, or
 * a sweep would start past near_tsc, which a packet 0 it dequeues lowers. */
static int video_trs_rl_catch_up(struct mtl_main_impl* impl,
                                 struct st_tx_video_sessions_mgr* mgr,
                                 uint64_t near_tsc) {
  int pending = MTL_TASKLET_ALL_DONE;
  bool more = true;

  while (more && mt_get_tsc(impl) <= near_tsc) {
    bool blocked = false;
    more = false;
    for (int sidx = 0; sidx < mgr->max_idx; sidx++) {
      struct st_tx_video_session_impl* s = tx_video_session_dp_get(mgr, sidx);
      if (!s || !s->active) continue;
      for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
        /* as in the release scans, skip the ports after a refused one */
        if (!blocked && s->queue[s_port] && !s->tx_queue_recovery_pending[s_port] &&
            video_trs_rl_short(impl, s, s_port)) {
          video_trs_ret(s, s_port, 0, 0);
          pending += video_trs_rl_pace(impl, s, s_port);
          if (s->stat_trs_ret_code[s_port] > 0) more = true;
          if (s->trs_target_tsc[s_port])
            near_tsc = RTE_MIN(near_tsc, video_trs_rl_near_tsc(s, s_port));
        }
        blocked |= video_trs_rl_refused(s, s_port);
      }
      video_trs_rl_note_refused(mgr, sidx, s);
    }
  }
  return pending;
}

/* runs the release scan before the visit of session next_sidx, unless none is held */
static __rte_always_inline int video_trs_rl_release_due(
    struct mtl_main_impl* impl, struct st_video_transmitter_impl* trs, int next_sidx) {
  /* a scan with no target held or blocked returns at once: skip the call */
  if (!trs->pkt0_tsc && !trs->blocked_tsc) return MTL_TASKLET_ALL_DONE;
  return video_trs_rl_release(impl, trs, next_sidx);
}

/* After the visit of an st20 RL port: whether it is short of pkts for a catch-up, and the
 * target of the packet 0 it holds for the release scans and near_tsc */
static __rte_always_inline void video_trs_rl_visited(
    struct mtl_main_impl* impl, struct st_video_transmitter_impl* trs,
    struct st_tx_video_session_impl* s, int s_port, bool* catch_up, uint64_t* near_tsc) {
  if (s->pacing_way[s_port] != ST21_TX_PACING_WAY_RL || video_trs_rl_plain(s)) return;
  *catch_up |= video_trs_rl_short(impl, s, s_port);
  uint64_t target = s->trs_target_tsc[s_port];
  if (!target) return;
  if (s->trs_released[s_port] != trs->visit)
    trs->pkt0_tsc =
        video_trs_rl_pkt0_first(trs->pkt0_tsc, video_trs_rl_pkt0_tsc(s, s_port));
  *near_tsc = RTE_MIN(*near_tsc, video_trs_rl_near_tsc(s, s_port));
}

/* runs the pacing burst of each port of s, or recovers a port's TX queue; a recovery
 * that stops the session ends its visit */
static __rte_always_inline int video_trs_session_visit(
    struct mtl_main_impl* impl, struct st_video_transmitter_impl* trs,
    struct st_tx_video_session_impl* s, bool* catch_up, uint64_t* near_tsc) {
  int pending = MTL_TASKLET_ALL_DONE;

  for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
    if (!s->queue[s_port]) continue;
    if (s->tx_queue_recovery_pending[s_port]) {
      s->tx_queue_recovery_pending[s_port] = false;
      tv_queue_fatal_error(impl, s, s_port);
      if (!s->active) break;
      continue;
    }
    pending += s->pacing_burst[s_port](impl, s, s_port);
    video_trs_rl_visited(impl, trs, s, s_port, catch_up, near_tsc);
  }
  return pending;
}

static int video_trs_tasklet_start(void* priv) {
  struct st_video_transmitter_impl* trs = priv;
  int idx = trs->idx;

  info("%s(%d), succ\n", __func__, idx);
  return 0;
}

static int video_trs_tasklet_stop(void* priv) {
  struct st_video_transmitter_impl* trs = priv;
  int idx = trs->idx;

  info("%s(%d), succ\n", __func__, idx);
  return 0;
}

/* the transmitter tasklet: the release scans, each session's visit, the catch-up */
static int video_trs_tasklet_handler(void* priv) {
  struct st_video_transmitter_impl* trs = priv;
  struct mtl_main_impl* impl = trs->parent;
  struct st_tx_video_sessions_mgr* mgr = trs->mgr;
  int pending = MTL_TASKLET_ALL_DONE;
  bool catch_up = false;
  /* a visited st20 RL packet 0 dequeued is due within two of its warm-up windows from
   * then: its window opens within one, and its visits must not wait for a catch-up */
  uint64_t near_tsc = UINT64_MAX;

  trs->visit++;
  mgr->visit_tsc = mt_get_tsc(impl);
  trs->pkt0_tsc = video_trs_rl_pkt0_first(trs->pkt0_tsc, trs->locked_tsc);
  trs->locked_tsc = 0;
  for (int sidx = 0; sidx < mgr->max_idx; sidx++) {
    pending += video_trs_rl_release_due(impl, trs, sidx);
    struct st_tx_video_session_impl* s = tx_video_session_dp_get(mgr, sidx);
    if (!s || !s->active) continue;
    pending += video_trs_session_visit(impl, trs, s, &catch_up, &near_tsc);
    video_trs_rl_note_refused(mgr, sidx, s);
  }
  pending += video_trs_rl_release_due(impl, trs, mgr->max_idx);
  if (catch_up) pending += video_trs_rl_catch_up(impl, mgr, near_tsc);
  /* the scans publish the slot of each session they reach, as the visits do */
  tx_video_session_dp_done(mgr);

  return pending;
}

int st_video_trs_select_pacing_burst(struct st_tx_video_session_impl* s,
                                     enum mtl_session_port port) {
  int idx = s->idx;

  switch (s->pacing_way[port]) {
    case ST21_TX_PACING_WAY_RL:
      s->pacing_burst[port] = video_trs_rl_burst;
      break;
    case ST21_TX_PACING_WAY_TSN:
      s->pacing_burst[port] = video_trs_tsn_burst;
      break;
    case ST21_TX_PACING_WAY_TSC:
    case ST21_TX_PACING_WAY_TSC_NARROW:
      s->pacing_burst[port] = video_trs_tsc_burst;
      break;
    case ST21_TX_PACING_WAY_BE:
      s->pacing_burst[port] = video_trs_be_burst;
      break;
    case ST21_TX_PACING_WAY_PTP:
      s->pacing_burst[port] = video_trs_ptp_burst;
      break;
    default:
      err("%s(%d), unknow pacing %d\n", __func__, idx, s->pacing_way[port]);
      return -EIO;
  }
  return 0;
}

int st_video_transmitter_init(struct mtl_main_impl* impl, struct mtl_sch_impl* sch,
                              struct st_tx_video_sessions_mgr* mgr,
                              struct st_video_transmitter_impl* trs) {
  int idx = sch->idx;
  struct mtl_tasklet_ops ops;

  trs->parent = impl;
  trs->idx = idx;
  trs->mgr = mgr;
  /* a scheduler started again keeps no target or call count of its last run */
  trs->pkt0_tsc = 0;
  trs->blocked_tsc = 0;
  trs->locked_tsc = 0;
  trs->refused_sidx = 0;
  trs->visit = 0;

  memset(&ops, 0x0, sizeof(ops));
  ops.priv = trs;
  ops.name = "video_transmitter";
  ops.start = video_trs_tasklet_start;
  ops.stop = video_trs_tasklet_stop;
  ops.handler = video_trs_tasklet_handler;

  trs->tasklet = mtl_sch_register_tasklet(sch, &ops);
  if (!trs->tasklet) {
    err("%s(%d), mtl_sch_register_tasklet fail\n", __func__, idx);
    return -EIO;
  }

  info("%s(%d), succ\n", __func__, idx);
  return 0;
}

int st_video_transmitter_uinit(struct st_video_transmitter_impl* trs) {
  int idx = trs->idx;

  if (trs->tasklet) {
    mtl_sch_unregister_tasklet(trs->tasklet);
    trs->tasklet = NULL;
  }

  info("%s(%d), succ\n", __func__, idx);
  return 0;
}
