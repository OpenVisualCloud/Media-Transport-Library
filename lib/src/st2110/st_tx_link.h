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
  link->refused_tsc = 0; /* a queue of a port with no link is not hung */
  /* an interface made again needs a new socket */
  link->renew = !down && mt_pmd_is_kernel_based(impl, port);
  return true;
}

static inline void st_tx_link_drop(struct st_tx_link* link, struct rte_mbuf* pkt) {
  rte_pktmbuf_free(pkt);
  link->stat_drop++;
}

enum st_tx_link_burst_ret {
  ST_TX_LINK_KEEP = 0, /* the NIC ring is full: try the pkt again */
  ST_TX_LINK_DONE,     /* sent, or dropped with no link or queue */
  ST_TX_LINK_BACK,     /* sent, on a queue that was hung */
  ST_TX_LINK_HANG,     /* dropped, and the caller renews the queue */
};

/* The queue of the leg takes no pkts. True to tell of it: once until it takes some, and
 * once a second when it refuses pkts now and then. */
static inline bool st_tx_link_hung(struct st_tx_link* link, uint64_t now) {
  link->hung = true;
  if (link->told || (link->hang_id && now - link->told_tsc < NS_PER_S)) return false;
  link->told = true;
  link->told_tsc = now;
  link->hang_id++;
  return true;
}

static inline void st_tx_link_taken(struct st_tx_link* link) {
  link->refused_tsc = 0;
  link->renew = false;
  if (unlikely(link->unproven)) link->unproven--;
}

/* After a refused burst: true once the queue refused each one for thresh ns, and again
 * each thresh ns, or when an attach asks for a new queue. */
static inline bool st_tx_link_hang_due(struct mtl_main_impl* impl,
                                       struct st_tx_link* link, uint64_t thresh) {
  if (link->hung && link->renew) return true;
  uint64_t now = mt_get_tsc(impl);
  if (!link->refused_tsc) {
    link->refused_tsc = now;
    return false;
  }
  return now - link->refused_tsc > thresh;
}

/* Sends an audio or ancillary pkt at its time, or drops it while the port has no link or
 * its queue is hung, so the other leg and the pacing go on. Each pkt tries a hung queue:
 * it may come back, as after a long pause of the switch. */
static inline enum st_tx_link_burst_ret st_tx_link_burst(
    struct mtl_main_impl* impl, enum mtl_port port, struct mt_txq_entry* queue,
    struct st_tx_link* link, struct rte_mbuf* pkt, uint64_t thresh, const char* tag,
    int idx, int s_port) {
  st_tx_link_changed(impl, port, link, tag, idx, s_port);
  if (unlikely(link->down)) {
    st_tx_link_drop(link, pkt);
    return ST_TX_LINK_DONE;
  }
  if (likely(mt_txq_burst(queue, &pkt, 1))) {
    st_tx_link_taken(link);
    if (likely(!link->hung)) return ST_TX_LINK_DONE;
    link->hung = false;
    if (link->told)
      notice("%s(%d,%d), the TX queue takes pkts again\n", tag, idx, s_port);
    link->told = false;
    return ST_TX_LINK_BACK;
  }
  bool due = st_tx_link_hang_due(impl, link, thresh);
  if (queue->refused && !link->told) due = true; /* no full queue: no use to wait */
  if (!due && !link->hung) return ST_TX_LINK_KEEP;
  link->lasts = link->hung;
  st_tx_link_drop(link, pkt);
  return due ? ST_TX_LINK_HANG : ST_TX_LINK_DONE;
}

/* Marks the nb hung queues, so that no session gets them again, and gets as many new
 * ones. Without so many free the marks go: a hung queue may come back. */
static inline bool st_tx_link_replace_queue(struct mtl_main_impl* impl,
                                            enum mtl_port port,
                                            struct mt_txq_entry** queue, int nb,
                                            struct mt_txq_flow* flow,
                                            struct mt_txq_entry** fresh) {
  int got = 0;

  /* before the get: it gives no queue marked so, a shared one neither */
  for (int j = 0; j < nb; j++) mt_txq_fatal_error(queue[j]);
  while (got < nb && (fresh[got] = mt_txq_get(impl, port, flow))) got++;
  if (got == nb) return true;
  while (got) mt_txq_put(fresh[--got]);
  for (int j = 0; j < nb; j++) mt_txq_fatal_clear(queue[j]);
  return false;
}

