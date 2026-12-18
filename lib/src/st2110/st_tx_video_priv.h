/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_LIB_TX_VIDEO_PRIV_HEAD_H_
#define _ST_LIB_TX_VIDEO_PRIV_HEAD_H_

#include <math.h>

#include "../datapath/mt_queue.h"
#include "../dev/mt_dev.h"
#include "../mt_handle_guard.h"
#include "../mt_log.h"
#include "../mt_rtcp.h"
#include "../mt_stat.h"
#include "../mt_util.h"
#include "st_err.h"
#include "st_fmt.h"
#include "st_tx_link.h"
#include "st_tx_pkt.h"
#include "st_tx_video_session.h"
#include "st_video_transmitter.h"

static inline bool tv_is_st22(const struct st_tx_video_session_impl* s) {
  return s->s_type == MT_ST22_HANDLE_TX_VIDEO;
}

/* an st22 session in frame mode; st22 at RTP level has no st22_info */
static inline bool tv_is_st22_frame(const struct st_tx_video_session_impl* s) {
  return s->st22_info != NULL;
}

static inline bool tv_is_rtp(const struct st_tx_video_session_impl* s) {
  return s->ops.type == ST20_TYPE_RTP_LEVEL;
}

static inline uint64_t tv_tai_from_frame_count(const struct st_tx_video_session_impl* s,
                                               uint64_t frame_count) {
  return st_epoch_to_tai(frame_count, s->fps_tm.mul, s->fps_tm.den);
}

static inline uint64_t tv_transmission_start_time(
    const struct st_tx_video_session_impl* s, uint64_t frame_count) {
  const struct st_tx_video_pacing* pacing = &s->pacing;
  long double start_time = (long double)tv_tai_from_frame_count(s, frame_count) +
                           pacing->tr_offset - (pacing->vrx * pacing->trs);
  if (start_time <= 0) return 0;
  if (start_time >= UINT64_MAX) return UINT64_MAX;
  return start_time;
}

static inline uint64_t tv_rl_bps(const struct st_tx_video_session_impl* s) {
  double reactive = 1.0;
  if (s->ops.interlaced && s->ops.height <= 576) {
    reactive = (s->ops.height == 480) ? 487.0 / 525.0 : 576.0 / 625.0;
  }
  return (uint64_t)(s->st20_pkt_size * s->st20_total_pkts * 1.0 * s->fps_tm.mul /
                    s->fps_tm.den / reactive);
}

/* a BPM or GPM pkt carries a second row header when it crosses a line end, unless it
 * holds the rest of the frame */
static inline bool tv_pkt_has_extra_hdr(const struct st_tx_video_session_impl* s,
                                        uint32_t offset) {
  uint32_t end = offset + s->st20_pkt_len;
  return (end > (offset / s->st20_bytes_in_line + 1) * s->st20_bytes_in_line) &&
         (end < s->st20_frame_size);
}

/* the bytes/s programmed on a queue with its own txq, 0 without */
static inline uint64_t tv_queue_bps(struct mt_txq_entry* queue) {
  return queue && queue->txq ? queue->txq->bps : 0;
}

/* tv_pacing_sync() snaps the start time to the RTP tick unless USER_TIMESTAMP,
 * RTP_TIMESTAMP_EPOCH or rtp_timestamp_delta_us decouple the RTP timestamp from it */
static inline bool tv_start_snaps(const struct st_tx_video_session_impl* s) {
  return !(s->ops.flags &
           (ST20_TX_FLAG_USER_TIMESTAMP | ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH)) &&
         !s->ops.rtp_timestamp_delta_us;
}

/* the tightest VRX budget of the RL ports that judge one, 0 for none */
static inline int64_t tv_vrx_budget_ns(const struct st_tx_video_session_impl* s) {
  int64_t budget_ns = 0;

  for (int i = 0; i < s->ops.num_port; i++) {
    int64_t b = s->rl_plan[i].vrx_budget_ns;
    if (s->pacing_way[i] == ST21_TX_PACING_WAY_RL && b && (!budget_ns || b < budget_ns))
      budget_ns = b;
  }
  return budget_ns;
}

/* a frame time from build to send, one more for the next to push this one out */
static inline uint64_t tv_reclaim_hang_ns(const struct st_tx_video_session_impl* s) {
  return RTE_MAX(s->tx_hang_detect_time_thresh, (uint64_t)(2 * s->pacing.frame_time));
}

