/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_LIB_PIPELINE_ST20_RX_HEAD_H_
#define _ST_LIB_PIPELINE_ST20_RX_HEAD_H_

#include "../st_main.h"
#include "st_media_status.h"
#include "st_plugin.h"

enum st20p_rx_frame_status {
  ST20P_RX_FRAME_FREE = 0,
  ST20P_RX_FRAME_READY,         /* get from transport */
  ST20P_RX_FRAME_IN_CONVERTING, /* for converting */
  ST20P_RX_FRAME_CONVERTED,
  ST20P_RX_FRAME_IN_USER, /* in user */
  ST20P_RX_FRAME_STATUS_MAX,
};

struct st20p_rx_frame {
  _Atomic uint32_t stat;
  struct st_rx_media_frame media;
  struct st_frame src; /* before converting */
  struct st_frame dst; /* converted */
  struct st20_convert_frame_meta convert_frame;
  uint16_t idx;
  /* order in which the transport gave it */
  uint32_t seq_number;
  void* user_meta; /* the user meta data */
  size_t user_meta_buffer_size;
  size_t user_meta_data_size;
  struct st20_rx_tp_meta tp[MTL_SESSION_PORT_MAX];
};

/* IMPORTANT: After st20p_rx_free() returns, this->transport (and other
 * inner pointers) are dangling. Access through MT_HANDLE_GUARD only,
 * which atomically rejects post-destroy callers via the destroying gate. */
struct st20p_rx_ctx {
  struct mtl_main_impl* impl;
  int idx;
  int socket_id;
  enum mt_handle_type type; /* for sanity check */
  /* Lifecycle gate (mt_handle_guard.h). Wrapper is intentionally never freed. */
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
  /* Set in *_create for blocking-capable handles; called from *_free under
   * the destroying gate to wake any pthread_cond_timedwait sleeper.
   * NOT used for plugin-internal sync (e.g. encode_block_wake). */
  void (*wake_on_destroy)(void* self);

  char ops_name[ST_MAX_NAME_LEN];
  struct st20p_rx_ops ops;

  st20_rx_handle transport;
  uint16_t framebuff_cnt;
  uint16_t framebuff_producer_idx;
  uint16_t framebuff_convert_idx;
  uint16_t framebuff_consumer_idx;
  uint32_t framebuff_sequence_number;
  struct st20p_rx_frame* framebuffs;
  int usdt_frame_cnt;
  /* PKT_CONVERT, tasklet only: frames refused whole at their first packet */
  struct {
    uint64_t timestamp;
    bool active;
  } pkt_cvt_refused[ST_VIDEO_RX_REC_NUM_OFO];
  /* incomplete transport frames handed over before ready, a slot per transport frame */
  _Atomic(void*)* parked_frames;
  bool parked_frames_flushed;

  /* for ST20P_RX_FLAG_BLOCK_GET */
  bool block_get;
  pthread_cond_t block_wake_cond;
  pthread_mutex_t block_wake_mutex;
  _Atomic uint64_t block_timeout_ns; /* set while other threads wait */
  /* set by st20p_rx_wake_block() and destroy to end a blocked get */
  bool block_wake_pending;

  struct st20_convert_session_impl* convert_impl;
  struct st_frame_converter* internal_converter;
  struct st_frame_nt_scratch nt_scratch; /* for st_frame_convert_nt() */
  /* a packet's converted pixels, NULL: per-packet convert stores direct */
  void* pkt_stage;
  /* release-stored once ctx->transport is set */
  _Atomic bool ready;
  bool derive;
  bool dynamic_ext_frame;

  size_t dst_size;

  rte_atomic32_t stat_convert_fail;
  rte_atomic32_t stat_busy;
  struct st_rx_media media;
  /* get frame stat */
  uint32_t stat_get_frame_try;
  uint32_t stat_get_frame_succ;
  uint32_t stat_put_frame;
  /* cumulative user-facing counters; reset only by reset_session_stats.
   * _Atomic because the tasklet writes them while the stats API reads them
   * from another thread; clang rejects the C11 atomic calls below on a plain
   * uint64_t, where gcc accepts them. */
  _Atomic uint64_t stat_frames_received;
  _Atomic uint64_t stat_frames_dropped;
  _Atomic uint64_t stat_frames_corrupted;
};

#endif
