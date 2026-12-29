/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _IPMX_SR_H_
#define _IPMX_SR_H_

#include <stdbool.h>
#include <stdint.h>

#include "../mt_main.h"
#include "ipmx_desc.h"
#include "ipmx_rtcp.h"

#ifdef __cplusplus
extern "C" {
#endif

struct ipmx_sr_stat {
  uint64_t sent;
  /* packet 0 was already due when dequeued; st22 sets it on every frame, its builder
   * releases packet 0 at its target */
  uint64_t late;
  uint64_t alloc_fail;
  uint64_t
      burst_fail;   /* refused attempts, each retried ahead of packet 0, not lost SRs */
  uint64_t dropped; /* freed as their packet 0 never went out: recovery, link down */
};

/* One ST 2022-7 leg's SR, to that leg's destination on that leg's queue */
struct ipmx_sr_leg {
  enum mtl_port port;
  /* the media header template, read per SR so destination updates carry over */
  const struct st_rfc4175_video_hdr* media_hdr;
  bool ipv4_cksum_offload;
  struct rte_mempool* pool;
  char cname[IPMX_RTCP_CNAME_MAX];
  /* the session's port counters, the SR packet and octet counts at its send */
  const struct st_tx_port_stats* stats;
  uint32_t pending_rtp_ts; /* of s->ipmx_sr_pending[], matched against packet 0's */
  struct ipmx_sr_stat stat;
};

/* The TR-10-1 section 8.8.2 Sender Report of one video TX session, a leg per port */
struct ipmx_sr_tx {
  struct ipmx_desc desc; /* what the reports say about the stream */
  uint32_t sampling_rate;
  /* transmitter only: which leg refreshes desc, once a frame */
  uint32_t frame_rtp_ts;
  uint8_t legs_unsent; /* a bit per leg that has not sent the desc of this frame yet */
  uint8_t num_port;
  struct ipmx_sr_leg leg[MTL_SESSION_PORT_MAX];
};

/* the per-leg stats of one session dump */
struct ipmx_sr_stats {
  uint8_t num_port;
  struct ipmx_sr_stat leg[MTL_SESSION_PORT_MAX];
};

struct st_tx_video_session_impl;
/** Create s->ipmx_sr for every port, after the header templates and the st22 boxes. */
int ipmx_sr_tx_init(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s);
/** Free s->ipmx_sr; only after the session queues are flushed, they hold its mbufs. */
void ipmx_sr_tx_uinit(struct st_tx_video_session_impl* s);
/**
 * Build the s_port SR + SDES CNAME compound of the frame pkt0 starts; late is true when
 * pkt0 is already due. Tasklet safe, nothing without s->ipmx_sr.
 */
void ipmx_sr_tx_frame_start(struct st_tx_video_session_impl* s,
                            enum mtl_session_port s_port, struct rte_mbuf* pkt0,
                            bool late);
/** The rest of ipmx_sr_tx_pending_get(), with an SR pending. */
struct rte_mbuf* ipmx_sr_tx_pending_prepare(struct st_tx_video_session_impl* s,
                                            enum mtl_session_port s_port,
                                            struct rte_mbuf** pkts, uint16_t nb_pkts);
/**
 * The SR to burst right ahead of pkts: with the launch time of their first and the leg's
 * packet and octet counts as of now. NULL, as for most bursts, when no SR waits or pkts
 * do not start its frame.
 */
static inline struct rte_mbuf* ipmx_sr_tx_pending_get(struct st_tx_video_session_impl* s,
                                                      enum mtl_session_port s_port,
                                                      struct rte_mbuf** pkts,
                                                      uint16_t nb_pkts) {
  if (!s->ipmx_sr_pending[s_port]) return NULL;
  return ipmx_sr_tx_pending_prepare(s, s_port, pkts, nb_pkts);
}
/**
 * Tell whether the queue took the SR of ipmx_sr_tx_pending_get(). If not, the SR stays
 * pending and packet 0 must wait, to be retried behind it.
 */
void ipmx_sr_tx_pending_done(struct st_tx_video_session_impl* s,
                             enum mtl_session_port s_port, bool sent);
/**
 * The shaper time the pending SR takes ahead of packet 0, by an armed RL pad plan. An
 * unarmed warm-up counts whole trs pads and packet 0 waits in software for its target,
 * so there packet 0 leaves up to one SR shaper time late.
 */
static inline uint64_t ipmx_sr_tx_rl_lead_ns(const struct st_tx_video_session_impl* s,
                                             enum mtl_session_port s_port,
                                             const struct st_tx_video_rl_plan* plan) {
  const struct rte_mbuf* pending = s->ipmx_sr_pending[s_port];

  if (!pending || !plan->pad_size) return 0;
  return (uint64_t)(plan->pad_ns * pending->pkt_len / plan->pad_size);
}
/** -ENOTSUP without s->ipmx_sr; never blocks the transmitter. */
int ipmx_sr_tx_set_block_version(struct st_tx_video_session_impl* s, uint8_t version);
/** -ENOTSUP without s->ipmx_sr, -EINVAL on a malformed ts_refclk; NULL drops the
 * override. */
int ipmx_sr_tx_set_ts_refclk(struct st_tx_video_session_impl* s, const char* ts_refclk);
/** -ENOTSUP without s->ipmx_sr, -EINVAL on NULL info. */
int ipmx_sr_tx_get_info(struct st_tx_video_session_impl* s, struct ipmx_tx_info* info);
/** See ipmx_st20_tx_get_sdp(). */
int ipmx_sr_tx_get_sdp(struct st_tx_video_session_impl* s, char* buf, size_t len);
/** Copy and reset the per-leg stats under tx_video_session_get_timeout(), which waits out
 * the transmitter; it skips a locked session (tx_video_session_dp_get()). */
void ipmx_sr_stat_take(struct ipmx_sr_tx* sr, struct ipmx_sr_stats* stats);
void ipmx_sr_stat_log(const struct ipmx_sr_stats* stats, int m_idx, int idx);

#ifdef __cplusplus
}
#endif

#endif
