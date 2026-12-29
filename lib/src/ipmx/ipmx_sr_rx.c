/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "ipmx_sr_rx.h"

#include "../datapath/mt_queue.h"
#include "../mt_cni.h"
#include "../mt_log.h"
#include "../st2110/st_rx_video_session.h"
#include "ipmx_rtcp.h"

static void ipmx_sr_rx_port_reset(struct ipmx_sr_rx* sr, struct ipmx_sr_rx_port* p) {
  p->media_seen = sr->ops_ssrc != 0;
  p->media_ssrc = sr->ops_ssrc;
  p->version_seen = false;
  rte_seqcount_write_begin(&p->seq);
  memset(&p->info, 0, sizeof(p->info));
  rte_seqcount_write_end(&p->seq);
}

int ipmx_sr_rx_init(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  struct ipmx_sr_rx* sr;

  if (!(s->ops.flags & ST20_RX_FLAG_IPMX)) return 0;
  if (s->ops.flags & ST20_RX_FLAG_DATA_PATH_ONLY) {
    info("%s(%d), no sender report queue as data path only\n", __func__, s->idx);
    return 0;
  }
  sr = mt_rte_zmalloc_socket(sizeof(*sr), s->socket_id);
  if (!sr) {
    err("%s(%d), malloc fail\n", __func__, s->idx);
    return -ENOMEM;
  }
  sr->impl = impl;
  sr->ops_ssrc = s->ops.ssrc;
  /* TR-10-11 section 12 */
  sr->video_mib = (s->st22_ops_flags & ST22_RX_FLAG_IPMX) ? IPMX_MEDIA_INFO_CBR_VIDEO
                                                          : IPMX_MEDIA_INFO_VIDEO;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) rte_seqcount_init(&sr->port[i].seq);
  s->ipmx_sr = sr;
  return 0;
}

void ipmx_sr_rx_uinit(struct st_rx_video_session_impl* s) {
  if (!s->ipmx_sr) return;
  mt_rte_free(s->ipmx_sr);
  s->ipmx_sr = NULL;
}

int ipmx_sr_rx_queue_get(struct st_rx_video_session_impl* s, enum mtl_session_port s_port,
                         enum mtl_port port, const struct mt_rxq_flow* media_flow) {
  struct ipmx_sr_rx* sr = s->ipmx_sr;
  struct ipmx_sr_rx_port* p = &sr->port[s_port];
  struct mt_rxq_flow flow = *media_flow;

  flow.dst_port++;
  flow.flags &= ~MT_RXQ_FLOW_F_HDR_SPLIT;
  flow.hdr_split_mbuf_cb_priv = NULL;
#ifdef ST_HAS_DPDK_HDR_SPLIT
  flow.hdr_split_mbuf_cb = NULL;
#endif
  flow.bytes_per_sec = 0;
  /* a ring of the CNI queue, not one more NIC queue; a CNI thread busy-polls once a
   * ring exists, so only with the CNI tasklet or a media flow already on CNI */
  if (mt_has_cni(sr->impl, port) && mt_get_cni(sr->impl)->lcore_tasklet)
    flow.flags |= MT_RXQ_FLOW_F_FORCE_CNI;

  ipmx_sr_rx_port_reset(sr, p);
  p->port = port;
  p->rxq = mt_rxq_get(sr->impl, port, &flow);
  if (!p->rxq) {
    err("%s(%d,%d), rxq get fail for udp %u\n", __func__, s->idx, s_port, flow.dst_port);
    return -EIO;
  }
  info("%s(%d,%d), sender report udp %u\n", __func__, s->idx, s_port, flow.dst_port);
  return 0;
}

void ipmx_sr_rx_queue_put(struct st_rx_video_session_impl* s) {
  struct ipmx_sr_rx* sr = s->ipmx_sr;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    if (!sr->port[i].rxq) continue;
    mt_rxq_put(sr->port[i].rxq);
    sr->port[i].rxq = NULL;
  }
}

/* the RTCP payload of one frame: as tv_visit_rtcp(), the bytes both the UDP header
 * declares and the mbuf holds, after an IPv4 header without options */
static int ipmx_sr_rx_parse_pkt(struct rte_mbuf* pkt, uint16_t video_mib,
                                struct ipmx_rx_sr_info* rep) {
  const struct mt_udp_hdr* hdr = rte_pktmbuf_mtod(pkt, const struct mt_udp_hdr*);
  uint16_t data_len = rte_pktmbuf_data_len(pkt);
  uint16_t dgram_len;

  if (data_len < sizeof(*hdr)) return -EINVAL;
  if ((hdr->ipv4.version_ihl & RTE_IPV4_HDR_IHL_MASK) != RTE_IPV4_MIN_IHL) return -EINVAL;
  dgram_len = ntohs(hdr->udp.dgram_len);
  if (dgram_len < sizeof(hdr->udp)) return -EINVAL;
  return ipmx_rtcp_parse(
      (const uint8_t*)&hdr[1],
      RTE_MIN((size_t)(data_len - sizeof(*hdr)), (size_t)(dgram_len - sizeof(hdr->udp))),
      video_mib, rep);
}

