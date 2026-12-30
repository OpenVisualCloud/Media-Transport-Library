/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "st2110/st_main.h"

struct ut_order_frame {
  _Atomic uint32_t stat;
  uint32_t seq_number;
};

struct ut_order_ctx {
  struct ut_order_frame* framebuffs;
  uint16_t framebuff_cnt;
};

static struct ut_order_frame ut_order_frames[3];
static int ut_order_loads;

/* frames 1 and 2 come right after the scan has passed the first slot */
static uint32_t ut_order_load(_Atomic uint32_t* stat) {
  uint32_t val = atomic_load(stat);
  if (++ut_order_loads == 1) {
    for (int i = 0; i < 2; i++) {
      ut_order_frames[i].seq_number = i + 1;
      atomic_store(&ut_order_frames[i].stat, 1);
    }
  }
  return val;
}

#undef atomic_load_explicit
#define atomic_load_explicit(ptr, order) ut_order_load(ptr)

int ut_oldest_framebuff_mid_scan(void) {
  struct ut_order_ctx ctx = {ut_order_frames, RTE_DIM(ut_order_frames)};
  memset(ut_order_frames, 0, sizeof(ut_order_frames));
  ut_order_loads = 0;
  struct ut_order_frame* oldest = ST_OLDEST_FRAMEBUFF(&ctx, 1);
  return oldest ? (int)oldest->seq_number : -1;
}
