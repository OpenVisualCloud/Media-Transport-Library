/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _MT_LIB_ST_MAIN_H_
#define _MT_LIB_ST_MAIN_H_

#include "../dev/mt_dev.h"
#include "../mt_dma.h"
#include "../mt_main.h"
#include "../mt_mcast.h"
#include "../mt_sch.h"
#include "../mt_simd.h"
#include "../mt_util.h"

static inline enum st21_tx_pacing_way st_tx_pacing_way(struct mtl_main_impl* impl,
                                                       enum mtl_port port) {
  return mt_if(impl, port)->tx_pacing_way;
}

/* The pipeline framebuff in state `desired` with the lowest seq_number, or NULL. The slot
 * index does not tell the order, as the slots come free in any order.
 * Two scans: frame n can land in a slot that the first one has passed, and frame n + 1 in
 * one that it then finds. All that is older than a frame it found is there by then, so
 * the second scan sees it. */
#define ST_OLDEST_FRAMEBUFF(ctx, desired)                                          \
  __extension__({                                                                  \
    __typeof__((ctx)->framebuffs) _oldest = NULL;                                  \
    for (int _scan = 0; _scan < (_oldest ? 2 : 1); _scan++) {                      \
      for (uint16_t _i = 0; _i < (ctx)->framebuff_cnt; _i++) {                     \
        __typeof__((ctx)->framebuffs) _fb = &(ctx)->framebuffs[_i];                \
        if (atomic_load_explicit(&_fb->stat, memory_order_acquire) == (desired) && \
            (!_oldest || mt_seq32_greater(_oldest->seq_number, _fb->seq_number)))  \
          _oldest = _fb;                                                           \
      }                                                                            \
    }                                                                              \
    _oldest;                                                                       \
  })

#endif