static void ipmx_sr_rx_count(struct ipmx_sr_rx_port* p, uint64_t* counter) {
  rte_seqcount_write_begin(&p->seq);
  (*counter)++;
  rte_seqcount_write_end(&p->seq);
}

/* makes rep the last report of p: its own content, the counters carried on */
static void ipmx_sr_rx_keep(struct ipmx_sr_rx_port* p, struct ipmx_rx_sr_info* rep) {
  struct ipmx_rx_sr_info* last = &p->info;

  rep->version_changes = last->version_changes;
  if (rep->has_info) {
    rep->version_changes += p->version_seen && rep->stream.version != p->version;
    p->version_seen = true;
    p->version = rep->stream.version;
  }
  rep->received = last->received + 1;
  rep->malformed = last->malformed;
  rep->no_info_block = last->no_info_block + (!rep->has_info && !rep->info_malformed);
  rep->info_malformed += last->info_malformed;
  rep->ssrc_mismatch = last->ssrc_mismatch;
  rep->unknown_mib += last->unknown_mib;
  rte_seqcount_write_begin(&p->seq);
  *last = *rep;
  rte_seqcount_write_end(&p->seq);
}

static void ipmx_sr_rx_pkt(struct ipmx_sr_rx* sr, struct ipmx_sr_rx_port* p,
                           struct rte_mbuf* pkt) {
  struct ipmx_rx_sr_info rep;
  int ret = ipmx_sr_rx_parse_pkt(pkt, sr->video_mib, &rep);

  if (ret == -ENOENT) return; /* RTCP, but no Sender Report */
  if (ret < 0) {
    ipmx_sr_rx_count(p, &p->info.malformed);
    return;
  }
  if (p->media_seen && rep.ssrc != p->media_ssrc) {
    ipmx_sr_rx_count(p, &p->info.ssrc_mismatch);
    return;
  }
  rep.arrival_hw = mt_mbuf_has_hw_time_stamp(sr->impl, pkt, p->port);
  rep.arrival_ns = rep.arrival_hw ? mt_mbuf_time_stamp(sr->impl, pkt, p->port)
                                  : mt_get_ptp_time(sr->impl, p->port);
  ipmx_sr_rx_keep(p, &rep);
}

int ipmx_sr_rx_poll(struct st_rx_video_session_impl* s, enum mtl_session_port s_port) {
  struct ipmx_sr_rx_port* p = &s->ipmx_sr->port[s_port];
  struct rte_mbuf* pkts[IPMX_SR_RX_BURST];
  uint16_t n;

  if (!p->rxq) return 0;
  n = mt_rxq_burst(p->rxq, pkts, IPMX_SR_RX_BURST);
  for (uint16_t i = 0; i < n; i++) ipmx_sr_rx_pkt(s->ipmx_sr, p, pkts[i]);
  rte_pktmbuf_free_bulk(pkts, n);
  return n;
}

int ipmx_sr_rx_get_info(struct st_rx_video_session_impl* s, enum mtl_session_port port,
                        struct ipmx_rx_sr_info* info) {
  struct ipmx_sr_rx_port* p;
  uint32_t sn;

  if (!(s->ops.flags & ST20_RX_FLAG_IPMX)) {
    dbg("%s(%d), IPMX not enabled\n", __func__, s->idx);
    return -ENOTSUP;
  }
  if (!info || port >= s->ops.num_port) {
    err("%s(%d), invalid port %d or info %p\n", __func__, s->idx, port, info);
    return -EINVAL;
  }
  if (!s->ipmx_sr) {
    err("%s(%d), no sender report as data path only\n", __func__, s->idx);
    return -ENOTSUP;
  }

  p = &s->ipmx_sr->port[port];
  do {
    sn = rte_seqcount_read_begin(&p->seq);
    mt_memcpy(info, &p->info, sizeof(*info));
  } while (rte_seqcount_read_retry(&p->seq, sn));
  return info->received ? 0 : -EBUSY;
}

void ipmx_sr_rx_stat_log(struct st_rx_video_session_impl* s, int m_idx) {
  for (int i = 0; i < s->ops.num_port; i++) {
    const struct ipmx_rx_sr_info* info = &s->ipmx_sr->port[i].info;

    notice("RX_VIDEO_SESSION(%d,%d): IPMX SR %c total received %" PRIu64
           " malformed %" PRIu64 " info malformed %" PRIu64 " no info block %" PRIu64
           " ssrc mismatch %" PRIu64 " unknown mib %" PRIu64 " version changes %" PRIu64
           "\n",
           m_idx, s->idx, i == MTL_SESSION_PORT_P ? 'P' : 'R', info->received,
           info->malformed, info->info_malformed, info->no_info_block,
           info->ssrc_mismatch, info->unknown_mib, info->version_changes);
  }
}
