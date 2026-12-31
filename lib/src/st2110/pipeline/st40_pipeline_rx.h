/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

#ifndef __ST40_PIPELINE_RX_H__
#define __ST40_PIPELINE_RX_H__

#include "../st_main.h"
#include "st40_pipeline_api.h"
#include "st_media_status.h"

#if defined(__cplusplus)
extern "C" {
#endif

enum st40p_rx_frame_status {
  ST40P_RX_FRAME_FREE = 0,
  ST40P_RX_FRAME_READY,
  ST40P_RX_FRAME_IN_USER,
  ST40P_RX_FRAME_STATUS_MAX,
};

/* See st20p_rx_ctx note re: ->transport lifetime; access via MT_HANDLE_GUARD. */
struct st40p_rx_ctx {
  struct mtl_main_impl* impl;
  int idx;
  int socket_id;
  enum mt_handle_type type; /* for sanity check */
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
  void (*wake_on_destroy)(void* self);

  char ops_name[ST_MAX_NAME_LEN];
  struct st40p_rx_ops ops;

  /* session port mapping */
  enum mtl_port port_map[MTL_SESSION_PORT_MAX];
  uint16_t port_id[MTL_SESSION_PORT_MAX];

  st40_rx_handle transport;
  uint16_t framebuff_cnt;
  uint16_t framebuff_producer_idx;
  uint16_t framebuff_consumer_idx;
  uint32_t framebuff_sequence_number;
  struct st40p_rx_frame* framebuffs;
  bool ready;

  /* for ST40P_RX_FLAG_BLOCK_GET */
  bool block_get;
  pthread_cond_t block_wake_cond;
  pthread_mutex_t block_wake_mutex;
  _Atomic uint64_t block_timeout_ns; /* set while other threads wait */
  /* set by st40p_rx_wake_block() and destroy to end a blocked get */
  bool block_wake_pending;

  /* usdt dump */
  uint32_t usdt_dump_frame_cnt;

  struct st_rx_media media;
  /* stat */
  uint32_t stat_get_frame_try;
  uint32_t stat_get_frame_succ;
  uint32_t stat_put_frame;
  uint32_t stat_busy;
  uint32_t stat_drop_frame;
  /* cumulative user-facing counters; reset only by reset_session_stats.
   * _Atomic because the tasklet writes them while the stats API reads them
   * from another thread; clang rejects the C11 atomic calls below on a plain
   * uint64_t, where gcc accepts them. */
  _Atomic uint64_t stat_frames_received;
  _Atomic uint64_t stat_frames_dropped;
  _Atomic uint64_t stat_frames_corrupted;
};

struct st40p_rx_frame {
  _Atomic uint32_t stat;
  struct st_rx_media_frame media;
  struct st40_frame_info frame_info;
  struct st40_meta meta[ST40_MAX_META];
  uint16_t idx;
  uint32_t seq_number; /* order in which the transport gave it */
};

#if defined(__cplusplus)
}
#endif

#endif /* __ST40_PIPELINE_RX_H__ */
