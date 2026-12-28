/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

#ifndef __ST40_PIPELINE_TX_H__
#define __ST40_PIPELINE_TX_H__

#include "../st_main.h"
#include "st40_pipeline_api.h"
#include "st_frame_pool.h"

/* Maximum number of late frames that can be dropped in a single next_frame call. */
#ifndef ST_TX_ST40P_DROP_MAX_BATCH
#define ST_TX_ST40P_DROP_MAX_BATCH (80)
#endif

#if defined(__cplusplus)
extern "C" {
#endif

enum st40p_tx_frame_status {
  ST40P_TX_FRAME_FREE = 0,
  ST40P_TX_FRAME_IN_USER,         /* in user */
  ST40P_TX_FRAME_READY,           /* ready to transport */
  ST40P_TX_FRAME_DROPPED,         /* ready but arrived too late; recycled in next_frame */
  ST40P_TX_FRAME_IN_TRANSMITTING, /* for transport */
  ST40P_TX_FRAME_STATUS_MAX,
};

/* See st20p_rx_ctx note re: ->transport lifetime; access via MT_HANDLE_GUARD. */
struct st40p_tx_ctx {
  struct mtl_main_impl* impl;
  int idx;
  int socket_id;
  enum mt_handle_type type; /* for sanity check */
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;

  char ops_name[ST_MAX_NAME_LEN];
  struct st40p_tx_ops ops;

  st40_tx_handle transport;
  struct st_frame_pool pool; /* the slots of framebuffs */
  struct st40p_tx_frame* framebuffs;
  bool ready;

  int frames_per_sec;
  uint64_t frame_period_ns; /* derived from ops.fps at create, non-zero */

  struct st_frame_waiter waiter; /* ST40P_TX_FLAG_BLOCK_GET */

  /* get frame stat */
  uint32_t stat_get_frame_try;
  uint32_t stat_get_frame_succ;
  uint32_t stat_put_frame;
  uint32_t stat_drop_frame;
  /* cumulative user-facing counters; reset only by reset_session_stats.
   * _Atomic because the tasklet writes them while the stats API reads them
   * from another thread; clang rejects the C11 atomic calls below on a plain
   * uint64_t, where gcc accepts them. */
  _Atomic uint64_t stat_frames_sent;
  _Atomic uint64_t stat_frames_dropped;
};

struct st40p_tx_frame {
  struct st_frame_slot slot; /* must be first */
  struct st40_frame_info frame_info;
  /** Pointer to the main ancillary frame buffer */
  struct st40_frame* anc_frame;
  bool frame_done_cb_called; /* frame done callback called */
};
_Static_assert(offsetof(struct st40p_tx_frame, slot) == 0,
               "slot must be the first member");

#if defined(__cplusplus)
}
#endif

#endif /* __ST40_PIPELINE_TX_H__ */
