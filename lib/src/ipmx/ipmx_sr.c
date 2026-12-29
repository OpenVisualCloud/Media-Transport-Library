/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "ipmx_sr.h"

#include "../mt_log.h"
#include "../mt_util.h"
#include "../st2110/st_tx_pkt.h"
#include "../st2110/st_tx_video_session.h"
#include "ipmx_rtcp.h"

#define IPMX_SR_POOL_DATA_SIZE (320)
#define IPMX_RTP_HDR_LEN (12)

/* The first ns of the rtp_ts tick nearest anchor_ns, so that both floor and round of it
 * convert back to rtp_ts. From pkt0 alone: its frame may be reused by now. */
static uint64_t ipmx_sr_rtp_tai(uint64_t anchor_ns, uint32_t rtp_ts, uint32_t rate) {
  uint64_t near = st10_media_clk_to_tai(anchor_ns, rtp_ts, rate);
  uint64_t tick = ((__uint128_t)near * rate + NS_PER_S / 2) / NS_PER_S;

  return ((__uint128_t)tick * NS_PER_S + rate - 1) / rate;
}

static inline uint32_t ipmx_sr_pkt_rtp_ts(struct rte_mbuf* pkt) {
  return ntohl(rte_pktmbuf_mtod(pkt, struct st_rfc4175_video_hdr*)->rtp.base.tmstamp);
}

/* the packet of report: the headers of the leg's video, to the UDP port after it */
static struct rte_mbuf* ipmx_sr_tx_pkt(const struct ipmx_sr_leg* leg,
                                       const struct ipmx_rtcp_report* report) {
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(leg->pool);
  struct mt_udp_hdr* hdr;

  if (!pkt) return NULL;

  hdr = rte_pktmbuf_mtod(pkt, struct mt_udp_hdr*);
  mt_memcpy(hdr, leg->media_hdr, sizeof(*hdr));
  hdr->udp.dst_port = htons(ntohs(hdr->udp.dst_port) + 1);
  mt_mbuf_init_ipv4(pkt);
  pkt->data_len = sizeof(*hdr) + ipmx_rtcp_build(report, (uint8_t*)&hdr[1]);
  pkt->pkt_len = pkt->data_len;
  st_tx_finish_udp_hdr(pkt, &hdr->ipv4, &hdr->udp, leg->ipv4_cksum_offload);
  return pkt;
}

/* frees the SR of a frame whose packet 0 never left */
static void ipmx_sr_drop_pending(struct st_tx_video_session_impl* s,
                                 enum mtl_session_port s_port) {
  if (!s->ipmx_sr_pending[s_port]) return;
  rte_pktmbuf_free(s->ipmx_sr_pending[s_port]);
  s->ipmx_sr_pending[s_port] = NULL;
  s->ipmx_sr->leg[s_port].stat.dropped++;
}

/* Whether s_port is the first leg to start this frame, so both legs send one description
 * in it. A leg that already sent the current one starts a new frame even on a repeated
 * timestamp. */
static bool ipmx_sr_first_leg(struct ipmx_sr_tx* sr, enum mtl_session_port s_port,
                              uint32_t rtp_ts) {
  const uint8_t leg = 1 << s_port;
  bool first = !(sr->legs_unsent & leg) || (int32_t)(rtp_ts - sr->frame_rtp_ts) > 0;

  if (first) {
    sr->legs_unsent = UINT8_MAX;
    sr->frame_rtp_ts = rtp_ts;
  }
  sr->legs_unsent &= ~leg;
  return first;
}

