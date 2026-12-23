/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session/st20_hdr_split_pool_harness.h"

#include <rte_malloc.h>
#include <stdio.h>
#include <stdlib.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "common/ut_fault.h"
#include "mt_hdr_split.h"
#include "mt_util.h"

/* The calls of mt_hdr_split_pool_create() that can fail, and what it must give back. */
static void* ut_hs_zmalloc(size_t sz, int socket) {
  if (ut_fault_hit()) return NULL;
  void* p = mt_rte_zmalloc_socket(sz, socket);
  ut_res_take(UT_RES_MEM, p);
  return p;
}

static void ut_hs_rte_free(void* p) {
  ut_res_give(UT_RES_MEM, p);
  mt_rte_free(p);
}

static struct rte_mempool* ut_hs_mempool_create(const char* name, unsigned int n,
                                                unsigned int elt_size,
                                                unsigned int cache_size,
                                                unsigned int private_data_size,
                                                int socket_id, unsigned int flags) {
  if (ut_fault_hit()) return NULL;
  struct rte_mempool* mp = rte_mempool_create_empty(name, n, elt_size, cache_size,
                                                    private_data_size, socket_id, flags);
  ut_res_take(UT_RES_POOL, mp);
  return mp;
}

static void ut_hs_mempool_free(struct rte_mempool* mp) {
  ut_res_give(UT_RES_POOL, mp);
  rte_mempool_free(mp);
}

static int ut_hs_mempool_set_ops(struct rte_mempool* mp, const char* name,
                                 void* pool_config) {
  if (ut_fault_hit()) return -EINVAL;
  return rte_mempool_set_ops_byname(mp, name, pool_config);
}

static int ut_hs_mempool_populate(struct rte_mempool* mp) {
  if (ut_fault_hit()) return -ENOMEM;
  return rte_mempool_populate_default(mp);
}

#define mt_rte_zmalloc_socket ut_hs_zmalloc
#define mt_rte_free ut_hs_rte_free
#define rte_mempool_create_empty ut_hs_mempool_create
#define rte_mempool_free ut_hs_mempool_free
#define rte_mempool_set_ops_byname ut_hs_mempool_set_ops
#define rte_mempool_populate_default ut_hs_mempool_populate
/* Compiled in, so the pool takes the plain rte_zmalloc_socket() of mt_mem.h; the st20
 * session harness also uses this copy. */
#include "mt_hdr_split.c"
#undef rte_mempool_populate_default
#undef rte_mempool_set_ops_byname
#undef rte_mempool_free
#undef rte_mempool_create_empty
#undef mt_rte_free
#undef mt_rte_zmalloc_socket

#define UT_HS_MAX_MBUFS (256)
#define UT_HS_FRAMES_IOVA (0x100000)
#define UT_HS_SCRATCH (4)
#define UT_HS_SCRATCH_SIZE (2048)

struct ut_hs_ctx {
  struct mt_hdr_split_pool* hp;
  struct mt_hdr_split_slots slots;
  struct mt_hdr_split_slots big_slots;
  struct rte_mbuf* held[UT_HS_MAX_MBUFS];
};

/* rte_eal_init() fills the mempool ops table with the DPDK drivers */
__attribute__((constructor)) static void ut_hs_register_ops(void) {
  mt_hdr_split_ops_register();
}

ut_hs_ctx* ut_hs_create(uint32_t mbufs_per_frame, uint32_t frames_cnt, uint32_t slot_size,
                        uint32_t extra_mbufs) {
  static int pool_idx;
  char name[32];

  if (ut_eal_init() < 0) return NULL;
  uint32_t nb_slots = mbufs_per_frame * frames_cnt + mbufs_per_frame - 1;
  if (nb_slots + extra_mbufs > UT_HS_MAX_MBUFS) return NULL;

  ut_hs_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  struct mt_hdr_split_slots* slots = &ctx->slots;
  slots->stride = mt_hdr_split_stride(slot_size, 0);
  slots->mbufs_per_frame = mbufs_per_frame;
  slots->nb_slots = nb_slots;
  slots->frames = rte_zmalloc_socket("ut_hs", (size_t)nb_slots * slots->stride, 0,
                                     (int)rte_socket_id());
  slots->frames_iova = UT_HS_FRAMES_IOVA;
  snprintf(name, sizeof(name), "ut_hs_%d", pool_idx++);
  if (slots->frames)
    ctx->hp = mt_hdr_split_pool_create(name, nb_slots + extra_mbufs, UT_HS_SCRATCH,
                                       UT_HS_SCRATCH_SIZE, (int)rte_socket_id());
  if (!ctx->hp || (mt_hdr_split_bind(ctx->hp, slots) < 0)) {
    if (ctx->hp) mt_hdr_split_pool_free(ctx->hp);
    rte_free(slots->frames);
    free(ctx);
    return NULL;
  }
  return ctx;
}

