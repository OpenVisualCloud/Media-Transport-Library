/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2024 Intel Corporation
 */

#ifndef _ST_LIB_PIPELINE_ST30_TX_HEAD_H_
#define _ST_LIB_PIPELINE_ST30_TX_HEAD_H_

#include "../st_main.h"
#include "st30_pipeline_api.h"
#include "st_media_status.h"
#include "st_media_time.h"

/* Maximum number of late frames that can be dropped in a single next_frame call. */
#ifndef ST_TX_ST30P_DROP_MAX_BATCH
#define ST_TX_ST30P_DROP_MAX_BATCH (80)
#endif

enum st30p_tx_frame_status {
  ST30P_TX_FRAME_FREE = 0,
  ST30P_TX_FRAME_IN_USER,         /* in user */
  ST30P_TX_FRAME_READY,           /* ready to transport */
  ST30P_TX_FRAME_DROPPED,         /* ready but arrived too late; recycled in next_frame */
  ST30P_TX_FRAME_IN_TRANSMITTING, /* for transport */
  ST30P_TX_FRAME_STATUS_MAX,
};

struct st30p_tx_frame {
  _Atomic uint32_t stat;
  struct st30_frame frame;
  uint16_t idx;
  uint32_t seq_number;
  bool frame_done_cb_called; /* frame done callback called */
  struct st_tx_media_frame media;
};

/* See st20p_rx_ctx note re: ->transport lifetime; access via MT_HANDLE_GUARD. */
struct st30p_tx_ctx {
  struct mtl_main_impl* impl;
  int idx;
  int socket_id;
  enum mt_handle_type type; /* for sanity check */
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
  void (*wake_on_destroy)(void* self);

  char ops_name[ST_MAX_NAME_LEN];
  struct st30p_tx_ops ops;

  st30_tx_handle transport;
  uint16_t framebuff_cnt;
  _Atomic uint32_t framebuff_seq_number;
  struct st30p_tx_frame* framebuffs;
  bool ready;

  /* usdt dump */
  int usdt_dump_fd;
  char usdt_dump_path[64];
  int usdt_dumped_frames;
  int frames_per_sec;
  struct st_tx_media media;

  /* for ST30P_TX_FLAG_BLOCK_GET */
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

/* The port has all pkts of all frames that the app has put. */
MT_PRIVATE bool st30p_tx_idle(st30p_tx_handle handle);
/* Before st30p_tx_free(), see st_tx_drop_at_free(). Returns how many frames it drops. */
MT_PRIVATE int st30p_tx_drop_at_free(st30p_tx_handle handle);

#endif