/* builds the SR that goes out ahead of pkt0 */
static void ipmx_sr_build_pending(struct st_tx_video_session_impl* s,
                                  enum mtl_session_port s_port, struct rte_mbuf* pkt0) {
  struct ipmx_sr_tx* sr = s->ipmx_sr;
  struct ipmx_sr_leg* leg = &sr->leg[s_port];
  uint32_t rtp_ts = ipmx_sr_pkt_rtp_ts(pkt0);
  const struct ipmx_rtcp_report report = {
      .ssrc = ntohl(leg->media_hdr->rtp.base.ssrc),
      .tai_ns = ipmx_sr_rtp_tai(st_tx_mbuf_get_ptp(pkt0), rtp_ts, sr->sampling_rate),
      .rtp_ts = rtp_ts,
      .info_block = sr->desc.info_block,
      .info_block_len = sr->desc.info_block_len,
      .cname = leg->cname,
  };
  struct rte_mbuf* pkt = ipmx_sr_tx_pkt(leg, &report);

  if (!pkt) {
    leg->stat.alloc_fail++;
    return;
  }
  leg->pending_rtp_ts = rtp_ts;
  s->ipmx_sr_pending[s_port] = pkt;
  sr->desc.sent = true;
}

void ipmx_sr_tx_frame_start(struct st_tx_video_session_impl* s,
                            enum mtl_session_port s_port, struct rte_mbuf* pkt0,
                            bool late) {
  struct ipmx_sr_tx* sr = s->ipmx_sr;

  if (!sr) return;
  sr->leg[s_port].stat.late += late;
  ipmx_sr_drop_pending(s, s_port);
  if (ipmx_sr_first_leg(sr, s_port, ipmx_sr_pkt_rtp_ts(pkt0)))
    ipmx_desc_refresh(&sr->desc);
  ipmx_sr_build_pending(s, s_port, pkt0);
}

/* whether pkts start the frame that the pending SR of leg is for */
static bool ipmx_sr_is_ahead_of(const struct ipmx_sr_leg* leg, struct rte_mbuf** pkts,
                                uint16_t nb_pkts) {
  return nb_pkts && !st_tx_mbuf_get_idx(pkts[0]) &&
         ipmx_sr_pkt_rtp_ts(pkts[0]) == leg->pending_rtp_ts;
}

/* RFC 3550 section 6.4.1: the packets and RTP payload octets that leg sent until now */
static void ipmx_sr_put_counts(const struct ipmx_sr_leg* leg, struct rte_mbuf* sr_pkt) {
  uint64_t pkts = leg->stats->packets;
  uint64_t hdr_octets = pkts * (sizeof(struct mt_udp_hdr) + IPMX_RTP_HDR_LEN);

  ipmx_rtcp_put_counts(
      rte_pktmbuf_mtod_offset(sr_pkt, uint8_t*, sizeof(struct mt_udp_hdr)),
      (uint32_t)pkts, (uint32_t)(leg->stats->bytes - hdr_octets));
}

/* TSN: the NIC launches the SR at the time of pkt0 */
static void ipmx_sr_put_launch_time(const struct mt_interface* inf,
                                    struct rte_mbuf* sr_pkt, struct rte_mbuf* pkt0) {
  if (!(pkt0->ol_flags & inf->tx_launch_time_flag)) return;
  sr_pkt->ol_flags |= inf->tx_launch_time_flag;
  *RTE_MBUF_DYNFIELD(sr_pkt, inf->tx_dynfield_offset, uint64_t*) =
      *RTE_MBUF_DYNFIELD(pkt0, inf->tx_dynfield_offset, uint64_t*);
}

struct rte_mbuf* ipmx_sr_tx_pending_prepare(struct st_tx_video_session_impl* s,
                                            enum mtl_session_port s_port,
                                            struct rte_mbuf** pkts, uint16_t nb_pkts) {
  const struct ipmx_sr_leg* leg = &s->ipmx_sr->leg[s_port];
  struct rte_mbuf* sr_pkt = s->ipmx_sr_pending[s_port];

  if (!ipmx_sr_is_ahead_of(leg, pkts, nb_pkts)) return NULL;
  /* only now: a previous-frame tail retried after the build is in the counts */
  ipmx_sr_put_counts(leg, sr_pkt);
  ipmx_sr_put_launch_time(mt_if(s->impl, leg->port), sr_pkt, pkts[0]);
  return sr_pkt;
}

