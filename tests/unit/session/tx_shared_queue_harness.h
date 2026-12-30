/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for two TX sessions on one shared TX queue. The NIC under the queue frees
 * the pkts of both in the burst of either.
 */

#ifndef TESTS_UNIT_SESSION_TX_SHARED_QUEUE_HARNESS_H
#define TESTS_UNIT_SESSION_TX_SHARED_QUEUE_HARNESS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ut_shared_tx_result {
  int free_ret;
  bool callback_ran;          /* notify_frame_done of the last frame */
  bool freed_during_callback; /* st20_tx_free() returned while it ran */
};

/* st20_tx_free() with the link down while the NIC still has the last pkt of the session.
 * The burst of another session frees that pkt: before_free: it runs notify_frame_done,
 * which takes 100 ms, when the free starts; else after the free. lost_queue: a recovery
 * took the session from that queue and found no other. 0 or -ENOMEM. */
int ut_shared_tx_free(bool before_free, bool lost_queue,
                      struct ut_shared_tx_result* result);

/* A recovery cleans the queue up while a burst of another session runs: true if both were
 * in the driver at once, which would free pkts twice. */
bool ut_shared_tx_cleanup_meets_burst(void);

/* The driver cleanup calls of a recovery on a driver that frees pkts twice in it. */
int ut_shared_tx_unsafe_cleanups(void);

#ifdef __cplusplus
}
#endif

#endif /* TESTS_UNIT_SESSION_TX_SHARED_QUEUE_HARNESS_H */
