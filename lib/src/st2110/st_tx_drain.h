/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _ST_LIB_TX_DRAIN_HEAD_H_
#define _ST_LIB_TX_DRAIN_HEAD_H_

#include "../mt_log.h"
#include "../mt_sch.h"
#include "st_header.h"

/* A frame starts at most 1 s ahead; the rest is for its last pkts. */
#define ST_TX_DRAIN_TIMEOUT_NS ((uint64_t)NS_PER_S + (uint64_t)(100 * NS_PER_MS))
/* The least time that the flush of a shared queue has for a port, also when the drain
 * used all of its own: a pool that still has pkts out after it is leaked. */
#define ST_TX_FLUSH_MIN_NS ((uint64_t)(100 * NS_PER_MS))

/* Before a TX session is freed: waits until its tasklets gave all pkts of the frames
 * they took to the port. drained() takes the session's lock, stops the session from
 * asking for one more frame, and says whether no pkt is left. The lock waits for a
 * callback of the app, however long it takes. Returns the monotonic time at which the
 * wait ends or would have ended. */
static inline uint64_t st_tx_drain(struct mtl_main_impl* impl, struct mtl_sch_impl* sch,
                                   uint64_t frame_time_ns, bool (*drained)(void* session),
                                   void* session) {
  uint64_t now = mt_get_monotonic_time();
  uint64_t deadline = now + frame_time_ns + ST_TX_DRAIN_TIMEOUT_NS;

  if (mt_sch_on_own_thread(sch)) return now; /* the tasklets cannot run */

  /* without mtl_start() no tasklet runs */
  while (mt_started(impl) && !drained(session)) {
    if (mt_get_monotonic_time() > deadline) {
      warn("%s(%d), timeout, the last pkts are dropped\n", __func__, sch->idx);
      break;
    }
    mt_sleep_ms(1);
  }
  return deadline;
}

/* When the flush of a port of a shared queue ends, if it starts now. */
static inline uint64_t st_tx_flush_deadline(uint64_t drain_deadline_ns) {
  return RTE_MAX(drain_deadline_ns, mt_get_monotonic_time() + ST_TX_FLUSH_MIN_NS);
}

#endif
