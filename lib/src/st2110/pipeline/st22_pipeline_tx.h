/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_LIB_PIPELINE_ST22_TX_HEAD_H_
#define _ST_LIB_PIPELINE_ST22_TX_HEAD_H_

#include "../st_main.h"
#include "st_frame_pool.h"
#include "st_plugin.h"

enum st22p_tx_frame_status {
  ST22P_TX_FRAME_FREE = 0,
  ST22P_TX_FRAME_IN_USER,
  ST22P_TX_FRAME_READY,
  ST22P_TX_FRAME_IN_ENCODING, /* for encoding */
  ST22P_TX_FRAME_ENCODED,
  ST22P_TX_FRAME_DROPPED, /* encoded but arrived too late; recycled in next_frame */
  ST22P_TX_FRAME_IN_TRANSMITTING, /* for transport */
  ST22P_TX_FRAME_STATUS_MAX,
};

struct st22p_tx_frame {
  struct st_frame_slot slot; /* must be first */
  struct st_frame src;       /* before encoding */
  struct st_frame dst;       /* encoded */
  struct st22_encode_frame_meta encode_frame;
  bool frame_done_cb_called; /* frame done callback called */
};
_Static_assert(offsetof(struct st22p_tx_frame, slot) == 0,
               "slot must be the first member");

/* See st20p_rx_ctx note re: ->transport lifetime; access via MT_HANDLE_GUARD. */
struct st22p_tx_ctx {
  struct mtl_main_impl* impl;
  int idx;
  int socket_id;
  enum mt_handle_type type; /* for sanity check */
  _Atomic uint32_t lc_destroying;
  _Atomic uint32_t lc_refcnt;
  enum st_frame_fmt codestream_fmt;

  char ops_name[ST_MAX_NAME_LEN];
  struct st22p_tx_ops ops;

  st22_tx_handle transport;
  struct st_frame_pool pool; /* the slots of framebuffs */
  struct st22p_tx_frame* framebuffs;

  struct st_frame_waiter waiter; /* ST22P_TX_FLAG_BLOCK_GET */

  struct st22_encode_session_impl* encode_impl;
  struct st_frame_waiter encode_waiter; /* ST22_ENCODER_RESP_FLAG_BLOCK_GET */

  bool ready;
  bool derive; /* input_fmt == transport_fmt */
  bool ext_frame;
  bool second_field;
  int usdt_frame_cnt;

  size_t src_size;
  uint64_t frame_period_ns; /* derived from ops.fps at create, non-zero */

  rte_atomic32_t stat_encode_fail;
  /* get frame stat */
  uint32_t stat_get_frame_try;
  uint32_t stat_get_frame_succ;
  uint32_t stat_put_frame;
  uint32_t stat_drop_frame;
  /* get frame stat */
  uint32_t stat_encode_get_frame_try;
  uint32_t stat_encode_get_frame_succ;
  uint32_t stat_encode_put_frame;
};

#endif