void ipmx_sr_tx_pending_done(struct st_tx_video_session_impl* s,
                             enum mtl_session_port s_port, bool sent) {
  struct ipmx_sr_stat* stat = &s->ipmx_sr->leg[s_port].stat;

  if (!sent) {
    stat->burst_fail++;
    return;
  }
  s->ipmx_sr_pending[s_port] = NULL;
  stat->sent++;
}

/* one SR a frame: the frames the TX ring can hold, the pending one and slack; an st22
 * frame can shrink to one packet and its SR */
static unsigned int ipmx_sr_pool_n(struct mtl_main_impl* impl,
                                   struct st_tx_video_session_impl* s,
                                   enum mtl_session_port s_port) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  int desc_per_frame = s->st22_info ? 2 : RTE_MAX(s->st20_total_pkts, 1);

  return mt_if_nb_tx_desc(impl, port) / desc_per_frame + 4;
}

static int ipmx_sr_leg_init(struct mtl_main_impl* impl,
                            struct st_tx_video_session_impl* s, struct ipmx_sr_leg* leg,
                            enum mtl_session_port s_port) {
  const uint8_t* sip = (const uint8_t*)&s->s_hdr[s_port].ipv4.src_addr;
  char pool_name[32];

  leg->port = mt_port_logic2phy(s->port_maps, s_port);
  snprintf(pool_name, sizeof(pool_name), "%sM%dS%d_SR%d_%d", ST_TX_VIDEO_PREFIX,
           s->mgr->idx, s->idx, s_port, s->recovery_idx);
  leg->pool =
      mt_mempool_create(impl, leg->port, pool_name, ipmx_sr_pool_n(impl, s, s_port), 0, 0,
                        IPMX_SR_POOL_DATA_SIZE);
  if (!leg->pool) return -ENOMEM;
  leg->media_hdr = &s->s_hdr[s_port];
  leg->stats = &s->port_user_stats.common.port[s_port];
  leg->ipv4_cksum_offload = s->eth_ipv4_cksum_offload[s_port];
  /* TR-10-9 section 8 asks for a CNAME, RFC 3550 section 6.5.1 allows the numeric host */
  snprintf(leg->cname, sizeof(leg->cname), "%u.%u.%u.%u", sip[0], sip[1], sip[2], sip[3]);
  info("%s(%d,%d), cname %s\n", __func__, s->idx, s_port, leg->cname);
  return 0;
}

int ipmx_sr_tx_init(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, MTL_SESSION_PORT_P);
  struct ipmx_sr_tx* sr;
  int ret;

  RTE_BUILD_BUG_ON(sizeof(struct mt_udp_hdr) + IPMX_RTCP_MAX_LEN >
                   IPMX_SR_POOL_DATA_SIZE);
  sr = mt_rte_zmalloc_socket(sizeof(*sr), mt_socket_id(impl, port));
  if (!sr) return -ENOMEM;
  sr->sampling_rate = s->fps_tm.sampling_clock_rate;
  sr->num_port = s->ops.num_port;
  s->ipmx_sr = sr;
  ret = ipmx_desc_init(&sr->desc, impl, s);
  for (int i = 0; ret >= 0 && i < s->ops.num_port; i++)
    ret = ipmx_sr_leg_init(impl, s, &sr->leg[i], i);
  if (ret < 0) {
    ipmx_sr_tx_uinit(s);
    return ret;
  }

  info("%s(%d), %s\n", __func__, s->idx, sr->desc.info.ts_refclk);
  return 0;
}