static inline uint32_t tv_rtp_pkt_tmstamp(const struct st_tx_video_session_impl* s,
                                          const struct rte_mbuf* pkt) {
  size_t off = s->tx_no_chain ? sizeof(struct mt_udp_hdr) : 0;
  return rte_pktmbuf_mtod_offset(pkt, const struct st_rfc3550_rtp_hdr*, off)->tmstamp;
}

/* st_tx_video_build.c */
MT_PRIVATE void tv_frame_retired_free_cb(void* addr, void* opaque);
MT_PRIVATE void tv_frames_put(struct st_frame_trans* frame_info, const char* caller);
MT_PRIVATE void tv_frame_free_cb(void* addr, void* opaque);
MT_PRIVATE void tv_select_build_burst(struct st_tx_video_session_impl* s);
MT_PRIVATE int tvs_tasklet_handler(void* priv);

/* st_tx_video_session.c */
MT_PRIVATE int tv_mempool_unpark(struct st_tx_video_session_impl* s, uint64_t min_ns,
                                 struct rte_mempool** idle);
MT_PRIVATE int tv_attach(struct mtl_main_impl* impl, struct st_tx_video_sessions_mgr* mgr,
                         struct st_tx_video_session_impl* s, struct st20_tx_ops* ops,
                         enum mt_handle_type s_type, struct st22_tx_ops* st22_frame_ops);
MT_PRIVATE int tv_detach(struct st_tx_video_sessions_mgr* mgr,
                         struct st_tx_video_session_impl* s);
/* the mutes of a call, before its lookups and again as it applies, so a call that fails
 * still mutes; returns the ports to flush, which it marks in tx_flushing, holds the
 * frames in flight, and on a direct chain pins the frame each started */
MT_PRIVATE uint8_t tv_update_mute(struct st_tx_video_session_impl* s,
                                  struct st_tx_dest_info* dst);
/* on a tasklet once no mute flush runs: drops the holds of tv_update_mute(), so the
 * frames go back to the app there (notify_frame_done) */
MT_PRIVATE void tv_mute_put_frames(struct st_tx_video_session_impl* s);
/* the flush of the NIC ring of each port in flush, without the session lock; returns
 * those it emptied */
MT_PRIVATE uint8_t tv_mute_flush(struct st_tx_video_session_impl* s, uint8_t flush);
/* under the session lock after tv_mute_flush(): the tasklets may use the queues again;
 * an emptied ring drops the pins of its port, one that keeps its pkts takes a link
 * resync */
MT_PRIVATE void tv_mute_flushed(struct st_tx_video_session_impl* s, uint8_t flush,
                                uint8_t emptied);
/* the eth header of each port a call changes, so a call that fails changes no
 * destination; without the session lock, as ARP may wait arp_timeout_s for a unicast
 * destination */
MT_PRIVATE int tv_dst_eth(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                          struct st_tx_dest_info* dst, struct rte_ether_hdr* eth);
/* the destinations of a call, with the eth headers tv_dst_eth() found; returns the ports
 * to flush, as tv_update_mute() */
MT_PRIVATE uint8_t tv_update_dst(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s,
                                 struct st_tx_dest_info* dst,
                                 const struct rte_ether_hdr* eth);
MT_PRIVATE void tv_link_drain(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s);
MT_PRIVATE void tv_link_resync(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s);

/* st_tx_video_pacing.c */
MT_PRIVATE int tv_init_trim_pads(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s, int i,
                                 enum mtl_port port, struct rte_mempool* pool);
MT_PRIVATE void tv_uinit_trim_pads(struct st_tx_video_session_impl* s, int i);
MT_PRIVATE unsigned int tv_bulk(struct mtl_main_impl* impl,
                                struct st_tx_video_session_impl* s);
MT_PRIVATE int tv_init_pacing(struct mtl_main_impl* impl,
                              struct st_tx_video_session_impl* s);
MT_PRIVATE int tv_select_pacing_bursts(struct st_tx_video_session_impl* s);
MT_PRIVATE int tv_reset_pacing_epoch(struct mtl_main_impl* impl,
                                     struct st_tx_video_session_impl* s);

/* st_tx_video_stats.c */
MT_PRIVATE void tv_behind_err(int m_idx, uint64_t round_ns, long double round_ns_max,
                              int64_t lead_ns, uint64_t epoch_drop);
MT_PRIVATE void tv_stat_final(struct st_tx_video_sessions_mgr* mgr,
                              struct st_tx_video_session_impl* s);
MT_PRIVATE int tv_sessions_stat(void* priv);

#endif
