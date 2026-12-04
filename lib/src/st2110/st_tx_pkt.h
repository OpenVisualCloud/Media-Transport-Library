/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _ST_LIB_TX_PKT_HEAD_H_
#define _ST_LIB_TX_PKT_HEAD_H_

#include <rte_ip.h>
#include <rte_mbuf.h>

#include "../mt_util.h"
#include "st_header.h"

/*
 * Steps of building a TX pkt that do not depend on the media format. Copy and finish fit
 * every session's header template (eth/ip/udp first); attach and share are the steps of
 * chain (zero-copy) builders, used by video today.
 */

/* the eth, ip and udp headers of tmpl, a header template that starts with mt_udp_hdr */
static __rte_always_inline void st_tx_copy_udp_hdr(struct mt_udp_hdr* hdr,
                                                   const struct mt_udp_hdr* tmpl) {
  mt_memcpy(&hdr->eth, &tmpl->eth, sizeof(hdr->eth));
  mt_memcpy(&hdr->ipv4, &tmpl->ipv4, sizeof(hdr->ipv4));
  mt_memcpy(&hdr->udp, &tmpl->udp, sizeof(hdr->udp));
}

/* the ip and udp lengths from the finished pkt, and the ip checksum without offload */
static __rte_always_inline void st_tx_finish_udp_hdr(struct rte_mbuf* pkt,
                                                     struct rte_ipv4_hdr* ipv4,
                                                     struct rte_udp_hdr* udp,
                                                     bool cksum_offload) {
  udp->dgram_len = htons(pkt->pkt_len - pkt->l2_len - pkt->l3_len);
  ipv4->total_length = htons(pkt->pkt_len - pkt->l2_len);
  if (!cksum_offload) ipv4->hdr_checksum = rte_ipv4_cksum(ipv4);
}

/* each attach holds a reference on the frame's shared info */
static __rte_always_inline void st_tx_attach_frame(struct rte_mbuf* pkt_chain,
                                                   struct st_frame_trans* frame_info,
                                                   uint32_t offset, rte_iova_t iova,
                                                   uint16_t len) {
  rte_pktmbuf_attach_extbuf(pkt_chain, frame_info->addr + offset, iova, len,
                            frame_info->sh_cur);
  rte_mbuf_ext_refcnt_update(frame_info->sh_cur, 1);
}

/* the R pkt of a chained P pkt: its own headers, the P pkt's payload segment */
static __rte_always_inline void st_tx_share_chain(struct rte_mbuf* pkt_r,
                                                  const struct rte_mbuf* pkt_base,
                                                  struct rte_ipv4_hdr* ipv4,
                                                  struct rte_udp_hdr* udp,
                                                  bool cksum_offload) {
  pkt_r->data_len = pkt_base->data_len;
  pkt_r->pkt_len = pkt_base->pkt_len;
  pkt_r->l2_len = pkt_base->l2_len;
  pkt_r->l3_len = pkt_base->l3_len;
  pkt_r->ol_flags = pkt_base->ol_flags;
  pkt_r->nb_segs = 2;
  struct rte_mbuf* pkt_chain = pkt_base->next;
  pkt_r->next = pkt_chain;
  rte_mbuf_refcnt_update(pkt_chain, 1);
  st_tx_finish_udp_hdr(pkt_r, ipv4, udp, cksum_offload);
}

#endif