/* Swaps the nb queues of a leg, one of them hung, for new ones: true when done. Else the
 * leg keeps them and is hung until they take a pkt. A new queue that hangs before it
 * completed anything shows that the port stands, so it is not swapped: that would use up
 * the queues of the port. */
static inline bool st_tx_link_renew_queue(struct mtl_main_impl* impl, enum mtl_port port,
                                          struct st_tx_link* link,
                                          struct mt_txq_entry** queue, int nb,
                                          struct mt_txq_flow* flow, const char* tag,
                                          int idx, int s_port) {
  struct mt_txq_entry* fresh[ST30_TX_RL_QUEUES_USED] = {NULL};
  /* a new socket to the same kernel port helps nothing */
  bool try_new = link->renew ||
                 (!link->hung && !link->unproven && !mt_pmd_is_kernel_based(impl, port));
  uint64_t now = mt_get_tsc(impl);

  if (st_tx_link_hung(link, now))
    err("%s(%d,%d), TX queue %u hung, no pkt taken for %" PRIu64 " ms, error %d\n", tag,
        idx, s_port, mt_txq_queue_id(queue[0]), (now - link->refused_tsc) / NS_PER_MS,
        queue[0]->refused);
  link->renew = false;
  link->refused_tsc = now;
  if (!try_new) return false;

  if (!st_tx_link_replace_queue(impl, port, queue, nb, flow, fresh)) {
    err("%s(%d,%d), no new TX queue, pkts are dropped until the old one takes some\n",
        tag, idx, s_port);
    return false;
  }
  for (int j = 0; j < nb; j++) {
    mt_txq_done_cleanup(queue[j]); /* before the pools go */
    mt_txq_put(queue[j]);
    queue[j] = fresh[j];
    info("%s(%d,%d), new queue_id %u\n", tag, idx, s_port, mt_txq_queue_id(queue[j]));
  }
  link->hung = false;
  link->told = false;
  link->refused_tsc = 0;
  link->unproven = mt_if_nb_tx_desc(impl, port) + 1;
  return true;
}

/* Gives back the nb queues of a leg that is freed. Hung ones that do not drain are not
 * given out again while others are free. */
static inline void st_tx_link_put_queue(struct mtl_main_impl* impl, enum mtl_port port,
                                        const struct st_tx_link* link,
                                        struct mt_txq_entry** queue, int nb) {
  struct mt_txq_entry* fresh[ST30_TX_RL_QUEUES_USED] = {NULL};
  struct rte_mbuf* pad = mt_get_pad(impl, port);
  struct mt_txq_flow flow;
  bool stuck = false, all = true; /* a create that failed may leave a queue out */

  memset(&flow, 0, sizeof(flow));
  for (int j = 0; j < nb; j++) {
    if (!queue[j])
      all = false;
    else if (pad && mt_txq_flush(queue[j], pad) < 0)
      stuck = true;
  }
  /* other sessions send on a shared TX queue */
  if (stuck && all && link->hung && !mt_user_shared_txq(impl, port) &&
      st_tx_link_replace_queue(impl, port, queue, nb, &flow, fresh))
    for (int j = 0; j < nb; j++) mt_txq_put(fresh[j]);
  for (int j = 0; j < nb; j++) {
    if (queue[j]) mt_txq_put(queue[j]);
    queue[j] = NULL;
  }
}

/* Counts a built audio or ancillary pkt on its leg. With no link or a hung queue it is
 * not sent,
 * nor is its frame on that leg; frame: NULL at RTP level. */
static inline void st_tx_link_count_pkt(struct mtl_main_impl* impl, enum mtl_port port,
                                        const struct st_tx_link* link,
                                        struct st_tx_port_stats* stats,
                                        struct st_frame_trans* frame, int s_port,
                                        const struct rte_mbuf* pkt) {
  stats->build++;
  if (unlikely(link->hung || mt_dev_link_down(impl, port))) {
    if (frame) frame->tx_unsent |= 1 << s_port;
    return;
  }
  stats->packets++;
  stats->bytes += pkt->pkt_len;
}

static inline void st_tx_link_stat(struct st_tx_link* link, const char* tag, int idx,
                                   int port) {
  if (!link->stat_drop) return;
  notice("%s(%d,%d): pkts dropped with no link or queue %d\n", tag, idx, port,
         link->stat_drop);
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
