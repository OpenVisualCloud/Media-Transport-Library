/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session/tx_free_pipeline.h"

#include "common/ut_common.h"
#include "mt_util.h"
#include "st2110/pipeline/st20_pipeline_tx.h"
#include "st2110/pipeline/st22_pipeline_tx.h"
#include "st2110/pipeline/st30_pipeline_tx.h"
#include "st2110/pipeline/st40_pipeline_tx.h"

#define UT_FRAME_SIZE 64

static char ut_frame[UT_FRAME_SIZE];

#define UT_TX_PIPELINE_END(n)               \
  static bool ut_st##n##p_idle(void* ctx) { \
    return st##n##p_tx_idle(ctx);           \
  }                                         \
  static int ut_st##n##p_drop(void* ctx) {  \
    return st##n##p_tx_drop_at_free(ctx);   \
  }
UT_TX_PIPELINE_END(20)
UT_TX_PIPELINE_END(22)
UT_TX_PIPELINE_END(30)
UT_TX_PIPELINE_END(40)

static bool ut_st20p_read(void* ctx) {
  struct st20p_tx_ctx* p = ctx;

  return st20p_tx_get_fb_addr(p, 0) == ut_frame &&
         st20p_tx_frame_size(p) == UT_FRAME_SIZE;
}

static bool ut_st20p_give_back(void* ctx) {
  struct st20p_tx_ctx* p = ctx;

  return st20p_tx_notify_ext_frame_free(p, &p->framebuffs[0].src) == 0 &&
         st20p_tx_put_frame_abort(p, &p->framebuffs[1].src) == 0;
}

static int ut_st20p_free(void* ctx) {
  return st20p_tx_free(ctx);
}

static bool ut_st22p_read(void* ctx) {
  struct st22p_tx_ctx* p = ctx;

  return st22p_tx_get_fb_addr(p, 0) == ut_frame &&
         st22p_tx_frame_size(p) == UT_FRAME_SIZE;
}

static bool ut_st22p_give_back(void* ctx) {
  struct st22p_tx_ctx* p = ctx;

  return st22p_tx_put_frame_abort(p, &p->framebuffs[0].src) == 0;
}

static int ut_st22p_free(void* ctx) {
  return st22p_tx_free(ctx);
}

static bool ut_st30p_read(void* ctx) {
  struct st30p_tx_ctx* p = ctx;

  return st30p_tx_get_fb_addr(p, 0) == ut_frame &&
         st30p_tx_frame_size(p) == UT_FRAME_SIZE;
}

static bool ut_st30p_give_back(void* ctx) {
  struct st30p_tx_ctx* p = ctx;

  return st30p_tx_put_frame_abort(p, &p->framebuffs[0].frame) == 0;
}

static int ut_st30p_free(void* ctx) {
  return st30p_tx_free(ctx);
}

static bool ut_st40p_read(void* ctx) {
  struct st40p_tx_ctx* p = ctx;

  return st40p_tx_get_fb_addr(p, 0) == ut_frame && st40p_tx_get_udw_buff_addr(p, 0) &&
         st40p_tx_max_udw_buff_size(p) == UT_FRAME_SIZE;
}

static bool ut_st40p_give_back(void* ctx) {
  struct st40p_tx_ctx* p = ctx;

  return st40p_tx_put_frame_abort(p, &p->framebuffs[0].frame_info) == 0;
}

static int ut_st40p_free(void* ctx) {
  return st40p_tx_free(ctx);
}

#define UT_TX_PIPELINE_TAKE(n)                                        \
  static bool ut_st##n##p_take(void* ctx) {                           \
    struct st##n##p_tx_ctx* p = ctx;                                  \
    for (int i = 0; i < p->framebuff_cnt; i++) {                      \
      if (p->framebuffs[i].stat != ST##n##P_TX_FRAME_READY) continue; \
      p->framebuffs[i].stat = ST##n##P_TX_FRAME_FREE;                 \
      return true;                                                    \
    }                                                                 \
    return false;                                                     \
  }

UT_TX_PIPELINE_TAKE(20)
UT_TX_PIPELINE_TAKE(22)
UT_TX_PIPELINE_TAKE(30)
UT_TX_PIPELINE_TAKE(40)

/* the contexts of the media have the same members; ctx and its frames are freed by free
 */
