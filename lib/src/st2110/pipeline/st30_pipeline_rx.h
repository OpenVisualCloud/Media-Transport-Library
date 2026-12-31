/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2024 Intel Corporation
 */

#ifndef _ST_LIB_PIPELINE_ST30_RX_HEAD_H_
#define _ST_LIB_PIPELINE_ST30_RX_HEAD_H_

#include "../st_main.h"
#include "st30_pipeline_api.h"
#include "st_media_status.h"

enum st30p_rx_frame_status {
  ST30P_RX_FRAME_FREE = 0,
  ST30P_RX_FRAME_READY,   /* get from transport */
  ST30P_RX_FRAME_IN_USER, /* in user */
  ST30P_RX_FRAME_STATUS_MAX,
};

struct st30p_rx_frame {
  _Atomic uint32_t stat;
  struct st_rx_media_frame media;
  struct st30_frame frame;
  uint16_t idx;
  uint32_t seq_number; /* order in which the transport gave it */
};

/* See st20p_rx_ctx note re: ->transport lifetime; access via MT_HANDLE_GUARD. */
struct st30p_rx_ctx {
  struct mtl_main_impl* impl;
  int idx;
  int socket_id;
  enum mt_handle_type type; /* for sanity check */
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
  void (*wake_on_destroy)(void* self);

  char ops_name[ST_MAX_NAME_LEN];
  struct st30p_rx_ops ops;

  st30_rx_handle transport;
  uint16_t framebuff_cnt;
  uint16_t framebuff_producer_idx;
  uint16_t framebuff_consumer_idx;
  uint32_t framebuff_sequence_number;
  struct st30p_rx_frame* framebuffs;
  bool ready;

  /* usdt dump */
  int usdt_dump_fd;
  char usdt_dump_path[64];
  int usdt_dumped_frames;
  int frames_per_sec;

  /* for ST30P_RX_FLAG_BLOCK_GET */
  bool block_get;
  pthread_cond_t block_wake_cond;
  pthread_mutex_t block_wake_mutex;
  _Atomic uint64_t block_timeout_ns; /* set while other threads wait */
  /* set by st30p_rx_wake_block() and destroy to end a blocked get */
  bool block_wake_pending;

  struct st_rx_media media;
  /* get frame stat */
  uint32_t stat_get_frame_try;
  uint32_t stat_get_frame_succ;
  uint32_t stat_put_frame;
  uint32_t stat_busy;
  /* cumulative user-facing counters; reset only by reset_session_stats.
   * _Atomic because the tasklet writes them while the stats API reads them
   * from another thread; clang rejects the C11 atomic calls below on a plain
   * uint64_t, where gcc accepts them. */
  _Atomic uint64_t stat_frames_received;
  _Atomic uint64_t stat_frames_dropped;
  _Atomic uint64_t stat_frames_corrupted;
};

#endif
