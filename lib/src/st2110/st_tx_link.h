/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _ST_LIB_TX_LINK_HEAD_H_
#define _ST_LIB_TX_LINK_HEAD_H_

#include "../datapath/mt_queue.h"
#include "../dev/mt_dev.h"
#include "../mt_log.h"
#include "st_header.h"

/* Follows the link flag of port into link; true when it changed. While down the
 * transmitter drops its pkts at their time. What the NIC ring holds, at most nb_tx_desc
 * pkts, leaves late when the link is back, or never on an E610: no runtime TX queue stop
 * is safe. */
static inline bool st_tx_link_changed(struct mtl_main_impl* impl, enum mtl_port port,
                                      struct st_tx_link* link, const char* tag, int idx,
                                      int s_port) {
  bool down = mt_dev_link_down(impl, port);

  if (likely(down == link->down)) return false;
  uint64_t now = mt_get_tsc(impl);
  if (down)
    warn("%s(%d,%d), link down, TX drops the pkts until the link is up\n", tag, idx,
         s_port);
  else
    notice("%s(%d,%d), link up, TX resumes after %" PRIu64 " ms\n", tag, idx, s_port,
           (now - link->tsc) / NS_PER_MS);
  link->down = down;
  link->tsc = now;
  return true;
}

static inline void st_tx_link_drop(struct st_tx_link* link, struct rte_mbuf* pkt) {
  rte_pktmbuf_free(pkt);
  link->stat_drop++;
}

/* Sends an audio or ancillary pkt at its time, or drops it while the port has no link, so
 * the other leg and the pacing go on. 0 when the NIC ring is full: try it again. */
static inline uint16_t st_tx_link_burst(struct mtl_main_impl* impl, enum mtl_port port,
                                        struct mt_txq_entry* queue,
                                        struct st_tx_link* link, struct rte_mbuf* pkt,
                                        const char* tag, int idx, int s_port) {
  if (unlikely(st_tx_link_changed(impl, port, link, tag, idx, s_port)))
    link->succ_tsc = link->tsc;
  if (unlikely(link->down)) {
    st_tx_link_drop(link, pkt);
    return 1;
  }
  uint16_t tx = mt_txq_burst(queue, &pkt, 1);
  if (tx) link->succ_tsc = mt_get_tsc(impl);
  return tx;
}

/* Counts a built audio or ancillary pkt on its leg. With no link it is not sent, nor is
 * its frame on that leg; frame: NULL at RTP level. */
static inline void st_tx_link_count_pkt(struct mtl_main_impl* impl, enum mtl_port port,
                                        struct st_tx_port_stats* stats,
                                        struct st_frame_trans* frame, int s_port,
                                        const struct rte_mbuf* pkt) {
  stats->build++;
  if (unlikely(mt_dev_link_down(impl, port))) {
    if (frame) frame->tx_unsent |= 1 << s_port;
    return;
  }
  stats->packets++;
  stats->bytes += pkt->pkt_len;
}

static inline void st_tx_link_stat(struct st_tx_link* link, const char* tag, int idx,
                                   int port) {
  if (!link->stat_drop) return;
  notice("%s(%d,%d): pkts link down drop %d\n", tag, idx, port, link->stat_drop);
  link->stat_drop = 0;
}

/* what notify_frame_done tells: a frame that a leg sent whole was sent */
static inline enum st_frame_status st_tx_frame_status(const struct st_frame_trans* frame,
                                                      int num_port) {
  uint8_t legs = (1 << num_port) - 1;

  return (frame->tx_unsent & legs) == legs ? ST_FRAME_STATUS_DROPPED
                                           : ST_FRAME_STATUS_COMPLETE;
}

/* counts the frame on each leg that sent it whole */
static inline void st_tx_frame_count(const struct st_frame_trans* frame,
                                     struct st_tx_port_stats* port, int num_port) {
  for (int i = 0; i < num_port; i++)
    if (!(frame->tx_unsent & (1 << i))) port[i].frames++;
}

#endif
