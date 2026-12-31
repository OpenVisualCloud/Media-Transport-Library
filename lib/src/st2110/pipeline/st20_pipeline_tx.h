/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_LIB_PIPELINE_ST20_TX_HEAD_H_
#define _ST_LIB_PIPELINE_ST20_TX_HEAD_H_

#include "../st_main.h"
#include "st_media_status.h"
#include "st_media_time.h"
#include "st_plugin.h"

enum st20p_tx_frame_status {
  ST20P_TX_FRAME_FREE = 0,
  ST20P_TX_FRAME_READY,
  ST20P_TX_FRAME_IN_CONVERTING, /* for converting */
  ST20P_TX_FRAME_CONVERTED,
  ST20P_TX_FRAME_DROPPED, /* converted but arrived too late; recycled in next_frame */
  ST20P_TX_FRAME_IN_USER, /* in user */
  ST20P_TX_FRAME_IN_TRANSMITTING, /* for transport */
  ST20P_TX_FRAME_STATUS_MAX,
};

/* Release references of a converted frame with MANUAL_RELEASE: FREE once both clear */
enum st20p_tx_frame_hold {
  ST20P_TX_HOLD_USER = MTL_BIT32(0),      /* until st20p_tx_notify_ext_frame_free() */
  ST20P_TX_HOLD_TRANSPORT = MTL_BIT32(1), /* until transmitted, dropped or failed */
};

struct st20p_tx_frame {
  _Atomic uint32_t stat;
  struct st_frame src; /* before converting */
  struct st_frame dst; /* converted */
  struct st20_convert_frame_meta convert_frame;
  uint16_t idx;
  uint32_t seq_number;
  void* user_meta; /* the meta data from user */
  size_t user_meta_buffer_size;
  size_t user_meta_data_size;
  bool frame_done_cb_called; /* frame done callback called */
  struct st_tx_media_frame media;
  _Atomic uint32_t hold; /* enum st20p_tx_frame_hold bits, converter only */
};

/* See st20p_rx_ctx note re: ->transport lifetime; access via MT_HANDLE_GUARD. */
struct st20p_tx_ctx {
  struct mtl_main_impl* impl;
  int idx;
  int socket_id;
  enum mt_handle_type type; /* for sanity check */
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
  void (*wake_on_destroy)(void* self);
  /* for the calls of the converter, which end after the frames put are converted */
  _Atomic uint32_t lc_convert_destroying;
  _Atomic uint32_t lc_convert_refcnt;

  char ops_name[ST_MAX_NAME_LEN];
  struct st20p_tx_ops ops;

  st20_tx_handle transport;
  uint16_t framebuff_cnt;
  _Atomic uint32_t framebuff_sequence_number;
  struct st20p_tx_frame* framebuffs;
  int usdt_frame_cnt;

  struct st20_convert_session_impl* convert_impl;
  struct st_frame_converter* internal_converter;
  struct st_frame_nt_scratch nt_scratch; /* for st_frame_convert_nt() */
  bool block_scratch_failed; /* not retried: convert blocks with ordinary stores */
  bool ready;
  bool derive; /* input_fmt == transport_fmt */

  size_t src_size;
  uint64_t frame_period_ns; /* derived from ops.fps at create, non-zero */
  struct st_tx_media media;

  bool second_field;

  /* for ST20P_TX_FLAG_BLOCK_GET */
  bool block_get;
  pthread_cond_t block_wake_cond;
  pthread_mutex_t block_wake_mutex;
  _Atomic uint64_t block_timeout_ns; /* set while other threads wait */
  uint32_t wake_block_cnt;

  rte_atomic32_t stat_convert_fail;
  rte_atomic32_t stat_busy;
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
MT_PRIVATE bool st20p_tx_idle(st20p_tx_handle handle);
/* Before st20p_tx_free(), see st_tx_drop_at_free(). Returns how many frames it drops. */
MT_PRIVATE int st20p_tx_drop_at_free(st20p_tx_handle handle);

#endif