#define UT_TX_PIPELINE_CREATE(n, handle_type, set_up)                                 \
  do {                                                                                \
    struct st##n##p_tx_ctx* p = mt_rte_zmalloc_socket(sizeof(*p), SOCKET_ID_ANY);     \
    if (!p) return -ENOMEM;                                                           \
    p->framebuffs =                                                                   \
        mt_rte_zmalloc_socket((2 + waiting) * sizeof(*p->framebuffs), SOCKET_ID_ANY); \
    if (!p->framebuffs) return -ENOMEM;                                               \
    p->framebuff_cnt = 1;                                                             \
    p->impl = impl;                                                                   \
    p->type = (handle_type);                                                          \
    p->transport = transport;                                                         \
    mt_pthread_mutex_init(&p->block_wake_mutex, NULL);                                \
    mt_pthread_cond_wait_init(&p->block_wake_cond);                                   \
    set_up;                                                                           \
    for (int i = 0; waiting && i < p->framebuff_cnt; i++)                             \
      p->framebuffs[i].stat = ST##n##P_TX_FRAME_FREE;                                 \
    for (int i = 0; i < waiting; i++) {                                               \
      p->framebuffs[p->framebuff_cnt].idx = p->framebuff_cnt;                         \
      p->framebuffs[p->framebuff_cnt++].stat = ST##n##P_TX_FRAME_READY;               \
    }                                                                                 \
    out->ctx = p;                                                                     \
    out->frames = (void**)&p->framebuffs;                                             \
    out->destroying = &p->lc_destroying;                                              \
    out->refcnt = &p->lc_refcnt;                                                      \
    out->free = ut_st##n##p_free;                                                     \
    out->idle = ut_st##n##p_idle;                                                     \
    out->drop = ut_st##n##p_drop;                                                     \
    out->read = ut_st##n##p_read;                                                     \
    out->give_back = ut_st##n##p_give_back;                                           \
    out->take = ut_st##n##p_take;                                                     \
  } while (0)

int ut_tx_pipeline_create(struct ut_tx_pipeline* out, int media,
                          struct mtl_main_impl* impl, void* transport, int waiting) {
  if (media == 20)
    UT_TX_PIPELINE_CREATE(20, MT_ST20_HANDLE_PIPELINE_TX, {
      p->derive = true;
      p->src_size = UT_FRAME_SIZE;
      p->ops.flags = ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE;
      p->framebuffs[0].src.addr[0] = ut_frame;
      p->framebuffs[0].dst.addr[0] = ut_frame;
      p->framebuffs[0].src.priv = &p->framebuffs[0];
      p->framebuffs[0].stat = ST20P_TX_FRAME_IN_USER;
      p->framebuff_cnt = 2;
      p->framebuffs[1].idx = 1;
      p->framebuffs[1].src.priv = &p->framebuffs[1];
      p->framebuffs[1].stat = ST20P_TX_FRAME_IN_USER;
    });
  else if (media == 22)
    UT_TX_PIPELINE_CREATE(22, MT_ST22_HANDLE_PIPELINE_TX, {
      mt_pthread_mutex_init(&p->encode_block_wake_mutex, NULL);
      mt_pthread_cond_wait_init(&p->encode_block_wake_cond);
      p->derive = true;
      p->src_size = UT_FRAME_SIZE;
      p->framebuffs[0].src.addr[0] = ut_frame;
      p->framebuffs[0].dst.addr[0] = ut_frame;
      p->framebuffs[0].src.priv = &p->framebuffs[0];
      p->framebuffs[0].stat = ST22P_TX_FRAME_IN_USER;
    });
  else if (media == 30)
    UT_TX_PIPELINE_CREATE(30, MT_ST30_HANDLE_PIPELINE_TX, {
      p->usdt_dump_fd = -1;
      p->ops.framebuff_size = UT_FRAME_SIZE;
      p->framebuffs[0].frame.addr = ut_frame;
      p->framebuffs[0].frame.priv = &p->framebuffs[0];
      p->framebuffs[0].stat = ST30P_TX_FRAME_IN_USER;
    });
  else
    UT_TX_PIPELINE_CREATE(40, MT_ST40_HANDLE_PIPELINE_TX, {
      p->ops.max_udw_buff_size = UT_FRAME_SIZE;
      p->framebuffs[0].anc_frame = (struct st40_frame*)ut_frame;
      p->framebuffs[0].frame_info.udw_buff_addr =
          mt_rte_zmalloc_socket(UT_FRAME_SIZE, SOCKET_ID_ANY);
      p->framebuffs[0].frame_info.priv = &p->framebuffs[0];
      p->framebuffs[0].stat = ST40P_TX_FRAME_IN_USER;
    });
  return 0;
}
