/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _ST_LIB_RX_RESTART_HEAD_H_
#define _ST_LIB_RX_RESTART_HEAD_H_

#include "st_main.h"

/* Old packets for this long and no new one: the sender started again. More than the
 * 41.7 ms between two frames of 23.98 fps, so an ANC stream that goes on sends a packet
 * in between, and no multiple of a common frame time. */
#define ST_RX_RESTART_NS ((int64_t)(45 * NS_PER_MS))
/* A path may be this much later than the other, ST 2022-7 allows 450 ms */
#define ST_RX_RESTART_LATE_MS (500)

static inline void st_rx_restart_init(struct st_rx_restart* r) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) r->live_pkts[i] = UINT64_MAX;
}

/* For an old packet, after it is counted as redundant: true when its sender started
 * again, that is, its port sent only old packets for hold_ns and no port a new one. If
 * this is not so on each port, the other one may be dead and this one only late, so its
 * packets must be older than that. newest is the timestamp the session is at. */
static inline bool st_rx_sender_restarted(struct mtl_main_impl* impl,
                                          struct st_rx_restart* r,
                                          const struct st_rx_user_stats* stats,
                                          int num_port, enum mtl_session_port s_port,
                                          uint32_t tmstamp, uint32_t newest,
                                          uint32_t clock_rate, int64_t hold_ns) {
  /* all packets less the old ones: it stands still while only old ones come */
  uint64_t live_pkts = 0 - stats->stat_pkts_redundant;

  if (tmstamp == newest) return false; /* the usual copy of the other port */

  for (int i = 0; i < num_port; i++) live_pkts += stats->port[i].packets;

  uint64_t now = mt_get_tsc(impl);
  int64_t ahead_ns =
      mt_seq32_diff(tmstamp, r->tmstamp[s_port]) * (int64_t)NS_PER_S / clock_rate;

  if (r->live_pkts[s_port] != live_pkts || -ahead_ns > r->old_ns[s_port]) {
    /* the first one, or one from before the first */
    r->live_pkts[s_port] = live_pkts;
    r->tmstamp[s_port] = tmstamp;
    r->last_ns[s_port] = now;
    r->old_ns[s_port] = 0;
    return false;
  }
  if (ahead_ns <= 0) return false; /* the same again, or out of order */

  /* A long gap that the timestamps do not have is a stall of the tasklet. The new packets
   * of another port may still wait in their queue, so it does not count. */
  int64_t gap_ns = (int64_t)(now - r->last_ns[s_port]);
  if (num_port > 1 && gap_ns >= hold_ns) gap_ns = RTE_MIN(gap_ns, ahead_ns);
  r->tmstamp[s_port] = tmstamp;
  r->last_ns[s_port] = now;
  r->old_ns[s_port] += gap_ns;
  if (r->old_ns[s_port] < hold_ns) return false;

  /* An ANC packet can be old by its number only. Its timestamp is newer than newest, so
   * this wraps to a large value, as it should: a late copy is never newer. */
  if (newest - tmstamp > clock_rate / 1000 * ST_RX_RESTART_LATE_MS) return true;
  for (int i = 0; i < num_port; i++) {
    if (r->live_pkts[i] != live_pkts || r->old_ns[i] < hold_ns) return false;
  }
  return true;
}

#endif