void ut_hs_destroy(ut_hs_ctx* ctx) {
  if (!ctx) return;
  for (int i = 0; i < UT_HS_MAX_MBUFS; i++) ut_hs_put(ctx, i);
  mt_hdr_split_pool_free(ctx->hp);
  rte_free(ctx->slots.frames);
  free(ctx);
}

uint32_t ut_hs_slots(const ut_hs_ctx* ctx) {
  return ctx->slots.nb_slots;
}

uint32_t ut_hs_stride(const ut_hs_ctx* ctx) {
  return ctx->slots.stride;
}

unsigned int ut_hs_avail(const ut_hs_ctx* ctx) {
  return rte_mempool_avail_count(ctx->hp->mp);
}

int ut_hs_bind(ut_hs_ctx* ctx, uint32_t extra_slots) {
  if (!extra_slots) return mt_hdr_split_bind(ctx->hp, &ctx->slots);
  ctx->big_slots = ctx->slots;
  ctx->big_slots.nb_slots += extra_slots;
  return mt_hdr_split_bind(ctx->hp, &ctx->big_slots);
}

int ut_hs_unbind(ut_hs_ctx* ctx) {
  return mt_hdr_split_unbind(ctx->hp);
}

int ut_hs_get(ut_hs_ctx* ctx) {
  struct rte_mbuf* m = rte_mbuf_raw_alloc(ctx->hp->mp);
  if (!m) return -1;
  int idx = (int)mt_hdr_split_mbuf_idx(m);
  ctx->held[idx] = m;
  return idx;
}

int ut_hs_get_bulk(ut_hs_ctx* ctx, unsigned int n) {
  struct rte_mbuf* m[UT_HS_MAX_MBUFS];

  if (rte_mbuf_raw_alloc_bulk(ctx->hp->mp, m, n) < 0) return -1;
  for (unsigned int i = 0; i < n; i++) ctx->held[mt_hdr_split_mbuf_idx(m[i])] = m[i];
  return 0;
}

void ut_hs_put(ut_hs_ctx* ctx, int idx) {
  if (idx < 0 || idx >= UT_HS_MAX_MBUFS || !ctx->held[idx]) return;
  rte_pktmbuf_free(ctx->held[idx]);
  ctx->held[idx] = NULL;
}

void ut_hs_set_frame_start(ut_hs_ctx* ctx, uint32_t slot) {
  ctx->slots.cur_frame_mbuf_idx = slot;
}

int64_t ut_hs_data_offset(const ut_hs_ctx* ctx, int idx) {
  return rte_pktmbuf_mtod(ctx->held[idx], uint8_t*) - (uint8_t*)ctx->slots.frames;
}

int64_t ut_hs_data_iova_offset(const ut_hs_ctx* ctx, int idx) {
  return (int64_t)(rte_mbuf_data_iova_default(ctx->held[idx]) - ctx->slots.frames_iova);
}

bool ut_hs_in_scratch(const ut_hs_ctx* ctx, int idx) {
  uint8_t* addr = ctx->held[idx]->buf_addr;
  uint8_t* scratch = ctx->hp->scratch;
  return (addr >= scratch) &&
         (addr < scratch + (size_t)UT_HS_SCRATCH * UT_HS_SCRATCH_SIZE);
}

int ut_hs_pool_fault(int fail_at, struct ut_res_count* count) {
  if (ut_eal_init() < 0) return -EIO;
  ut_fault_arm(fail_at);
  struct mt_hdr_split_pool* hp = mt_hdr_split_pool_create(
      "ut_hs_fault", 16, UT_HS_SCRATCH, UT_HS_SCRATCH_SIZE, (int)rte_socket_id());
  int ret = hp ? mt_hdr_split_pool_free(hp) : -ENOMEM;
  ut_fault_disarm(count);
  return ret;
}

int ut_hs_pool_free(ut_hs_ctx* ctx) {
  return mt_hdr_split_pool_free(ctx->hp);
}

bool ut_hs_last_ref(ut_hs_ctx* ctx, int idx) {
  struct rte_mbuf* m = ctx->held[idx];

  /* a clone holds the buffer: the free of the mbuf itself does not give it back */
  rte_mbuf_ext_refcnt_update(m->shinfo, 1);
  rte_pktmbuf_free(m);
  bool kept = ctx->hp->mbufs[idx] == NULL;
  /* the clone goes, as __rte_pktmbuf_free_extbuf() does for it */
  if (rte_mbuf_ext_refcnt_update(m->shinfo, -1) == 0)
    m->shinfo->free_cb(m->buf_addr, m->shinfo->fcb_opaque);
  ctx->held[idx] = NULL;
  return kept && ctx->hp->mbufs[idx] == m && rte_mbuf_ext_refcnt_read(m->shinfo) == 1;
}

int ut_hs_ops_check(bool full) {
  if (ut_eal_init() < 0) return -EIO;
  uint32_t num_ops = rte_mempool_ops_table.num_ops;
  if (full) rte_mempool_ops_table.num_ops = 0;
  int ret = mt_hdr_split_ops_check();
  rte_mempool_ops_table.num_ops = num_ops;
  return ret;
}
