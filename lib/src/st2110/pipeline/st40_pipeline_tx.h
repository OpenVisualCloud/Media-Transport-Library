/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

#ifndef __ST40_PIPELINE_TX_H__
#define __ST40_PIPELINE_TX_H__

#include "../st_main.h"
#include "st40_pipeline_api.h"
#include "st_media_status.h"
#include "st_media_time.h"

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
  void (*wake_on_destroy)(void* self);

  char ops_name[ST_MAX_NAME_LEN];
  struct st40p_tx_ops ops;

  st40_tx_handle transport;
  uint16_t framebuff_cnt;
  _Atomic uint32_t framebuff_seq_number;
  struct st40p_tx_frame* framebuffs;
  bool ready;

  int frames_per_sec;
  uint64_t frame_period_ns; /* derived from ops.fps at create, non-zero */
  struct st_tx_media media;
  bool second_field; /* of the next frame that the user gets, only with media */

  /* for ST40P_TX_FLAG_BLOCK_GET */
  bool block_get;
  pthread_cond_t block_wake_cond;
  pthread_mutex_t block_wake_mutex;
  _Atomic uint64_t block_timeout_ns; /* set while other threads wait */
  uint32_t wake_block_cnt;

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
  _Atomic uint32_t stat;
  struct st40_frame_info frame_info;
  uint16_t idx;
  /** Pointer to the main ancillary frame buffer */
  struct st40_frame* anc_frame;
  uint32_t seq_number;
  bool frame_done_cb_called; /* frame done callback called */
  struct st_tx_media_frame media;
};

#if defined(__cplusplus)
}
#endif

/* The port has all pkts of all frames that the app has put. */
MT_PRIVATE bool st40p_tx_idle(st40p_tx_handle handle);
/* Before st40p_tx_free(), see st_tx_drop_at_free(). Returns how many frames it drops. */
MT_PRIVATE int st40p_tx_drop_at_free(st40p_tx_handle handle);

#endif /* __ST40_PIPELINE_TX_H__ */
