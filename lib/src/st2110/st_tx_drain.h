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

/*
 * The free of a TX session has one limit for all its waits, *deadline: the
 * free_deadline_ns of the session, a monotonic time. 0: the first wait starts it.
 */
#define ST_TX_DROP ((uint64_t)1)

/* Before the free: it then drops at once all frames that the session did not take, and
 * gives the last pkts of the others ST_TX_FLUSH_MIN_NS. */
static inline void st_tx_drop_at_free(uint64_t* deadline) {
  *deadline = ST_TX_DROP;
}

/* No pkt leaves without mtl_start(). mtl_abort(): the app wants to end now. */
static inline bool st_tx_may_drain(struct mtl_main_impl* impl) {
  return mt_started(impl) && !mt_aborted(impl);
}

/* Before the TX pipeline session ctx is freed: waits until its transport took all frames
 * that the app put. waiting() counts those left; each one that goes starts the limit
 * again, so a port that works sends them all, and a dead one costs one limit. */
static inline void st_tx_wait_taken(struct mtl_main_impl* impl, struct mtl_sch_impl* sch,
                                    uint64_t frame_time_ns, int (*waiting)(void* ctx),
                                    void* ctx, uint64_t* deadline) {
  const uint64_t limit = frame_time_ns + ST_TX_DRAIN_TIMEOUT_NS;
  int last = 0;

  if (!*deadline) *deadline = mt_get_monotonic_time() + limit;
  while (true) {
    uint64_t now = mt_get_monotonic_time();
    int left = waiting(ctx);
    /* also after the last one, which is still to be sent */
    if (left < last) *deadline = now + limit;
    if (!left) return;
    if (*deadline == ST_TX_DROP || !st_tx_may_drain(impl)) {
      info("%s(%d), %d frames are dropped\n", __func__, sch->idx, left);
      return;
    }
    if (now > *deadline) {
      warn("%s(%d), timeout, %d frames are dropped\n", __func__, sch->idx, left);
      return;
    }
    last = left;
    mt_sleep_ms(10);
  }
}

/* Before a TX session is freed: waits until its tasklets gave all pkts of the frames
 * they took to the port. drained() takes the session's lock, stops the session from
 * asking for one more frame, and says whether no pkt is left. The lock waits for a
 * callback of the app, however long it takes. */
static inline void st_tx_drain(struct mtl_main_impl* impl, struct mtl_sch_impl* sch,
                               uint64_t frame_time_ns, bool (*drained)(void* session),
                               void* session, uint64_t* deadline) {
  uint64_t now = mt_get_monotonic_time();
  const bool drop = *deadline == ST_TX_DROP;
  bool done;

  if (drop) *deadline = now + ST_TX_FLUSH_MIN_NS;
  if (!*deadline) *deadline = now + frame_time_ns + ST_TX_DRAIN_TIMEOUT_NS;

  while (!(done = drained(session)) && st_tx_may_drain(impl)) {
    if (mt_get_monotonic_time() > *deadline) {
      if (drop) break;
      warn("%s(%d), timeout, the last pkts are dropped\n", __func__, sch->idx);
      return;
    }
    mt_sleep_ms(1);
  }
  if (!done) info("%s(%d), the last pkts are dropped\n", __func__, sch->idx);
  if (!st_tx_may_drain(impl)) *deadline = mt_get_monotonic_time();
}

/* When the flush of a port of a shared queue ends, if it starts now. */
static inline uint64_t st_tx_flush_deadline(uint64_t drain_deadline_ns) {
  return RTE_MAX(drain_deadline_ns, mt_get_monotonic_time() + ST_TX_FLUSH_MIN_NS);
}

/* The session has no frame, and the port has all pkts. Takes the lock of the session. */
MT_PRIVATE bool st_tx_video_session_idle(struct st_tx_video_session_impl* s);
MT_PRIVATE bool st_tx_audio_session_idle(struct st_tx_audio_session_impl* s);
MT_PRIVATE bool st_tx_ancillary_session_idle(struct st_tx_ancillary_session_impl* s);

#endif