void ipmx_sr_tx_uinit(struct st_tx_video_session_impl* s) {
  struct ipmx_sr_tx* sr = s->ipmx_sr;

  if (!sr) return;
  for (int i = MTL_SESSION_PORT_MAX - 1; i >= 0; i--) {
    rte_pktmbuf_free(s->ipmx_sr_pending[i]);
    s->ipmx_sr_pending[i] = NULL;
    if (sr->leg[i].pool) mt_mempool_free(sr->leg[i].pool);
  }
  mt_rte_free(sr);
  s->ipmx_sr = NULL;
}

/* the calls of the application, each logs that IPMX is off by its name */
static bool ipmx_sr_tx_on(const struct st_tx_video_session_impl* s, const char* call) {
  if (s->ipmx_sr) return true;
  err("%s(%d), IPMX not enabled\n", call, s->idx);
  return false;
}

int ipmx_sr_tx_set_block_version(struct st_tx_video_session_impl* s, uint8_t version) {
  if (!ipmx_sr_tx_on(s, __func__)) return -EIO;
  ipmx_desc_set_version(&s->ipmx_sr->desc, version);
  return 0;
}

int ipmx_sr_tx_set_ts_refclk(struct st_tx_video_session_impl* s, const char* ts_refclk) {
  if (!ipmx_sr_tx_on(s, __func__)) return -EIO;
  if (ipmx_desc_set_app_clock(&s->ipmx_sr->desc, ts_refclk) < 0) {
    err("%s(%d), invalid ts-refclk\n", __func__, s->idx);
    return -EINVAL;
  }
  info("%s(%d), ts-refclk %s\n", __func__, s->idx, ts_refclk ? ts_refclk : "automatic");
  return 0;
}

int ipmx_sr_tx_get_info(struct st_tx_video_session_impl* s,
                        struct ipmx_video_info* info) {
  if (!ipmx_sr_tx_on(s, __func__)) return -EIO;
  if (!info) {
    err("%s(%d), NULL info\n", __func__, s->idx);
    return -EINVAL;
  }
  ipmx_desc_get_info(&s->ipmx_sr->desc, info);
  return 0;
}

int ipmx_sr_tx_get_sdp(struct st_tx_video_session_impl* s, char* buf, size_t len) {
  struct st_tx_video_sessions_mgr* mgr;
  struct ipmx_sdp_media m;
  uint64_t version;
  int idx, ret;

  if (!ipmx_sr_tx_on(s, __func__)) return -EIO;
  if (!buf || !len) {
    err("%s(%d), NULL buf or zero len\n", __func__, s->idx);
    return -EINVAL;
  }

  /* media and version under one lock, so a later version never has older content */
  ret = st_tx_video_session_api_lock(s, &mgr, &idx);
  if (ret < 0) return ret;
  version = ipmx_desc_sdp_media(&s->ipmx_sr->desc, s, &m);
  tx_video_session_put(mgr, idx);

  return ipmx_sdp_build(&m, s->ipmx_sr->desc.sdp_sess_id, version, buf, len);
}

void ipmx_sr_stat_take(struct ipmx_sr_tx* sr, struct ipmx_sr_stats* stats) {
  stats->num_port = sr->num_port;
  for (int i = 0; i < sr->num_port; i++) {
    stats->leg[i] = sr->leg[i].stat;
    memset(&sr->leg[i].stat, 0, sizeof(sr->leg[i].stat));
  }
}

void ipmx_sr_stat_log(const struct ipmx_sr_stats* stats, int m_idx, int idx) {
  for (int i = 0; i < stats->num_port; i++) {
    const struct ipmx_sr_stat* stat = &stats->leg[i];

    notice("TX_VIDEO_SESSION(%d,%d): IPMX SR %c sent %" PRIu64 " late %" PRIu64
           " alloc fail %" PRIu64 " burst fail %" PRIu64 " dropped %" PRIu64 "\n",
           m_idx, idx, i == MTL_SESSION_PORT_P ? 'P' : 'R', stat->sent, stat->late,
           stat->alloc_fail, stat->burst_fail, stat->dropped);
  }
}
