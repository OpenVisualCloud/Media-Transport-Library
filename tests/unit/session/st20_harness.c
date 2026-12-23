/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * C harness for ST20 (video) RX redundancy unit tests (session layer).
 *
 * Test geometry: 16x2 progressive YUV422-10bit
 *   pgroup   = { size=5, coverage=2 }
 *   linesize = 16 / 2 * 5 = 40 bytes
 *   frame_size = fb_size = 40 * 2 = 80 bytes
 *   payload_per_pkt = 40 bytes (exactly one line)
 *   total_pkts_per_frame = 2
 *   bitmap_size = 1 byte (manually set; integer division would give 0)
 */

#include <errno.h>
#include <pthread.h>
#include <rte_atomic.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef MTL_HAS_USDT
/* GPU frames come from the copy of mt_gpu.c on the fake Level Zero of mt_gpu_harness.c */
#define UT_GPU(name) ut_gpu_##name
#include "gpu/mt_gpu_rename.h"

/* after the renames */
#include "common/ut_common.h"
#include "common/ut_fault.h"
#include "gpu/mt_gpu_harness.h"
/* Fake DMA engine: the dmadev-backed mt_dma_* are shadowed so the RX DMA path runs
 * without a device, and the harness' 40-byte payloads are DMA-sized. */
#define mt_dma_copy ut20_dma_copy
#define mt_dma_submit ut20_dma_submit
#define mt_dma_completed ut20_dma_completed
#define mt_dma_borrow_mbuf ut20_dma_borrow_mbuf
#define mt_dma_drop_mbuf ut20_dma_drop_mbuf
#define mt_dma_full ut20_dma_full
/* rv_init_dma()'s requests are counted and refused; tests attach the fake directly. */
struct mtl_main_impl;
struct mt_dma_request_req;
static struct mtl_dma_lender_dev* ut20_dma_request_dev(struct mtl_main_impl* impl,
                                                       struct mt_dma_request_req* req);
#define mt_dma_request_dev ut20_dma_request_dev
/* rv_attach()'s rx queues are fakes, so a session attaches without a NIC. */
#define mt_rxq_get ut20_rxq_get
#define mt_rxq_put ut20_rxq_put
#include "st2110/st_rx_video_session.h"
#undef ST_RX_VIDEO_DMA_MIN_SIZE
#define ST_RX_VIDEO_DMA_MIN_SIZE 0
/* ut20_attach_fault(): each fallible call of rv_attach() may fail and each resource it
 * takes and gives back is counted; they pass through while not armed */
static struct mt_dma_dev ut20_fault_dma_dev;
static struct mtl_dma_lender_dev ut20_fault_dma = {.parent = &ut20_fault_dma_dev};
static bool ut20_fault_dma_grant; /* mt_dma_request_dev() hands out ut20_fault_dma */

static void* ut20_zmalloc(size_t sz, int socket) {
  if (ut_fault_hit()) return NULL;
  void* p = mt_rte_zmalloc_socket(sz, socket);
  ut_res_take(UT_RES_MEM, p);
  return p;
}

static void ut20_rte_free(void* p) {
  ut_res_give(UT_RES_MEM, p);
  mt_rte_free(p);
}

static int ut20_frame_uinit(struct st_frame_trans* frame, void* device) {
  if (frame->flags & ST_FT_FLAG_RTE_MALLOC) ut_res_give(UT_RES_MEM, frame->addr);
  ut_res_give(UT_RES_MEM, frame->user_meta);
  if (frame->flags & ST_FT_FLAG_GPU_MALLOC) { /* libmtl does not know this GPU */
    ut_gpu_free(device, frame->addr);
    frame->addr = NULL;
  }
  return st_frame_trans_uinit(frame, device);
}

static struct rte_ring* ut20_ring_create(const char* name, unsigned int count,
                                         int socket_id, unsigned int flags) {
  if (ut_fault_hit()) return NULL;
  struct rte_ring* r = rte_ring_create(name, count, socket_id, flags);
  ut_res_take(UT_RES_RING, r);
  return r;
}

static void ut20_ring_free(struct rte_ring* r) {
  ut_res_give(UT_RES_RING, r);
  rte_ring_free(r);
}

static int ut20_dma_free_dev(struct mtl_main_impl* impl, struct mtl_dma_lender_dev* dev) {
  if (dev != &ut20_fault_dma) return mt_dma_free_dev(impl, dev);
  ut_res_give(UT_RES_DMA, dev);
  return 0;
}

#define mt_rte_zmalloc_socket ut20_zmalloc
#define mt_rte_free ut20_rte_free
#define st_frame_trans_uinit ut20_frame_uinit
#define rte_ring_create ut20_ring_create
#define rte_ring_free ut20_ring_free
#define mt_dma_free_dev ut20_dma_free_dev
/* GPU frames lie at a fake iova */
#define UT20_GPU_IOVA 0x40000000
static bool ut20_dma_map_fails;
static int ut20_dma_maps; /* mapped, not unmapped */
static mtl_iova_t ut20_dma_map(mtl_handle mt, const void* vaddr, size_t size) {
  (void)mt;
  (void)vaddr;
  (void)size;
  if (ut20_dma_map_fails) return MTL_BAD_IOVA;
  ut20_dma_maps++;
  return UT20_GPU_IOVA;
}
static int ut20_dma_unmap(mtl_handle mt, const void* vaddr, mtl_iova_t iova,
                          size_t size) {
  (void)mt;
  (void)vaddr;
  (void)size;
  if (iova == UT20_GPU_IOVA) ut20_dma_maps--;
  return 0;
}
#define mtl_dma_map ut20_dma_map
#define mtl_dma_unmap ut20_dma_unmap
/* Fake RX queues, so the own-callback tests run rvs_tasklet_handler() and
 * st20/st22_rx_update_source() without a device. */
#include "datapath/mt_queue.h"
static uint16_t ut20_rxq_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts,
                               const uint16_t nb_pkts);
#define mt_rxq_burst ut20_rxq_burst
#include "st2110/st_rx_video_api.c"
#include "st2110/st_rx_video_handle.c"
#include "st2110/st_rx_video_hdr_split.c"
#include "st2110/st_rx_video_session.c"
#include "st2110/st_rx_video_stats.c"
#undef mt_rxq_burst
#undef mt_dma_copy
#undef mt_dma_submit
#undef mt_dma_completed
#undef mt_dma_borrow_mbuf
#undef mt_dma_drop_mbuf
#undef mt_dma_full
#undef mt_dma_request_dev
#undef mt_rxq_get
#undef mt_rxq_put
/* Also compiled in, not just linked from libmtl: -DMTL_HAS_ASAN is scoped to the
 * lib target, so libmtl's mt_rte_zmalloc_socket() is the backtrace-tracking one
 * whose list head only mtl_init() ever initialises. Compiling rv_tp_init() here
 * takes the plain rte_zmalloc_socket() path instead, and keeps its alloc paired
 * with rv_tp_uinit()'s free. */
#include "session/st20_harness.h"
#include "st2110/st_rx_timing_parser.c"
#undef mtl_dma_map
#undef mtl_dma_unmap
#undef mt_dma_free_dev
#undef rte_ring_free
#undef rte_ring_create
#undef st_frame_trans_uinit
#undef mt_rte_free
#undef mt_rte_zmalloc_socket

/* ── geometry constants ───────────────────────────────────────────────── */

#define UT20_WIDTH 16
#define UT20_HEIGHT 2    /* default packets-per-frame */
#define UT20_LINESIZE 40 /* 16/2 * 5 */
#define UT20_PAYLOAD_PER_PKT UT20_LINESIZE
#define UT20_PKTS_PER_FRAME 2 /* default; kept as a back-compat constant */
#define UT20_FRAME_SIZE 80    /* UT20_LINESIZE * UT20_HEIGHT */
#define UT20_BITMAP_SIZE 1    /* 8 bits >= UT20_PKTS_PER_FRAME */

/* Upper bounds — used to size in-context storage at compile time. The
 * actual height/frame_size/bitmap_size used by a given context are set in
 * ut20_ctx_create_geom() and live in `s->ops.height` / `s->st20_*`. */
#define UT20_MAX_HEIGHT 32 /* max pkts/frame */
#define UT20_MAX_FRAME_SIZE (UT20_LINESIZE * UT20_MAX_HEIGHT)
#define UT20_MAX_BITMAP_SIZE ((UT20_MAX_HEIGHT + 7) / 8)
#define UT20_HDR_SPLIT_PLACES 16 /* payload places of the header split buffer */

/* Mbufs the fake DMA engine can hold borrowed at once. */
#define UT20_DMA_MAX_BORROWED 64

/* Copies complete only once submitted, and not at all while stalled. */
struct ut20_fake_dma {
  struct mtl_dma_lender_dev lender; /* first: the fakes get &lender */
  struct rte_mbuf* borrowed[UT20_DMA_MAX_BORROWED];
  uint16_t nb_queued;    /* copied, not submitted */
  uint16_t nb_submitted; /* submitted, not completed */
  bool stalled;
  uint64_t copies;
  uint64_t polls; /* completion polls */
};

/* Per-frame user-meta buffer, attached by ut20_ctx_enable_user_meta(). */
#define UT20_USER_META_SIZE 1024

#define UT20_FRAME_COUNT 2
#define UT20_FRAME_COUNT_MAX UT20_SPLIT_FRAMES

/* payload mbufs of the hdr split pool, at least UT20_SPLIT_FRAMES * UT20_SPLIT_PKTS */
#define UT20_HDR_SPLIT_MBUFS 192

/* ── opaque context ───────────────────────────────────────────────────── */

/* a fake rx queue: mt_rxq_burst() takes the packets ut20_rxq_push() left on its ring */
struct ut20_rxq {
  struct mt_rxq_entry entry; /* first: the session holds &entry */
  struct rte_ring* ring;     /* NULL: the queue never has packets */
};

#define UT20_MAX_ORDER 64

struct ut20_test_ctx {
  struct mtl_main_impl impl;
  struct st_rx_video_sessions_mgr mgr;
  struct st_rx_video_session_impl session;

  struct st_frame_trans frames[UT20_FRAME_COUNT_MAX];
  uint8_t frame_storage[UT20_FRAME_COUNT][UT20_MAX_FRAME_SIZE];
  uint8_t bitmaps[ST_VIDEO_RX_REC_NUM_OFO][UT20_MAX_BITMAP_SIZE];
  uint8_t user_meta_storage[UT20_FRAME_COUNT][UT20_USER_META_SIZE];

  bool hold_frames;
  void* last_frame;
  struct mt_hdr_split_pool* hdr_split_pool;
  struct mt_rx_queue hdr_split_queue;
  struct mtl_gpu* gpu; /* ut20_ctx_use_gpu() */
  struct st20_ext_frame split_ext_frame;
  uint32_t split_linesize; /* ops.linesize of the next ut20_ctx_split_st2110_init() */
  struct mt_ptp_impl ptp_storage;
  uint64_t last_timestamp_first_pkt;
  enum st_rx_tp_compliant last_tp_compliant;
  uint32_t last_tp_pkts_cnt;
  int32_t last_tp_rtp_offset;
  int32_t last_tp_rtp_ts_delta;
  char last_tp_failed_cause[64];
  struct ut20_fake_dma dma;            /* only used after ut20_ctx_enable_dma() */
  struct st22_rx_video_info st22_info; /* only used after ut20_ctx_enable_st22() */
  uint64_t st22_frames_ready;
  size_t st22_last_frame_size;
  struct st20_ext_frame query_ext_frame;
  uint8_t ext_frame_storage[UT20_MAX_FRAME_SIZE];
  struct st20_ext_frame ext_frames[UT20_FRAME_COUNT];
  struct mtl_dma_lender_dev idle_dma_dev;
  int uframe_refuse_row;
  bool refuse_incomplete;
  bool rv_attached; /* session resources are rv_attach()'s, not the ctx storage */

  bool log_deliveries;
  int nb_deliveries;
  struct ut20_delivery deliveries[UT20_MAX_DELIVERIES];
  int nb_slice_events;
  struct ut20_slice_event slice_events[UT20_MAX_EVENTS];
  int nb_uframe_events;
  struct ut20_uframe_event uframe_events[UT20_MAX_EVENTS];
  uint64_t st22_frame_hash;
  struct st_rx_video_slot_slice_info slice_infos[ST_VIDEO_RX_REC_NUM_OFO];
  struct rte_ring* pkt_ring;
  struct rte_mbuf_ext_shared_info hdr_split_shinfo[UT20_HDR_SPLIT_PLACES];
  struct ut20_rxq rxq[MTL_SESSION_PORT_MAX];
  char order[UT20_MAX_ORDER + 1]; /* 'F' frame ready, 'V' vsync, in call order */
  int notify_detected_ret;
  struct st20_detect_reply detect_reply;
};

#include "st2110/experimental/st20_redundant_combined_rx.h"

/* ── fake DMA engine ──────────────────────────────────────────────────── */

int ut20_dma_copy(struct mtl_dma_lender_dev* dev, rte_iova_t dst, rte_iova_t src,
                  uint32_t length) {
  (void)dst;
  (void)src;
  (void)length;
  struct ut20_fake_dma* dma = (struct ut20_fake_dma*)dev;
  dma->nb_queued++;
  dma->copies++;
  return 0;
}

int ut20_dma_submit(struct mtl_dma_lender_dev* dev) {
  struct ut20_fake_dma* dma = (struct ut20_fake_dma*)dev;
  dma->nb_submitted += dma->nb_queued;
  dma->nb_queued = 0;
  return 0;
}

uint16_t ut20_dma_completed(struct mtl_dma_lender_dev* dev, uint16_t nb_cpls,
                            uint16_t* last_idx, bool* has_error) {
  (void)last_idx;
  (void)has_error;
  struct ut20_fake_dma* dma = (struct ut20_fake_dma*)dev;
  dma->polls++;
  if (dma->stalled) return 0;
  uint16_t n = RTE_MIN(nb_cpls, dma->nb_submitted);
  dma->nb_submitted -= n;
  return n;
}

int ut20_dma_borrow_mbuf(struct mtl_dma_lender_dev* dev, struct rte_mbuf* mbuf) {
  if (dev->nb_borrowed >= UT20_DMA_MAX_BORROWED) return -ENOSPC;
  ((struct ut20_fake_dma*)dev)->borrowed[dev->nb_borrowed++] = mbuf;
  rte_mbuf_refcnt_update(mbuf, 1);
  return 0;
}

int ut20_dma_drop_mbuf(struct mtl_dma_lender_dev* dev, uint16_t nb_mbuf) {
  struct ut20_fake_dma* dma = (struct ut20_fake_dma*)dev;
  nb_mbuf = RTE_MIN(nb_mbuf, dev->nb_borrowed);
  for (uint16_t i = 0; i < nb_mbuf; i++) rte_pktmbuf_free(dma->borrowed[i]);
  dev->nb_borrowed -= nb_mbuf;
  memmove(dma->borrowed, &dma->borrowed[nb_mbuf],
          dev->nb_borrowed * sizeof(dma->borrowed[0]));
  return 0;
}

bool ut20_dma_full(struct mtl_dma_lender_dev* dev) {
  return dev->nb_borrowed >= UT20_DMA_MAX_BORROWED;
}

static int ut20_dma_requests;

static struct mtl_dma_lender_dev* ut20_dma_request_dev(struct mtl_main_impl* impl,
                                                       struct mt_dma_request_req* req) {
  (void)impl;
  (void)req;
  ut20_dma_requests++;
  if (!ut20_fault_dma_grant) return NULL;
  ut_res_take(UT_RES_DMA, &ut20_fault_dma);
  return &ut20_fault_dma;
}

/* ── PTP time stub ────────────────────────────────────────────────────── */

static uint64_t ut20_ptp_time(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)port;
  impl->ptp_usync += 1000;
  return impl->ptp_usync;
}

/* ── frame-ready callback ─────────────────────────────────────────────── */

static void ut20_release_frame(ut20_test_ctx* ctx, void* frame) {
  struct st_rx_video_session_impl* s = &ctx->session;
  if (!s->st20_frames) return;
  for (int i = 0; i < s->st20_frames_cnt; i++) {
    if (s->st20_frames[i].addr == frame) {
      rte_atomic32_dec(&s->st20_frames[i].refcnt);
      return;
    }
  }
}

static void ut20_log_delivery(ut20_test_ctx* ctx, void* frame,
                              const struct st20_rx_frame_meta* meta) {
  const struct st_rx_video_session_impl* s = &ctx->session;
  if (ctx->nb_deliveries >= UT20_MAX_DELIVERIES) return;
  struct ut20_delivery* d = &ctx->deliveries[ctx->nb_deliveries++];
  d->status = meta->status;
  d->timestamp = meta->timestamp;
  d->rtp_timestamp = meta->rtp_timestamp;
  d->frame_total_size = meta->frame_total_size;
  d->uframe_total_size = meta->uframe_total_size;
  d->frame_recv_size = meta->frame_recv_size;
  d->second_field = meta->second_field;
  d->pkts_total = meta->pkts_total;
  d->pkts_recv[0] = meta->pkts_recv[0];
  d->pkts_recv[1] = meta->pkts_recv[1];
  d->user_meta_size = meta->user_meta_size;
  if (meta->user_meta)
    memcpy(d->user_meta, meta->user_meta,
           RTE_MIN(meta->user_meta_size, sizeof(d->user_meta)));
  /* a slotted frame has headers between the pixels, ut20_hdr_split_payload() reads it */
  if (s->is_hdr_split) return;
  size_t n = RTE_MIN(s->st20_fb_size, sizeof(d->bytes));
  memcpy(d->bytes, frame, n);
  /* the next frame in this buffer starts from zeros, as a recycled RX frame does */
  memset(frame, 0, n);
}

static void ut20_order_add(ut20_test_ctx* ctx, char event) {
  size_t n = strlen(ctx->order);
  if (n < UT20_MAX_ORDER) ctx->order[n] = event;
}

static int ut20_notify_frame_ready(void* priv, void* frame,
                                   struct st20_rx_frame_meta* meta) {
  ut20_test_ctx* ctx = priv;
  if (!ctx || !frame) return 0;
  ut20_order_add(ctx, 'F');
  if (ctx->refuse_incomplete && meta->status == ST_FRAME_STATUS_CORRUPTED) {
    ut20_release_frame(ctx, frame);
    return -1;
  }
  if (ctx->log_deliveries) ut20_log_delivery(ctx, frame, meta);
  ctx->last_frame = frame;
  ctx->last_timestamp_first_pkt = meta->timestamp_first_pkt;
  if (meta->tp[MTL_SESSION_PORT_P]) {
    ctx->last_tp_compliant = meta->tp[MTL_SESSION_PORT_P]->compliant;
    ctx->last_tp_pkts_cnt = meta->tp[MTL_SESSION_PORT_P]->pkts_cnt;
    ctx->last_tp_rtp_offset = meta->tp[MTL_SESSION_PORT_P]->rtp_offset;
    ctx->last_tp_rtp_ts_delta = meta->tp[MTL_SESSION_PORT_P]->rtp_ts_delta;
    snprintf(ctx->last_tp_failed_cause, sizeof(ctx->last_tp_failed_cause), "%s",
             meta->tp[MTL_SESSION_PORT_P]->failed_cause);
  }
  if (!ctx->hold_frames) ut20_release_frame(ctx, frame);
  return 0;
}

/* ── init (delegates to common) ───────────────────────────────────────── */

int ut20_init(void) {
  return ut_eal_init();
}

/* ── context create / destroy ─────────────────────────────────────────── */

ut20_test_ctx* ut20_ctx_create(int num_port) {
  return ut20_ctx_create_geom(num_port, UT20_HEIGHT);
}

ut20_test_ctx* ut20_ctx_create_geom(int num_port, int pkts_per_frame) {
  if (pkts_per_frame < 1 || pkts_per_frame > UT20_MAX_HEIGHT) return NULL;
  ut20_test_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  const int height = pkts_per_frame;
  const size_t frame_size = (size_t)UT20_LINESIZE * (size_t)height;
  const size_t bitmap_size = (size_t)((height + 7) / 8);

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.tsc_hz = rte_get_tsc_hz();
  ctx->impl.ptp_usync = 1000000;
  ctx->impl.ptp_usync_tsc = rte_get_tsc_cycles();
  for (int i = 0; i < MTL_PORT_MAX; i++) {
    ctx->impl.inf[i].parent = &ctx->impl;
    ctx->impl.inf[i].port = i;
    ctx->impl.inf[i].ptp_get_time_fn = ut20_ptp_time;
  }

  ctx->mgr.parent = &ctx->impl;
  ctx->mgr.idx = 0;

  for (int i = 0; i < UT20_FRAME_COUNT; i++) {
    memset(&ctx->frames[i], 0, sizeof(ctx->frames[i]));
    ctx->frames[i].idx = i;
    ctx->frames[i].addr = ctx->frame_storage[i];
    rte_atomic32_set(&ctx->frames[i].refcnt, 0);
  }

  struct st_rx_video_session_impl* s = &ctx->session;
  s->impl = &ctx->impl;
  s->parent = &ctx->mgr;
  s->idx = 0;
  s->socket_id = rte_socket_id();
  s->attached = true;

  s->ops.type = ST20_TYPE_FRAME_LEVEL;
  s->ops.num_port = num_port;
  s->ops.width = UT20_WIDTH;
  s->ops.height = (uint32_t)height;
  s->ops.fps = ST_FPS_P30;
  s->ops.fmt = ST20_FMT_YUV_422_10BIT;
  s->ops.interlaced = false;
  s->ops.payload_type = 0;
  s->ops.ssrc = 0;
  s->ops.framebuff_cnt = UT20_FRAME_COUNT;
  s->ops.notify_frame_ready = ut20_notify_frame_ready;
  s->ops.priv = ctx;
  s->ops.name = "ut20_test";

  s->st20_pg.fmt = ST20_FMT_YUV_422_10BIT;
  s->st20_pg.size = 5;
  s->st20_pg.coverage = 2;
  s->st20_pg.name = "YUV422P10LE";

  s->st20_linesize = UT20_LINESIZE;
  s->st20_bytes_in_line = UT20_LINESIZE;
  s->st20_frame_size = frame_size;
  s->st20_fb_size = frame_size;
  s->st20_frame_bitmap_size = bitmap_size;
  s->st20_uframe_size = 0;

  s->st20_frames = ctx->frames;
  s->st20_frames_cnt = UT20_FRAME_COUNT;

  s->frame_time = 33333333.0;
  s->frame_time_sampling = 3003.0;

  s->slot_max = (num_port > 1) ? 2 : 1;
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++) {
    s->slots[i].frame_bitmap = ctx->bitmaps[i];
    s->slots[i].idx = i;
  }

  s->dma_dev = NULL;
  s->enable_timing_parser = false;
  s->st22_info = NULL;

  s->port_maps[MTL_SESSION_PORT_P] = MTL_PORT_P;
  s->port_maps[MTL_SESSION_PORT_R] = MTL_PORT_R;

  rv_session_reset(s, true);
  return ctx;
}

void ut20_ctx_destroy(ut20_test_ctx* ctx) {
  if (!ctx) return;
  /* ASan is preloaded in this suite, so the tp allocation must be released. */
  if (ctx->rv_attached)
    rv_uinit(&ctx->impl, &ctx->session);
  else
    rv_tp_uinit(&ctx->session);
  if (ctx->hdr_split_pool) mt_hdr_split_pool_free(ctx->hdr_split_pool);
  ctx->session.hdr_split_info.slots_kept = false;
  rv_hdr_split_uinit(&ctx->session);
  if (ctx->gpu) ut_gpu_uninit(ctx->gpu);
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    ut20_ctx_disable_rtcp_rx(ctx, (enum mtl_session_port)i);
  ut20_dma_drop_mbuf(&ctx->dma.lender, ctx->dma.lender.nb_borrowed);
  /* Drain any held refcnts so destroy-while-holding is safe. */
  for (int i = 0; i < UT20_FRAME_COUNT_MAX; i++) {
    rte_atomic32_set(&ctx->frames[i].refcnt, 0);
  }
  if (ctx->session.rtps_ring) {
    void* deq = NULL;
    while (rte_ring_sc_dequeue(ctx->session.rtps_ring, &deq) == 0) {
      rte_pktmbuf_free((struct rte_mbuf*)deq);
    }
    rte_ring_free(ctx->session.rtps_ring);
    ctx->session.rtps_ring = NULL;
  }
  if (ctx->pkt_ring) {
    ut_ring_drain(ctx->pkt_ring);
    ctx->session.pkt_lcore_ring = NULL;
    rte_ring_free(ctx->pkt_ring);
  }
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    if (!ctx->rxq[i].ring) continue;
    ut_ring_drain(ctx->rxq[i].ring);
    rte_ring_free(ctx->rxq[i].ring);
  }
  free(ctx);
}

/* ── mbuf builder ─────────────────────────────────────────────────────── */

static struct rte_mbuf* ut20_make_pkt(struct rte_mempool* pool, const struct ut20_pkt* p);

/* ut20_make_pkt() with an all-zero payload */
static struct rte_mbuf* make_video_pkt_zero(const struct ut20_pkt* p) {
  struct rte_mbuf* m = ut20_make_pkt(ut_pool(), p);
  if (!m) return NULL;
  size_t hdr = sizeof(struct st_rfc4175_video_hdr);
  if (p->row_offset & ST20_SRD_OFFSET_CONTINUATION)
    hdr += sizeof(struct st20_rfc4175_extra_rtp_hdr);
  memset(rte_pktmbuf_mtod_offset(m, uint8_t*, hdr), 0, m->data_len - hdr);
  return m;
}

static struct rte_mbuf* make_video_mbuf_full(uint32_t seq, uint32_t ts, uint16_t line_num,
                                             uint16_t line_offset, uint16_t line_length,
                                             uint8_t pt, uint32_t ssrc) {
  struct ut20_pkt p = {.pt = pt,
                       .ssrc = ssrc,
                       .seq = seq,
                       .ts = ts,
                       .row_number = line_num,
                       .row_offset = line_offset,
                       .row_length = line_length};
  return make_video_pkt_zero(&p);
}

static struct rte_mbuf* make_video_mbuf(uint32_t seq, uint32_t ts, uint16_t line_num,
                                        uint16_t line_offset, uint16_t line_length) {
  return make_video_mbuf_full(seq, ts, line_num, line_offset, line_length, 0, 0);
}

static struct rte_mbuf* make_video_continuation_mbuf(uint32_t seq, uint32_t ts,
                                                     uint16_t line_num,
                                                     uint16_t line_offset,
                                                     uint16_t line1_length,
                                                     uint16_t line2_length) {
  struct ut20_pkt p = {.seq = seq,
                       .ts = ts,
                       .row_number = line_num,
                       .row_offset = line_offset | ST20_SRD_OFFSET_CONTINUATION,
                       .row_length = line1_length,
                       .row2_length = line2_length};
  return make_video_pkt_zero(&p);
}

/* ── pkt_idx → line/offset mapping ────────────────────────────────────── */

static void pkt_idx_to_line(int pkt_idx, uint16_t* line_num, uint16_t* line_offset,
                            uint16_t* line_length) {
  *line_num = (uint16_t)pkt_idx;
  *line_offset = 0;
  *line_length = UT20_PAYLOAD_PER_PKT;
}

/* ── feed functions ───────────────────────────────────────────────────── */

static int feed_pkt_fill(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                         uint16_t line_offset, uint16_t line_length,
                         enum mtl_session_port port, uint8_t fill) {
  struct rte_mbuf* m = make_video_mbuf(seq, ts, line_num, line_offset, line_length);
  if (!m) return -1;
  memset(rte_pktmbuf_mtod_offset(m, uint8_t*, sizeof(struct st_rfc4175_video_hdr)), fill,
         line_length);
  int rc = rv_handle_st20_pkt(&ctx->session, m, port, true);
  rte_pktmbuf_free(m);
  return rc;
}

int ut20_feed_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                  uint16_t line_offset, uint16_t line_length,
                  enum mtl_session_port port) {
  return feed_pkt_fill(ctx, seq, ts, line_num, line_offset, line_length, port, 0);
}

void ut20_ctx_enable_user_meta(ut20_test_ctx* ctx) {
  for (int i = 0; i < UT20_FRAME_COUNT; i++) {
    ctx->frames[i].user_meta = ctx->user_meta_storage[i];
    ctx->frames[i].user_meta_buffer_size = UT20_USER_META_SIZE;
    ctx->frames[i].user_meta_data_size = 0;
  }
}

int ut20_feed_user_meta_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                            uint16_t meta_len, uint16_t data_len,
                            enum mtl_session_port port) {
  struct rte_mbuf* m = make_video_mbuf(seq, ts, 0, 0, 0);
  if (!m) return -1;
  /* declare the meta length on the wire, independently of what the mbuf carries */
  size_t hdr_offset =
      sizeof(struct st_rfc4175_video_hdr) - sizeof(struct st20_rfc4175_rtp_hdr);
  struct st20_rfc4175_rtp_hdr* rtp =
      rte_pktmbuf_mtod_offset(m, struct st20_rfc4175_rtp_hdr*, hdr_offset);
  rtp->row_length = htons(meta_len | ST20_LEN_USER_META);
  m->data_len = data_len;
  m->pkt_len = data_len;
  int rc = rv_handle_st20_pkt(&ctx->session, m, port, true);
  rte_pktmbuf_free(m);
  return rc;
}

int ut20_feed_continuation_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                               uint16_t line_num, uint16_t line_offset,
                               uint16_t line1_length, uint16_t line2_length,
                               enum mtl_session_port port) {
  struct rte_mbuf* m = make_video_continuation_mbuf(seq, ts, line_num, line_offset,
                                                    line1_length, line2_length);
  if (!m) return -1;
  int rc = rv_handle_st20_pkt(&ctx->session, m, port, true);
  rte_pktmbuf_free(m);
  return rc;
}

int ut20_feed_frame_pkt_fill(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                             enum mtl_session_port port, uint8_t fill) {
  uint32_t seq = ts * (uint32_t)ctx->session.ops.height + (uint32_t)pkt_idx;
  uint16_t ln, lo, ll;
  pkt_idx_to_line(pkt_idx, &ln, &lo, &ll);
  return feed_pkt_fill(ctx, seq, ts, ln, lo, ll, port, fill);
}

int ut20_feed_frame_pkt(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                        enum mtl_session_port port) {
  return ut20_feed_frame_pkt_fill(ctx, pkt_idx, ts, port, 0);
}

static int feed_frame_pkt_dynfield_ts(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                                      enum mtl_session_port port, uint64_t hw_raw_ns,
                                      bool ts_valid) {
  uint32_t seq = ts * (uint32_t)ctx->session.ops.height + (uint32_t)pkt_idx;
  uint16_t ln, lo, ll;
  pkt_idx_to_line(pkt_idx, &ln, &lo, &ll);
  struct rte_mbuf* m = make_video_mbuf(seq, ts, ln, lo, ll);
  if (!m) return -1;
  ut_mbuf_set_hw_timestamp(m, ctx->impl.dynfield_offset, hw_raw_ns);
  if (!ts_valid) m->ol_flags &= ~ut_hw_rx_timestamp_flag();
  int rc = rv_handle_st20_pkt(&ctx->session, m, port, true);
  rte_pktmbuf_free(m);
  return rc;
}

int ut20_feed_frame_pkt_hw_ts(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                              enum mtl_session_port port, uint64_t hw_raw_ns) {
  return feed_frame_pkt_dynfield_ts(ctx, pkt_idx, ts, port, hw_raw_ns, true);
}

int ut20_feed_frame_pkt_stale_hw_ts(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                                    enum mtl_session_port port, uint64_t hw_raw_ns) {
  return feed_frame_pkt_dynfield_ts(ctx, pkt_idx, ts, port, hw_raw_ns, false);
}

int ut20_feed_frame_pkt_seq(ut20_test_ctx* ctx, int pkt_idx, uint32_t seq, uint32_t ts,
                            enum mtl_session_port port) {
  uint16_t ln, lo, ll;
  pkt_idx_to_line(pkt_idx, &ln, &lo, &ll);
  return ut20_feed_pkt(ctx, seq, ts, ln, lo, ll, port);
}

void ut20_feed_full_frame(ut20_test_ctx* ctx, uint32_t ts, enum mtl_session_port port) {
  const int n = (int)ctx->session.ops.height;
  for (int i = 0; i < n; i++) {
    ut20_feed_frame_pkt(ctx, i, ts, port);
  }
}

static int ut20_notify_rtp_ready(void* priv) {
  (void)priv;
  return 0;
}

void ut20_ctx_enable_rtp(ut20_test_ctx* ctx) {
  struct st_rx_video_session_impl* s = &ctx->session;
  char ring_name[32];
  snprintf(ring_name, sizeof(ring_name), "ut20_rtp_%p", (void*)ctx);
  s->rtps_ring =
      rte_ring_create(ring_name, 128, s->socket_id, RING_F_SP_ENQ | RING_F_SC_DEQ);
  s->ops.type = ST20_TYPE_RTP_LEVEL;
  s->ops.notify_rtp_ready = ut20_notify_rtp_ready;
}

int ut20_feed_rtp_pkt(ut20_test_ctx* ctx, int pkt_idx, uint32_t seq, uint32_t ts,
                      enum mtl_session_port port) {
  uint16_t ln, lo, ll;
  pkt_idx_to_line(pkt_idx, &ln, &lo, &ll);
  struct rte_mbuf* m = make_video_mbuf(seq, ts, ln, lo, ll);
  if (!m) return -1;
  int rc = rv_handle_rtp_pkt(&ctx->session, m, port, true);
  /* drain whatever the handler enqueued so the ring never fills */
  void* deq = NULL;
  while (rte_ring_sc_dequeue(ctx->session.rtps_ring, &deq) == 0) {
    rte_pktmbuf_free((struct rte_mbuf*)deq);
  }
  rte_pktmbuf_free(m);
  return rc;
}

/* ── user frame callbacks ─────────────────────────────────────────────── */

static int ut20_uframe_pg(void* priv, void* frame, struct st20_rx_uframe_pg_meta* meta) {
  ut20_test_ctx* ctx = priv;
  (void)frame;
  if (ctx->nb_uframe_events < UT20_MAX_EVENTS) {
    struct ut20_uframe_event* e = &ctx->uframe_events[ctx->nb_uframe_events++];
    e->row_number = meta->row_number;
    e->row_offset = meta->row_offset;
    e->row_length = meta->row_length;
    e->pg_cnt = meta->pg_cnt;
    e->timestamp = meta->timestamp;
    e->first_byte = *(const uint8_t*)meta->payload;
  }
  return (int)meta->row_number == ctx->uframe_refuse_row ? -EBUSY : 0;
}

void ut20_ctx_enable_uframe(ut20_test_ctx* ctx, int refuse_row) {
  ctx->uframe_refuse_row = refuse_row;
  ctx->session.ops.uframe_pg_callback = ut20_uframe_pg;
  ctx->session.st20_uframe_size = ctx->session.st20_frame_size;
}

void ut20_ctx_refuse_incomplete_frames(ut20_test_ctx* ctx) {
  ctx->refuse_incomplete = true;
  ctx->session.ops.flags |= ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
}

void ut20_ctx_set_rx_ops(ut20_test_ctx* ctx, const struct st20_rx_ops* ops) {
  struct st_rx_video_session_impl* s = &ctx->session;
  s->ops.flags = ops->flags;
  s->ops.priv = ops->priv;
  s->ops.notify_frame_ready = ops->notify_frame_ready;
  s->ops.uframe_pg_callback = ops->uframe_pg_callback;
  s->st20_uframe_size = ops->uframe_size;
}

int ut20_put_framebuff(ut20_test_ctx* ctx, void* frame) {
  return rv_api_put_framebuff(&ctx->session, frame);
}

int ut20_free_frames(const ut20_test_ctx* ctx) {
  int free_cnt = 0;
  for (int i = 0; i < UT20_FRAME_COUNT; i++)
    free_cnt += rte_atomic32_read(&ctx->frames[i].refcnt) == 0;
  return free_cnt;
}

/* ── external frames ──────────────────────────────────────────────────── */

static int ut20_query_ext_frame(void* priv, struct st20_ext_frame* ext_frame,
                                struct st20_rx_frame_meta* meta) {
  ut20_test_ctx* ctx = priv;
  (void)meta;
  *ext_frame = ctx->query_ext_frame;
  return 0;
}

void ut20_ctx_enable_query_ext_frame(ut20_test_ctx* ctx, bool has_addr, uint64_t iova) {
  struct st_rx_video_session_impl* s = &ctx->session;
  ctx->query_ext_frame.buf_addr = has_addr ? ctx->ext_frame_storage : NULL;
  ctx->query_ext_frame.buf_iova = iova;
  ctx->query_ext_frame.buf_len = s->st20_fb_size;
  s->ops.query_ext_frame = ut20_query_ext_frame;
  s->ops.flags |= ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
}

void ut20_ctx_attach_idle_dma(ut20_test_ctx* ctx) {
  ctx->session.dma_dev = &ctx->idle_dma_dev;
}

int ut20_alloc_ext_frames(ut20_test_ctx* ctx, size_t buf_len) {
  struct st_rx_video_session_impl* s = &ctx->session;
  for (int i = 0; i < UT20_FRAME_COUNT; i++) {
    ctx->ext_frames[i].buf_addr = ctx->frame_storage[i];
    ctx->ext_frames[i].buf_iova = 0x1000 * (uint64_t)(i + 1);
    ctx->ext_frames[i].buf_len = buf_len;
  }
  s->ops.ext_frames = ctx->ext_frames;
  ctx->impl.pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;
  int ret = rv_frames_alloc(&ctx->impl, s);
  if (ret == 0) rv_frames_free(s);
  s->ops.ext_frames = NULL;
  s->st20_frames = ctx->frames;
  return ret;
}

int ut20_init_sw_dma_requests(ut20_test_ctx* ctx, bool gpu_frames) {
  struct st_rx_video_session_impl* s = &ctx->session;
  for (int i = 0; i < UT20_FRAME_COUNT; i++) {
    ctx->ext_frames[i].buf_addr = ctx->frame_storage[i];
    ctx->ext_frames[i].buf_iova = 0x1000 * (uint64_t)(i + 1);
    ctx->ext_frames[i].buf_len = s->st20_fb_size;
  }
  s->ops.ext_frames = ctx->ext_frames;
  s->ops.flags |= ST20_RX_FLAG_DMA_OFFLOAD;
  s->ops.gpu_direct_framebuffer_in_vram_device_address = gpu_frames;
  ctx->impl.pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;

  ut20_dma_requests = 0;
  int ret = rv_init_sw(&ctx->impl, &ctx->mgr, s, NULL);
  rv_uinit_sw(&ctx->impl, s);

  s->ops.ext_frames = NULL;
  s->st20_frames = ctx->frames;
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++)
    s->slots[i].frame_bitmap = ctx->bitmaps[i];
  return ret < 0 ? ret : ut20_dma_requests;
}

/* ── ST 2110-22 (codestream) mode ─────────────────────────────────────── */

static uint64_t ut20_fnv1a(const void* data, size_t len) {
  const uint8_t* p = data;
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < len; i++) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

static int ut20_st22_notify_frame_ready(void* priv, void* frame,
                                        struct st22_rx_frame_meta* meta) {
  ut20_test_ctx* ctx = priv;
  if (!ctx || !frame) return 0;
  ctx->st22_frames_ready++;
  ctx->st22_last_frame_size = meta->frame_total_size;
  ctx->st22_frame_hash = ut20_fnv1a(frame, meta->frame_total_size);
  if (!ctx->hold_frames) ut20_release_frame(ctx, frame);
  return 0;
}

void ut20_ctx_enable_st22(ut20_test_ctx* ctx) {
  struct st_rx_video_session_impl* s = &ctx->session;
  s->st22_info = &ctx->st22_info;
  ctx->st22_info.notify_frame_ready = ut20_st22_notify_frame_ready;
  s->st22_ops_flags = 0;
}

int ut20_ctx_attach_st22(ut20_test_ctx* ctx, bool interlaced, size_t framebuff_max_size) {
  struct st_rx_video_session_impl* s = &ctx->session;
  struct st20_rx_ops ops;
  struct st22_rx_ops st22_ops;

  ctx->impl.user_para.num_ports = 1;
  snprintf(ctx->impl.user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut20_port0");
  ctx->impl.pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;

  /* the st20 ops st22_rx_create() derives */
  memset(&ops, 0, sizeof(ops));
  ops.name = "ut22_test";
  ops.priv = ctx;
  ops.num_port = 1;
  snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut20_port0");
  ops.type = ST20_TYPE_FRAME_LEVEL;
  ops.width = 1920;
  ops.height = 1080;
  ops.fps = ST_FPS_P59_94;
  ops.interlaced = interlaced;
  ops.fmt = ST20_FMT_YUV_422_10BIT;
  ops.framebuff_cnt = UT20_FRAME_COUNT;

  memset(&st22_ops, 0, sizeof(st22_ops));
  st22_ops.flags = ST22_RX_FLAG_DISABLE_BOXES;
  st22_ops.framebuff_max_size = framebuff_max_size;
  st22_ops.notify_frame_ready = ut20_st22_notify_frame_ready;

  /* rv_attach()'s failure paths rte-free these, so none may be harness storage */
  s->st20_frames = NULL;
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++) {
    s->slots[i].frame_bitmap = NULL;
    s->slots[i].slice_info = NULL;
  }

  int ret = rv_attach(&ctx->impl, &ctx->mgr, s, &ops, &st22_ops);
  if (ret == 0) ctx->rv_attached = true;
  return ret;
}

/* the port the session finds its hdr split queue on */
static int ut20_hdr_split_port(ut20_test_ctx* ctx, uint16_t nb_rx_desc) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  if (!ctx->hdr_split_pool) {
    ctx->hdr_split_pool = mt_hdr_split_pool_create("ut20_hs", UT20_HDR_SPLIT_MBUFS, 1,
                                                   2048, (int)rte_socket_id());
    if (!ctx->hdr_split_pool) return -ENOMEM;
  }
  ctx->hdr_split_queue.hdr_split = ctx->hdr_split_pool;
  inf->rx_queues = &ctx->hdr_split_queue;
  inf->nb_rx_q = 1;
  inf->feature |= MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
  inf->nb_rx_desc = nb_rx_desc;
  return 0;
}

int ut20_attach_fault(ut20_test_ctx* ctx, const struct ut20_fault_case* c, int fail_at,
                      struct ut_res_count* count) {
  struct st_rx_video_session_impl* s = &ctx->session;
  struct st20_rx_ops ops;
  struct st22_rx_ops st22_ops;

  memset(&ops, 0, sizeof(ops));
  ops.name = "ut20_fault";
  ops.priv = ctx;
  ops.num_port = c->num_port;
  ctx->impl.user_para.num_ports = c->num_port;
  ctx->impl.pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;
  for (int i = 0; i < c->num_port; i++) {
    snprintf(ctx->impl.user_para.port[i], MTL_PORT_MAX_LEN, "ut20_port%d", i);
    snprintf(ops.port[i], MTL_PORT_MAX_LEN, "ut20_port%d", i);
  }
  ops.type = c->type;
  if (c->dma) ops.flags |= ST20_RX_FLAG_DMA_OFFLOAD;
  ops.rtp_ring_size = UT_RING_SIZE;
  ops.notify_rtp_ready = ut20_notify_rtp_ready;
  ops.framebuff_cnt = UT20_FRAME_COUNT;
  ops.notify_frame_ready = ut20_notify_frame_ready;
  ops.width = 1920;
  ops.height = 1080;
  ops.fps = ST_FPS_P59_94;
  ops.fmt = ST20_FMT_YUV_422_10BIT;
  if (c->split) {
    int port_ret = ut20_hdr_split_port(ctx, 64);
    if (port_ret < 0) return port_ret;
    ctx->impl.user_para.hdr_split_mode = c->split - 1;
    ops.flags |= ST20_RX_FLAG_HDR_SPLIT;
    ops.framebuff_cnt = UT20_SPLIT_FRAMES;
  }
  if (c->gpu) {
    ops.gpu_direct_framebuffer_in_vram_device_address = true;
    ops.gpu_context = ctx->gpu;
  }
  memset(&st22_ops, 0, sizeof(st22_ops));
  st22_ops.flags = ST22_RX_FLAG_DISABLE_BOXES;
  st22_ops.framebuff_max_size = 100000;
  st22_ops.notify_frame_ready = ut20_st22_notify_frame_ready;

  /* a new session in slot 0, as st20_rx_create() makes one */
  memset(s, 0, sizeof(*s));
  s->socket_id = (int)rte_socket_id();
  s->parent = &ctx->mgr;
  ctx->rv_attached = false;
  ut20_fault_dma_grant = c->dma;
  ut_fault_arm(fail_at);
  int ret = rv_attach(&ctx->impl, &ctx->mgr, s, &ops, c->st22 ? &st22_ops : NULL);
  if (ret == 0) rv_detach(&ctx->impl, &ctx->mgr, s);
  ut_fault_disarm(count);
  ut20_fault_dma_grant = false;
  return ret;
}

/* Build one RFC 9134 codestream packet. `payload`/`payload_length` are the
 * bytes right after the rtp hdr (boxes first, if any). A non-zero
 * `data_len_override` is written into mbuf->data_len verbatim, so a test can
 * declare a datagram shorter than the bytes it wrote (or shorter than the hdr,
 * as the kernel socket path can deliver). */
static struct rte_mbuf* make_st22_mbuf(uint32_t seq, uint32_t ts, uint32_t pkt_counter,
                                       bool marker, uint8_t interlaced,
                                       const void* payload, uint16_t payload_length,
                                       uint16_t data_len_override) {
  struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());
  if (!m) return NULL;

  size_t total = sizeof(struct st22_rfc9134_video_hdr) + payload_length;
  /* the buffer has to hold whatever data_len ends up claiming */
  size_t needed = (data_len_override > total) ? data_len_override : total;
  if (rte_pktmbuf_tailroom(m) < needed) {
    rte_pktmbuf_free(m);
    return NULL;
  }

  uint8_t* buf = rte_pktmbuf_mtod(m, uint8_t*);
  memset(buf, 0, total);

  size_t hdr_offset =
      sizeof(struct st22_rfc9134_video_hdr) - sizeof(struct st22_rfc9134_rtp_hdr);
  struct st22_rfc9134_rtp_hdr* rtp = (struct st22_rfc9134_rtp_hdr*)(buf + hdr_offset);

  rtp->base.version = 2;
  rtp->base.marker = marker ? 1 : 0;
  rtp->base.seq_number = htons((uint16_t)(seq & 0xFFFF));
  rtp->base.tmstamp = htonl(ts);
  rtp->interlaced = interlaced;
  /* P counter (11 bit) counts pkts in a sep unit, Sep counter (11 bit) the
   * sep units; the handler recombines them as p + sep * 2048 */
  uint32_t p_counter = pkt_counter % 2048;
  uint32_t sep_counter = pkt_counter / 2048;
  rtp->p_counter_lo = p_counter & 0xFF;
  rtp->p_counter_hi = (p_counter >> 8) & 0x7;
  rtp->sep_counter_lo = sep_counter & 0x1F;
  rtp->sep_counter_hi = (sep_counter >> 5) & 0x3F;

  if (payload && payload_length)
    memcpy(buf + sizeof(struct st22_rfc9134_video_hdr), payload, payload_length);

  m->data_len = data_len_override ? data_len_override : (uint16_t)total;
  m->pkt_len = m->data_len;
  m->next = NULL;
  return m;
}

int ut20_feed_st22_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                       uint32_t pkt_counter, bool marker, const void* payload,
                       uint16_t payload_length, enum mtl_session_port port) {
  uint8_t interlaced = ctx->session.ops.interlaced ? 0x2 : 0;
  struct rte_mbuf* m = make_st22_mbuf(seq, ts, pkt_counter, marker, interlaced, payload,
                                      payload_length, 0);
  if (!m) return -1;
  int rc = rv_handle_st22_pkt(&ctx->session, m, port, true);
  rte_pktmbuf_free(m);
  return rc;
}

int ut20_feed_st22_pkt_data_len(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                                const void* payload, uint16_t payload_length,
                                uint16_t data_len, enum mtl_session_port port) {
  struct rte_mbuf* m =
      make_st22_mbuf(seq, ts, 0, false, 0, payload, payload_length, data_len);
  if (!m) return -1;
  int rc = rv_handle_st22_pkt(&ctx->session, m, port, true);
  rte_pktmbuf_free(m);
  return rc;
}

uint16_t ut20_st22_hdr_len(void) {
  return (uint16_t)sizeof(struct st22_rfc9134_video_hdr);
}

uint16_t ut20_st22_build_boxes(void* buf, uint32_t jpvs_lbox, uint32_t colr_lbox) {
  struct st22_jpvs jpvs;
  struct st22_colr colr;

  memset(&jpvs, 0, sizeof(jpvs));
  jpvs.lbox = htonl(jpvs_lbox);
  memcpy(jpvs.tbox, "jpvs", 4);
  memset(&colr, 0, sizeof(colr));
  colr.lbox = htonl(colr_lbox);
  memcpy(colr.tbox, "colr", 4);

  memcpy(buf, &jpvs, sizeof(jpvs));
  memcpy((uint8_t*)buf + sizeof(jpvs), &colr, sizeof(colr));
  return (uint16_t)(sizeof(jpvs) + sizeof(colr));
}

int ut20_feed_pkt_pt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                     uint16_t line_offset, uint16_t line_length,
                     enum mtl_session_port port, uint8_t pt) {
  struct rte_mbuf* m =
      make_video_mbuf_full(seq, ts, line_num, line_offset, line_length, pt, 0);
  if (!m) return -1;
  int rc = rv_handle_st20_pkt(&ctx->session, m, port, true);
  rte_pktmbuf_free(m);
  return rc;
}

int ut20_feed_pkt_ssrc(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                       uint16_t line_offset, uint16_t line_length,
                       enum mtl_session_port port, uint32_t ssrc) {
  struct rte_mbuf* m =
      make_video_mbuf_full(seq, ts, line_num, line_offset, line_length, 0, ssrc);
  if (!m) return -1;
  int rc = rv_handle_st20_pkt(&ctx->session, m, port, true);
  rte_pktmbuf_free(m);
  return rc;
}

/* The ctx is set up field by field, not by rv_attach(), so select the burst function
 * here as attach does once the session is set up. */
static int ut20_burst(ut20_test_ctx* ctx, enum mtl_session_port port,
                      struct rte_mbuf** mbufs, uint16_t nb) {
  if (!ctx->rv_attached) rv_select_handle_burst(&ctx->session);
  return rv_burst(&ctx->session, port, mbufs, nb);
}

int ut20_burst_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                   uint16_t line_offset, uint16_t line_length, enum mtl_session_port port,
                   uint8_t pt, uint32_t ssrc) {
  struct rte_mbuf* m =
      make_video_mbuf_full(seq, ts, line_num, line_offset, line_length, pt, ssrc);
  if (!m) return -1;
  struct rte_mbuf* mbufs[1] = {m};
  int rc = ut20_burst(ctx, port, mbufs, 1);
  rte_pktmbuf_free(m);
  return rc;
}

int ut20_burst_frame_pkts(ut20_test_ctx* ctx, const int* pkt_idx, int nb, uint32_t ts,
                          enum mtl_session_port port) {
  if (nb <= 0) return -1;

  /* exactly nb entries, so a look-ahead which walks off the end of the burst is
   * a heap overflow ASan can see, not a read of an in-bounds spare slot */
  struct rte_mbuf** mbufs = calloc((size_t)nb, sizeof(struct rte_mbuf*));
  if (!mbufs) return -1;

  for (int i = 0; i < nb; i++) {
    uint16_t ln, lo, ll;
    uint32_t seq = ts * (uint32_t)ctx->session.ops.height + (uint32_t)pkt_idx[i];

    pkt_idx_to_line(pkt_idx[i], &ln, &lo, &ll);
    mbufs[i] = make_video_mbuf_full(seq, ts, ln, lo, ll, ctx->session.ops.payload_type,
                                    ctx->session.ops.ssrc);
    if (!mbufs[i]) {
      for (int j = 0; j < i; j++) rte_pktmbuf_free(mbufs[j]);
      free(mbufs);
      return -1;
    }
  }

  int rc = ut20_burst(ctx, port, mbufs, (uint16_t)nb);
  for (int i = 0; i < nb; i++) rte_pktmbuf_free(mbufs[i]);
  free(mbufs);
  return rc;
}

void* ut20_frame_memcpy(ut20_test_ctx* ctx, bool pkt_lcore, void* dst, const void* src,
                        size_t n) {
  bool has_pkt_lcore = ctx->session.has_pkt_lcore;
  ctx->session.has_pkt_lcore = pkt_lcore;
  void* ret = rv_frame_memcpy(&ctx->session, dst, src, n);
  ctx->session.has_pkt_lcore = has_pkt_lcore;
  return ret;
}

int ut20_burst_frame_pkt(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                         enum mtl_session_port port) {
  uint32_t seq = ts * (uint32_t)ctx->session.ops.height + (uint32_t)pkt_idx;
  uint16_t ln, lo, ll;
  pkt_idx_to_line(pkt_idx, &ln, &lo, &ll);
  return ut20_burst_pkt(ctx, seq, ts, ln, lo, ll, port, ctx->session.ops.payload_type,
                        ctx->session.ops.ssrc);
}

/* ── config setters ───────────────────────────────────────────────────── */

void ut20_ctx_set_pt(ut20_test_ctx* ctx, uint8_t pt) {
  ctx->session.ops.payload_type = pt;
}

void ut20_ctx_set_ssrc(ut20_test_ctx* ctx, uint32_t ssrc) {
  ctx->session.ops.ssrc = ssrc;
}

void ut20_ctx_set_linesize(ut20_test_ctx* ctx, uint32_t linesize) {
  ctx->session.ops.linesize = linesize;
  ctx->session.st20_linesize = linesize;
  ctx->session.st20_fb_size = linesize * ctx->session.ops.height;
}

void ut20_set_port_down(ut20_test_ctx* ctx, enum mtl_session_port port, bool down) {
  enum mtl_port phy = mt_port_logic2phy(ctx->session.port_maps, port);
  if (down)
    ctx->impl.inf[phy].status |= MT_IF_STAT_PORT_DOWN;
  else
    ctx->impl.inf[phy].status &= ~MT_IF_STAT_PORT_DOWN;
}

int ut20_start_pcap(ut20_test_ctx* ctx, uint32_t max_pkts, char* name, size_t name_len) {
  struct st_rx_video_session_impl* s = &ctx->session;
  int ret = rv_start_pcap(s, MTL_SESSION_PORT_P, max_pkts, false, NULL);

  if (!ret) snprintf(name, name_len, "%s", s->pcap[MTL_SESSION_PORT_P].file_name);
  return ret;
}

void ut20_stop_pcap(ut20_test_ctx* ctx) {
  rv_stop_pcap(&ctx->session, MTL_SESSION_PORT_P);
}

int ut20_ctx_set_fps(ut20_test_ctx* ctx, enum st_fps fps) {
  struct st_rx_video_session_impl* s = &ctx->session;
  struct st_fps_timing fps_tm;
  int ret = st_get_fps_timing(fps, &fps_tm);

  if (ret < 0) return ret;
  s->ops.fps = fps;
  s->frame_time = (double)NS_PER_S * fps_tm.den / fps_tm.mul;
  s->frame_time_sampling = (double)fps_tm.sampling_clock_rate * fps_tm.den / fps_tm.mul;
  return 0;
}

int ut20_ctx_enable_timing_parser(ut20_test_ctx* ctx, bool interlaced) {
  struct st_rx_video_session_impl* s = &ctx->session;

  s->ops.interlaced = interlaced;
  /* rv_tp_init() derives trs and every pass threshold from this; production fills
   * it from the packet detector, which the direct-feed harness never runs. */
  if (!s->detector.pkt_per_frame) s->detector.pkt_per_frame = (int)s->ops.height;
  s->enable_timing_parser = true;
  s->enable_timing_parser_meta = true;
  ctx->last_tp_compliant = ST_RX_TP_COMPLIANT_MAX;
  ctx->last_tp_failed_cause[0] = '\0';
  return rv_tp_init(&ctx->impl, s);
}

void ut20_ctx_enable_hw_timestamp(ut20_test_ctx* ctx, enum mtl_session_port port) {
  enum mtl_port phy = mt_port_logic2phy(ctx->session.port_maps, port);
  ctx->impl.dynfield_offset = ut_register_hw_rx_timestamp();
  ctx->impl.dyn_rx_timestamp_flag = ut_hw_rx_timestamp_flag();
  ctx->ptp_storage.coefficient = 1.0;
  ctx->ptp_storage.last_sync_ts = 0;
  ctx->impl.ptp[phy] = &ctx->ptp_storage;
  ctx->impl.inf[phy].feature |= MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP;
}

void ut20_ctx_enable_timing_parser_stat(ut20_test_ctx* ctx) {
  ctx->session.enable_timing_parser_stat = true;
}

void ut20_tp_stat_add_frame(ut20_test_ctx* ctx, enum mtl_session_port port,
                            int32_t vrx_min, int32_t vrx_max, int32_t ipt_min,
                            int32_t ipt_max) {
  struct st_rx_video_session_impl* s = &ctx->session;
  struct st_rv_tp_slot slot;

  rv_tp_slot_init(&slot);
  slot.meta.vrx_min = vrx_min;
  slot.meta.vrx_max = vrx_max;
  slot.meta.ipt_min = ipt_min;
  slot.meta.ipt_max = ipt_max;
  slot.meta.pkts_cnt = 1;
  rv_tp_slot_parse_result(s, port, &slot, false);
}

int32_t ut20_tp_stat_vrx_max(const ut20_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.tp->stat[port].slot.meta.vrx_max;
}

int32_t ut20_tp_stat_ipt_max(const ut20_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.tp->stat[port].slot.meta.ipt_max;
}

void ut20_ctx_set_ptp_no_timesync_delta(ut20_test_ctx* ctx, int64_t delta) {
  ctx->ptp_storage.no_timesync_delta = delta;
}

uint64_t ut20_last_timestamp_first_pkt(const ut20_test_ctx* ctx) {
  return ctx->last_timestamp_first_pkt;
}

enum st_rx_tp_compliant ut20_last_tp_compliant(const ut20_test_ctx* ctx) {
  return ctx->last_tp_compliant;
}

const char* ut20_last_tp_failed_cause(const ut20_test_ctx* ctx) {
  return ctx->last_tp_failed_cause;
}

uint32_t ut20_last_tp_pkts_cnt(const ut20_test_ctx* ctx) {
  return ctx->last_tp_pkts_cnt;
}

int32_t ut20_last_tp_rtp_offset(const ut20_test_ctx* ctx) {
  return ctx->last_tp_rtp_offset;
}

int32_t ut20_last_tp_rtp_ts_delta(const ut20_test_ctx* ctx) {
  return ctx->last_tp_rtp_ts_delta;
}

void ut20_ctx_set_rx_burst(ut20_test_ctx* ctx, uint16_t succ_burst_cnt, bool continuous) {
  ctx->session.cur_succ_burst_cnt = succ_burst_cnt;
  ctx->session.in_continuous_burst[MTL_SESSION_PORT_P] = continuous;
}

/* ── stat accessors ───────────────────────────────────────────────────── */

uint64_t ut20_stat_received(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_received;
}

uint64_t ut20_stat_redundant(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_redundant;
}

uint64_t ut20_stat_lost_pkts(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_lost_packets;
}

uint64_t ut20_stat_port_reordered(const ut20_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].reordered_packets;
}

uint64_t ut20_stat_port_lost(const ut20_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].lost_packets;
}

uint64_t ut20_stat_no_slot(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_no_slot;
}

uint64_t ut20_stat_slot_get_frame_fail(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_slot_get_frame_fail;
}

uint64_t ut20_stat_slot_query_ext_fail(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_slot_query_ext_fail;
}

void ut20_set_hold_frames(ut20_test_ctx* ctx, bool hold) {
  bool was_holding = ctx->hold_frames;
  ctx->hold_frames = hold;
  if (was_holding && !hold) {
    for (int i = 0; i < UT20_FRAME_COUNT; i++) {
      rte_atomic32_set(&ctx->frames[i].refcnt, 0);
    }
  }
}

void ut20_bump_pkts_no_slot_past_ts(ut20_test_ctx* ctx, uint64_t n) {
  ctx->session.port_user_stats.stat_pkts_no_slot += n;
}

uint64_t ut20_stat_pkts_pool_empty(const ut20_test_ctx* ctx) {
  return ctx->session.stat_pkts_pool_empty;
}

void ut20_invoke_rv_stat(ut20_test_ctx* ctx) {
  struct rv_stat_dump dump;

  rv_stat_collect(&ctx->mgr, &ctx->session, &dump);
  rv_stat_log(&dump);
}

/* ── periodic stats dump ──────────────────────────────────────────────── */

static struct ut20_test_ctx* ut20_stat_ctx;
static int ut20_stat_lines;
static int ut20_stat_locked_lines;
static char ut20_stat_log_buf[8192];
static size_t ut20_stat_log_len;

static void ut20_stat_log_printer(enum mtl_log_level level, const char* format, ...) {
  size_t room = sizeof(ut20_stat_log_buf) - ut20_stat_log_len;
  va_list args;
  int n;

  (void)level;
  if (rte_spinlock_is_locked(&ut20_stat_ctx->mgr.mutex[0])) ut20_stat_locked_lines++;
  ut20_stat_lines++;
  va_start(args, format);
  n = vsnprintf(ut20_stat_log_buf + ut20_stat_log_len, room, format, args);
  va_end(args);
  if (n > 0) ut20_stat_log_len += RTE_MIN((size_t)n, room - 1);
}

int ut20_run_sessions_stat(ut20_test_ctx* ctx, int* locked_lines) {
  ctx->mgr.sessions[0] = &ctx->session;
  ctx->mgr.max_idx = 1;
  ut20_stat_ctx = ctx;
  ut20_stat_lines = 0;
  ut20_stat_locked_lines = 0;
  ut20_stat_log_len = 0;
  ut20_stat_log_buf[0] = '\0';
  mtl_set_log_printer(ut20_stat_log_printer);
  rv_sessions_stat(&ctx->mgr);
  mtl_set_log_printer(NULL);
  ut20_stat_ctx = NULL;
  *locked_lines = ut20_stat_locked_lines;
  return ut20_stat_lines;
}

const char* ut20_stat_log(void) {
  return ut20_stat_log_buf;
}

void ut20_set_stat_pkts_received(ut20_test_ctx* ctx, uint64_t pkts) {
  ctx->session.port_user_stats.common.stat_pkts_received = pkts;
}

uint64_t ut20_stat_snapshot_pkts_received(const ut20_test_ctx* ctx) {
  return ctx->session.stat_snapshot.common.stat_pkts_received;
}

uint64_t ut20_stat_idx_oo_bitmap(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_idx_oo_bitmap;
}

uint64_t ut20_stat_frames_incomplete(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_frames_incomplete;
}

void ut20_ctx_enable_dma(ut20_test_ctx* ctx) {
  ctx->session.dma_dev = &ctx->dma.lender;
  ctx->session.rx_burst_size = 128; /* rv_attach default, the completion poll budget */
}

bool ut20_can_migrate(ut20_test_ctx* ctx) {
  return rx_video_session_can_migrate(&ctx->session);
}

void ut20_dma_set_stalled(ut20_test_ctx* ctx, bool stalled) {
  ctx->dma.stalled = stalled;
}

bool ut20_session_visit(ut20_test_ctx* ctx) {
  if (ctx->session.dma_copy) ut20_dma_submit(&ctx->dma.lender);
  return rv_session_visit(&ctx->impl, &ctx->session) == MTL_TASKLET_HAS_PENDING;
}

uint64_t ut20_dma_copies(const ut20_test_ctx* ctx) {
  return ctx->dma.copies;
}

uint64_t ut20_dma_polls(const ut20_test_ctx* ctx) {
  return ctx->dma.polls;
}

int ut20_dma_busy_drops(const ut20_test_ctx* ctx) {
  return rte_atomic32_read(&ctx->session.dma_previous_busy_cnt);
}

uint64_t ut20_dma_flush_timeouts(const ut20_test_ctx* ctx) {
  return ctx->session.stat_dma_flush_timeouts;
}

int ut20_frames_received(const ut20_test_ctx* ctx) {
  return rte_atomic32_read(&ctx->session.stat_frames_received);
}

int ut20_total_frame_pkts(void) {
  return UT20_PKTS_PER_FRAME;
}

int ut20_pkts_per_frame(const ut20_test_ctx* ctx) {
  return (int)ctx->session.ops.height;
}

size_t ut20_frame_size(const ut20_test_ctx* ctx) {
  return ctx->session.st20_fb_size;
}

bool ut20_bitmap_guard_intact(const ut20_test_ctx* ctx) {
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++) {
    for (size_t j = ctx->session.st20_frame_bitmap_size; j < UT20_MAX_BITMAP_SIZE; j++) {
      if (ctx->bitmaps[i][j] != 0) return false;
    }
  }
  return true;
}

void ut20_session_detach(ut20_test_ctx* ctx) {
  rv_slots_charge_pending(&ctx->session);
}

uint64_t ut20_stat_wrong_pt(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_wrong_pt_dropped;
}

uint64_t ut20_stat_wrong_ssrc(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_wrong_ssrc_dropped;
}

uint64_t ut20_stat_wrong_interlace(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_wrong_interlace_dropped;
}

uint64_t ut20_stat_offset_dropped(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_offset_dropped;
}

uint64_t ut20_stat_wrong_len(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_wrong_len_dropped;
}

uint64_t ut20_stat_user_meta(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_user_meta;
}

uint64_t ut20_stat_user_meta_err(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_user_meta_err;
}

uint64_t ut20_stat_idx_dropped(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_idx_dropped;
}

uint64_t ut20_stat_st22_boxes(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_st22_boxes;
}

uint64_t ut20_st22_frames_ready(const ut20_test_ctx* ctx) {
  return ctx->st22_frames_ready;
}

size_t ut20_st22_last_frame_size(const ut20_test_ctx* ctx) {
  return ctx->st22_last_frame_size;
}

uint64_t ut20_stat_port_err_packets(const ut20_test_ctx* ctx,
                                    enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].err_packets;
}

uint64_t ut20_stat_port_packets(const ut20_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].packets;
}

uint64_t ut20_stat_port_frames(const ut20_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].frames;
}

uint64_t ut20_stat_frames_partial(const ut20_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.frames_partial[port];
}

uint64_t ut20_stat_pkts_unrecovered(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_unrecovered;
}

int ut20_ops_check_source(const struct st_rx_source_info* src) {
  struct st20_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ops.num_port = 2;
  memcpy(ops.ip_addr, src->ip_addr, sizeof(ops.ip_addr));
  ops.type = ST20_TYPE_RTP_LEVEL;
  ops.rtp_ring_size = UT_RING_SIZE;
  ops.notify_rtp_ready = ut20_notify_rtp_ready;
  return rv_ops_check(&ops);
}

int ut20_st22_ops_check_source(const struct st_rx_source_info* src) {
  struct st22_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ops.num_port = 2;
  memcpy(ops.ip_addr, src->ip_addr, sizeof(ops.ip_addr));
  ops.type = ST22_TYPE_RTP_LEVEL;
  ops.rtp_ring_size = UT_RING_SIZE;
  ops.notify_rtp_ready = ut20_notify_rtp_ready;
  return rv_st22_ops_check(&ops);
}

/* ── own-callback rules: sessions polled by the RX tasklet ────────────── */

#define UT20_CB_SESSIONS 2
#define UT20_CB_TIMEOUT_MS 1000
#define UT20_CB_UDP_PORT 20000
#define UT20_CB_NEW_UDP_PORT 20002
#define UT20_CB_PKTS 5

struct ut20_cb_queue {
  struct mt_rxq_entry entry; /* first: the queue seams get &entry */
  struct ut20_cb_ctx* ctx;
  int idx;
  int polls;
};

struct ut20_cb_ctx {
  struct mtl_main_impl impl; /* first: ut20_rxq_get() gets &impl */
  struct ut20_cb_queue queues[UT20_CB_SESSIONS];
  /* NULL once freed */
  struct st_rx_video_session_impl* sessions[UT20_CB_SESSIONS];
  struct st_rx_video_session_handle_impl* handle;
  struct st22_rx_video_session_handle_impl* handle22;
  struct st20_rx_user_stats stats; /* the last copy st20_rx_get_session_stats() made */
  struct st20rc_rx_ctx rc;         /* its primary transport is handle */
  struct st20rc_rx_transport rc_transport;

  /* run in the poll of session hook_idx, on the scheduler thread */
  int hook_idx;
  int (*hook_fn)(void* arg);
  void* hook_arg;
  int hook_ret;
  bool hook_blocks; /* until release */
  enum ut20_cb_api hook_call;
  int caller_ret;
  atomic_bool entered;
  atomic_bool release;
  atomic_bool sch_done;
  atomic_bool caller_done;
  bool wedged; /* a thread that never returned still uses the ctx, so it is leaked */
};

/* the own-callback ctx alive, whose queue 0 backs its sessions' mt_rxq_get() */
static struct ut20_cb_ctx* ut20_cb_live;

static uint16_t ut20_rxq_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts,
                               const uint16_t nb_pkts) {
  if (!ut20_cb_live || entry < &ut20_cb_live->queues[0].entry ||
      entry > &ut20_cb_live->queues[UT20_CB_SESSIONS - 1].entry) {
    struct ut20_rxq* tq = (struct ut20_rxq*)entry;
    if (!tq->ring) return 0;
    return (uint16_t)rte_ring_sc_dequeue_burst(tq->ring, (void**)rx_pkts, nb_pkts, NULL);
  }
  struct ut20_cb_queue* q = (struct ut20_cb_queue*)entry;
  struct ut20_cb_ctx* ctx = q->ctx;

  (void)rx_pkts;
  (void)nb_pkts;
  q->polls++;
  if (q->idx != ctx->hook_idx) return 0;
  if (ctx->hook_fn) ctx->hook_ret = ctx->hook_fn(ctx->hook_arg);
  if (ctx->hook_blocks) {
    atomic_store(&ctx->entered, true);
    while (!atomic_load(&ctx->release)) rte_delay_us_sleep(100);
  }
  return 0;
}

/* rv_attach() of the other tests gets one fake queue */
static int ut20_rxq_put_ret;
static bool ut20_rxq_get_fails;

struct mt_rxq_entry* ut20_rxq_get(struct mtl_main_impl* impl, enum mtl_port port,
                                  struct mt_rxq_flow* flow) {
  static struct ut20_rxq empty;
  (void)port;
  (void)flow;
  if (ut_fault_hit() || ut20_rxq_get_fails) return NULL;
  /* only session 0 updates its source */
  if (ut20_cb_live && impl == &ut20_cb_live->impl) return &ut20_cb_live->queues[0].entry;
  ut_res_take(UT_RES_RXQ, &empty.entry);
  return &empty.entry;
}

int ut20_rxq_put(struct mt_rxq_entry* entry) {
  ut_res_give(UT_RES_RXQ, entry);
  return ut20_rxq_put_ret;
}

static struct st_rx_video_sessions_mgr* ut20_cb_mgr(struct ut20_cb_ctx* ctx) {
  return &mt_sch_instance(&ctx->impl, 0)->rx_video_mgr;
}

ut20_cb_ctx* ut20_cb_create(void) {
  struct ut20_cb_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0);
  struct st_rx_video_sessions_mgr* mgr = &sch->rx_video_mgr;
  const uint8_t ip[MTL_IP_ADDR_LEN] = {192, 168, 0, 1};
  int socket = (int)rte_socket_id();

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->hook_idx = -1;
  ut20_cb_live = ctx;
  sch->parent = &ctx->impl;
  rte_atomic32_set(&sch->active, 1);
  rte_atomic32_set(&sch->ref_cnt, 2); /* the mt_sch_put() of a free must not stop it */
  mgr->parent = &ctx->impl;
  for (int i = 0; i < UT20_CB_SESSIONS; i++) {
    struct st_rx_video_session_impl* s = mt_rte_zmalloc_socket(sizeof(*s), socket);
    if (!s) {
      ut20_cb_destroy(ctx);
      return NULL;
    }
    ctx->queues[i].ctx = ctx;
    ctx->queues[i].idx = i;
    s->impl = &ctx->impl;
    s->parent = mgr;
    s->idx = i;
    s->socket_id = socket;
    s->attached = true;
    s->ops.type = ST20_TYPE_FRAME_LEVEL;
    s->ops.num_port = 1;
    s->ops.width = 1920;
    s->ops.height = 1080;
    s->ops.fmt = ST20_FMT_YUV_422_10BIT;
    s->ops.fps = ST_FPS_P59_94;
    memcpy(s->ops.ip_addr[MTL_SESSION_PORT_P], ip, MTL_IP_ADDR_LEN);
    s->ops.udp_port[MTL_SESSION_PORT_P] = UT20_CB_UDP_PORT;
    s->st20_dst_port[MTL_SESSION_PORT_P] = UT20_CB_UDP_PORT;
    s->rx_burst_size = 4;
    s->rxq[MTL_SESSION_PORT_P] = &ctx->queues[i].entry;
    s->port_user_stats.common.stat_pkts_received = UT20_CB_PKTS;
    rte_spinlock_init(&mgr->mutex[i]);
    mgr->sessions[i] = s;
    ctx->sessions[i] = s;
  }
  mgr->max_idx = UT20_CB_SESSIONS;

  ctx->handle = mt_rte_zmalloc_socket(sizeof(*ctx->handle), socket);
  ctx->handle22 = mt_rte_zmalloc_socket(sizeof(*ctx->handle22), socket);
  if (!ctx->handle || !ctx->handle22) {
    ut20_cb_destroy(ctx);
    return NULL;
  }
  ctx->handle->parent = &ctx->impl;
  ctx->handle->type = MT_HANDLE_RX_VIDEO;
  ctx->handle->sch = sch;
  ctx->handle->impl = ctx->sessions[0];
  ctx->handle22->parent = &ctx->impl;
  ctx->handle22->type = MT_ST22_HANDLE_RX_VIDEO;
  ctx->handle22->sch = sch;
  ctx->handle22->impl = ctx->sessions[0];
  ctx->rc.impl = &ctx->impl;
  ctx->rc.type = MT_HANDLE_RX_VIDEO_R;
  ctx->rc.ready = true;
  ctx->rc.transport[MTL_SESSION_PORT_P] = &ctx->rc_transport;
  ctx->rc_transport.handle = ctx->handle;
  ctx->rc_transport.parent = &ctx->rc;
  return ctx;
}

void ut20_cb_destroy(ut20_cb_ctx* ctx) {
  if (!ctx || ctx->wedged) return;
  if (ut20_cb_live == ctx) ut20_cb_live = NULL;
  for (int i = 0; i < UT20_CB_SESSIONS; i++) mt_rte_free(ctx->sessions[i]);
  mt_rte_free(ctx->handle);
  mt_rte_free(ctx->handle22);
  free(ctx);
}

bool ut20_cb_wedged(const ut20_cb_ctx* ctx) {
  return ctx->wedged;
}

st20_rx_handle ut20_cb_handle(ut20_cb_ctx* ctx) {
  return ctx->handle;
}

st22_rx_handle ut20_cb_handle22(ut20_cb_ctx* ctx) {
  return ctx->handle22;
}

struct st20rc_rx_ctx* ut20_cb_st20rc_handle(ut20_cb_ctx* ctx) {
  return &ctx->rc;
}

bool ut20_cb_st20rc_kept(const ut20_cb_ctx* ctx) {
  return ctx->rc.ready && ctx->rc.transport[MTL_SESSION_PORT_P] == &ctx->rc_transport;
}

int ut20_cb_call(ut20_cb_ctx* ctx, enum ut20_cb_api call) {
  struct st_rx_source_info src = {
      .ip_addr[MTL_SESSION_PORT_P] = {192, 168, 0, 2},
      .udp_port[MTL_SESSION_PORT_P] = UT20_CB_NEW_UDP_PORT,
  };
  int ret;

  switch (call) {
    case UT20_CB_STATS_GET:
      return st20_rx_get_session_stats(ctx->handle, &ctx->stats);
    case UT20_CB_STATS_RESET:
      return st20_rx_reset_session_stats(ctx->handle);
    case UT20_CB_UPDATE_SRC:
      return st20_rx_update_source(ctx->handle, &src);
    case UT20_CB_ST22_UPDATE_SRC:
      return st22_rx_update_source(ctx->handle22, &src);
    case UT20_CB_FREE:
      ret = st20_rx_free(ctx->handle);
      if (!ret) {
        ctx->handle = NULL;
        ctx->sessions[0] = NULL;
      }
      return ret;
    case UT20_CB_ST22_FREE:
      ret = st22_rx_free(ctx->handle22);
      if (!ret) {
        ctx->handle22 = NULL;
        ctx->sessions[0] = NULL;
      }
      return ret;
  }
  return -EINVAL;
}

bool ut20_cb_took_effect(ut20_cb_ctx* ctx, enum ut20_cb_api call) {
  struct st_rx_video_session_impl* s = ctx->sessions[0];

  switch (call) {
    case UT20_CB_STATS_GET:
      return ctx->stats.common.stat_pkts_received == UT20_CB_PKTS;
    case UT20_CB_STATS_RESET:
      return !s->port_user_stats.common.stat_pkts_received;
    case UT20_CB_UPDATE_SRC:
    case UT20_CB_ST22_UPDATE_SRC:
      return s->ops.udp_port[MTL_SESSION_PORT_P] == UT20_CB_NEW_UDP_PORT;
    case UT20_CB_FREE:
    case UT20_CB_ST22_FREE:
      return !ut20_cb_mgr(ctx)->sessions[0];
  }
  return false;
}

int ut20_cb_run_pass(ut20_cb_ctx* ctx) {
  return rvs_tasklet_handler(ut20_cb_mgr(ctx));
}

int ut20_cb_polls(const ut20_cb_ctx* ctx, int idx) {
  return ctx->queues[idx].polls;
}

static bool ut20_cb_wait(atomic_bool* flag) {
  uint64_t end = rte_get_tsc_cycles() + rte_get_tsc_hz() * UT20_CB_TIMEOUT_MS / 1000;

  while (!atomic_load(flag)) {
    if (rte_get_tsc_cycles() > end) return false;
    rte_delay_us_sleep(100);
  }
  return true;
}

/* Joins thread once flag is set, else leaves it and the ctx it uses behind. */
static bool ut20_cb_join(struct ut20_cb_ctx* ctx, pthread_t thread, atomic_bool* flag) {
  if (!ut20_cb_wait(flag)) {
    ctx->wedged = true;
#ifndef WINDOWSENV /* the pthread.h of the Windows EAL has no pthread_detach() */
    pthread_detach(thread);
#endif
    return false;
  }
  pthread_join(thread, NULL);
  return true;
}

/* One tasklet pass as scheduler 0's own thread. */
static void* ut20_cb_sch_main(void* arg) {
  struct ut20_cb_ctx* ctx = arg;
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0);

  sch->t_pid = rte_gettid();
  rvs_tasklet_handler(&sch->rx_video_mgr);
  sch->t_pid = 0;
  atomic_store(&ctx->sch_done, true);
  return NULL;
}

static void ut20_cb_hook_reset(struct ut20_cb_ctx* ctx) {
  ctx->hook_idx = -1;
  ctx->hook_fn = NULL;
  ctx->hook_blocks = false;
  atomic_store(&ctx->entered, false);
  atomic_store(&ctx->release, false);
  atomic_store(&ctx->sch_done, false);
  atomic_store(&ctx->caller_done, false);
}

int ut20_cb_run_in_poll(ut20_cb_ctx* ctx, int idx, int (*fn)(void* arg), void* arg) {
  pthread_t sch_thread;

  ut20_cb_hook_reset(ctx);
  ctx->hook_idx = idx;
  ctx->hook_fn = fn;
  ctx->hook_arg = arg;
  ctx->hook_ret = -ECANCELED;
  if (pthread_create(&sch_thread, NULL, ut20_cb_sch_main, ctx)) return -EIO;
  if (!ut20_cb_join(ctx, sch_thread, &ctx->sch_done)) return -ETIMEDOUT;
  ut20_cb_hook_reset(ctx);
  return ctx->hook_ret;
}

static int ut20_cb_call_hook(void* arg) {
  struct ut20_cb_ctx* ctx = arg;
  return ut20_cb_call(ctx, ctx->hook_call);
}

int ut20_cb_call_in_poll(ut20_cb_ctx* ctx, enum ut20_cb_api call, int idx) {
  ctx->hook_call = call;
  return ut20_cb_run_in_poll(ctx, idx, ut20_cb_call_hook, ctx);
}

static void* ut20_cb_caller_main(void* arg) {
  struct ut20_cb_ctx* ctx = arg;

  ctx->caller_ret = ut20_cb_call(ctx, ctx->hook_call);
  atomic_store(&ctx->caller_done, true);
  return NULL;
}

int ut20_cb_call_during_poll(ut20_cb_ctx* ctx, enum ut20_cb_api call,
                             bool* returned_during_poll) {
  pthread_t sch_thread, caller;
  int ret = -ETIMEDOUT;

  ut20_cb_hook_reset(ctx);
  ctx->hook_idx = 0;
  ctx->hook_blocks = true;
  ctx->hook_call = call;
  if (pthread_create(&sch_thread, NULL, ut20_cb_sch_main, ctx)) return -EIO;
  if (ut20_cb_wait(&ctx->entered)) {
    if (!pthread_create(&caller, NULL, ut20_cb_caller_main, ctx)) {
      rte_delay_us_sleep(
          20 * 1000); /* a call that does not wait for the poll returns well within */
      *returned_during_poll = atomic_load(&ctx->caller_done);
      atomic_store(&ctx->release, true);
      if (ut20_cb_join(ctx, caller, &ctx->caller_done)) ret = ctx->caller_ret;
    } else {
      ret = -EIO;
    }
  }
  atomic_store(&ctx->release, true);
  if (!ut20_cb_join(ctx, sch_thread, &ctx->sch_done)) return -ETIMEDOUT;
  ut20_cb_hook_reset(ctx);
  return ret;
}

int ut20_rx_quota_mbs_wo_dma(enum st20_type type, const struct ut20_rx_port* p,
                             const struct ut20_rx_port* r, int quota_mbs) {
  const struct ut20_rx_port* ports[MTL_SESSION_PORT_MAX] = {p, r};
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  if (!impl) return -ENOMEM;

  struct st20_rx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.type = type;
  ops.num_port = r ? 2 : 1;
  impl->user_para.num_ports = ops.num_port;
  for (int i = 0; i < ops.num_port; i++) {
    snprintf(impl->user_para.port[i], MTL_PORT_MAX_LEN, "ut20_%d", i);
    snprintf(ops.port[i], MTL_PORT_MAX_LEN, "ut20_%d", i);
    impl->inf[i].nb_rx_desc = ports[i]->nb_rx_desc;
    impl->inf[i].rx_l3_fit = ports[i]->l3_fit;
    impl->inf[i].rx_l3_desc = ports[i]->l3_desc;
  }
  int quota = rv_quota_mbs_wo_dma(impl, &ops, quota_mbs);
  free(impl);
  return quota;
}

int ut20_quota_tx1080p_per_sch(void) {
  return ST_QUOTA_TX1080P_PER_SCH;
}

int ut20_rx_create_pair(struct ut20_rx_pair* r) {
  static const uint32_t raster[2][2] = {{1280, 720}, {640, 480}};
  static const enum st_fps fps[2] = {ST_FPS_P59_94, ST_FPS_P25};
  ut20_test_ctx* ctx = ut20_ctx_create(1);
  st20_rx_handle h[2] = {NULL, NULL};
  struct st20_rx_ops ops[2];
  int ret = 0;

  if (!ctx) return -ENOMEM;
  struct mtl_main_impl* impl = &ctx->impl;
  impl->user_para.num_ports = 1;
  snprintf(impl->user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut20_port0");
  impl->tasklets_nb_per_sch = 16;
  impl->pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;
  r->limit_mbs = 0;
  for (int k = 0; k < 2; k++) {
    struct st20_rx_ops* o = &ops[k];
    uint64_t bps;

    memset(o, 0, sizeof(*o));
    o->name = "ut20_pair";
    o->priv = ctx;
    o->num_port = 1;
    snprintf(o->port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut20_port0");
    o->ip_addr[MTL_SESSION_PORT_P][0] = 192;
    o->ip_addr[MTL_SESSION_PORT_P][1] = 168;
    o->ip_addr[MTL_SESSION_PORT_P][3] = 1 + k;
    o->udp_port[MTL_SESSION_PORT_P] = 20000 + 2 * k;
    o->type = ST20_TYPE_FRAME_LEVEL;
    o->width = raster[k][0];
    o->height = raster[k][1];
    o->fps = fps[k];
    o->fmt = ST20_FMT_YUV_422_10BIT;
    o->framebuff_cnt = 2;
    o->notify_frame_ready = ut20_notify_frame_ready;
    /* the charges st20_rx_create_with_mask() makes of it */
    if (st20_get_bandwidth_bps((int)o->width, (int)o->height, o->fmt, o->fps, false,
                               &bps) < 0) {
      ut20_ctx_destroy(ctx);
      return -EINVAL;
    }
    int quota_mbs = (int)(bps / 1000000);
    r->dma_quota_mbs[k] = quota_mbs * ST_QUOTA_TX1080P_PER_SCH / ST_QUOTA_RX1080P_PER_SCH;
    r->wo_dma_quota_mbs[k] = rv_quota_mbs_wo_dma(impl, o, quota_mbs);
    r->limit_mbs += r->dma_quota_mbs[k];
  }
  for (int i = 0; i < MT_MAX_SCH_NUM; i++) {
    struct mtl_sch_impl* sch = mt_sch_instance(impl, i);
    sch->idx = i;
    sch->parent = impl;
    sch->data_quota_mbs_limit = r->limit_mbs;
    /* rvs_mgr_init() without its tasklet and stat */
    sch->rx_video_init = true;
    sch->rx_video_mgr.parent = impl;
    sch->rx_video_mgr.idx = i;
  }
  for (int k = 0; k < 2; k++) {
    h[k] = st20_rx_create_with_mask(impl, &ops[k], MT_SCH_MASK_ALL);
    if (!h[k]) {
      ret = -EIO;
      break;
    }
    r->sch[k] = h[k]->sch->idx;
    r->quota_mbs[k] = h[k]->quota_mbs;
  }
  for (int k = 1; k >= 0; k--)
    if (h[k] && st20_rx_free(h[k]) < 0) ret = -EIO;
  for (int i = 0; i < 2; i++) {
    struct mtl_sch_impl* sch = mt_sch_instance(impl, i);
    r->freed_quota_mbs[i] = sch->data_quota_mbs_total;
    r->freed_refs[i] = rte_atomic32_read(&sch->ref_cnt);
  }
  ut20_ctx_destroy(ctx);
  return ret;
}

void ut20_ctx_set_nb_rx_desc(ut20_test_ctx* ctx, enum mtl_port port,
                             uint16_t nb_rx_desc) {
  ctx->impl.inf[port].nb_rx_desc = nb_rx_desc;
}

void ut20_ctx_set_not_dpdk_pmd(ut20_test_ctx* ctx, enum mtl_port port) {
  ctx->impl.inf[port].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
}

static int ut20_attach_st20(ut20_test_ctx* ctx, enum st20_type type, uint32_t flags,
                            uint32_t width, uint32_t height, enum st_fps fps) {
  struct st_rx_video_session_impl* s = &ctx->session;
  struct st20_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ops.name = "ut20_st20";
  ops.priv = ctx;
  ops.num_port = s->ops.num_port;
  ctx->impl.user_para.num_ports = ops.num_port;
  ctx->impl.pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;
  for (int i = 0; i < ops.num_port; i++) {
    snprintf(ctx->impl.user_para.port[i], MTL_PORT_MAX_LEN, "ut20_port%d", i);
    snprintf(ops.port[i], MTL_PORT_MAX_LEN, "ut20_port%d", i);
  }
  ops.type = type;
  ops.flags = flags;
  if (type == ST20_TYPE_RTP_LEVEL) {
    ops.rtp_ring_size = UT_RING_SIZE;
    ops.notify_rtp_ready = ut20_notify_rtp_ready;
  } else {
    ops.framebuff_cnt = UT20_FRAME_COUNT;
    ops.notify_frame_ready = ut20_notify_frame_ready;
  }
  ops.width = width;
  ops.height = height;
  ops.fps = fps;
  ops.fmt = ST20_FMT_YUV_422_10BIT;

  /* rv_attach()'s failure paths rte-free these, so none may be harness storage */
  s->st20_frames = NULL;
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++) {
    s->slots[i].frame_bitmap = NULL;
    s->slots[i].slice_info = NULL;
  }

  int ret = rv_attach(&ctx->impl, &ctx->mgr, s, &ops, NULL);
  if (ret == 0) ctx->rv_attached = true;
  return ret;
}

int ut20_ctx_attach_st20(ut20_test_ctx* ctx, bool auto_detect, uint32_t width,
                         uint32_t height, enum st_fps fps) {
  if (auto_detect)
    return ut20_attach_st20(ctx, ST20_TYPE_FRAME_LEVEL, ST20_RX_FLAG_AUTO_DETECT, width,
                            height, fps);
  return ut20_attach_st20(ctx, ST20_TYPE_RTP_LEVEL, 0, width, height, fps);
}

int ut20_ctx_attach_st20_frame(ut20_test_ctx* ctx, uint32_t flags, uint32_t width,
                               uint32_t height, enum st_fps fps) {
  return ut20_attach_st20(ctx, ST20_TYPE_FRAME_LEVEL, flags, width, height, fps);
}

/* ── whole-stream feeding through rv_burst() ──────────────────────────── */

_Static_assert(UT20_ROW_LEN_USER_META == ST20_LEN_USER_META, "wire flag");

static struct rte_mbuf* ut20_make_pkt(struct rte_mempool* pool,
                                      const struct ut20_pkt* p) {
  struct rte_mbuf* m = rte_pktmbuf_alloc(pool);
  if (!m) return NULL;

  const bool cont = (p->row_offset & ST20_SRD_OFFSET_CONTINUATION) != 0;
  const size_t hdr = sizeof(struct st_rfc4175_video_hdr) +
                     (cont ? sizeof(struct st20_rfc4175_extra_rtp_hdr) : 0);
  const size_t data =
      p->data_len ? p->data_len : (p->row_length & 0x3fff) + p->row2_length;
  if (rte_pktmbuf_tailroom(m) < hdr + data) {
    rte_pktmbuf_free(m);
    return NULL;
  }

  uint8_t* buf = rte_pktmbuf_mtod(m, uint8_t*);
  memset(buf, 0, hdr);
  struct st20_rfc4175_rtp_hdr* rtp =
      (struct st20_rfc4175_rtp_hdr*)(buf + sizeof(struct st_rfc4175_video_hdr) -
                                     sizeof(struct st20_rfc4175_rtp_hdr));
  rtp->base.version = 2;
  rtp->base.payload_type = p->pt;
  rtp->base.marker = p->marker;
  rtp->base.ssrc = htonl(p->ssrc);
  rtp->base.seq_number = htons((uint16_t)(p->seq & 0xFFFF));
  rtp->base.tmstamp = htonl(p->ts);
  rtp->seq_number_ext = htons((uint16_t)(p->seq >> 16));
  rtp->row_number = htons(p->row_number);
  rtp->row_offset = htons(p->row_offset);
  rtp->row_length = htons(p->row_length);
  if (cont) {
    struct st20_rfc4175_extra_rtp_hdr* extra =
        (struct st20_rfc4175_extra_rtp_hdr*)&rtp[1];
    extra->row_length = htons(p->row2_length);
    extra->row_offset = 0;
    extra->row_number = htons(((p->row_number & ~ST20_SECOND_FIELD) + 1) |
                              (p->row_number & ST20_SECOND_FIELD));
  }
  for (size_t j = 0; j < data; j++) buf[hdr + j] = (uint8_t)(p->fill + j);

  m->data_len = hdr + data;
  m->pkt_len = hdr + data;
  m->next = NULL;
  return m;
}

int ut20_feed_burst(ut20_test_ctx* ctx, const struct ut20_pkt* pkts, int n, int burst) {
  struct rte_mbuf* mbufs[UT20_MAX_BURST];
  int ret = 0;

  if (burst < 1 || burst > UT20_MAX_BURST) return -EINVAL;
  for (int i = 0; i < n;) {
    int nb = 0;
    const uint8_t port = pkts[i].port;
    while (i + nb < n && nb < burst && pkts[i + nb].port == port) {
      mbufs[nb] = ut20_make_pkt(ut_pool(), &pkts[i + nb]);
      if (!mbufs[nb]) {
        rte_pktmbuf_free_bulk(mbufs, nb);
        return -ENOMEM;
      }
      nb++;
    }
    ret += ut20_burst(ctx, port, mbufs, (uint16_t)nb);
    for (int j = 0; j < nb; j++) rte_pktmbuf_free(mbufs[j]);
    i += nb;
  }
  return ret;
}

int ut20_feed_st22_burst(ut20_test_ctx* ctx, uint32_t first_seq, uint32_t ts,
                         int nb_frames, int pkts_per_frame, uint16_t payload_len,
                         int burst) {
  struct rte_mbuf* mbufs[UT20_MAX_BURST];
  const uint8_t ilace = ctx->session.ops.interlaced ? 0x2 : 0;
  uint8_t payload[1024];
  int ret = 0, nb = 0;

  if (burst < 1 || burst > UT20_MAX_BURST || payload_len > sizeof(payload))
    return -EINVAL;
  for (int f = 0; f < nb_frames; f++) {
    for (int k = 0; k < pkts_per_frame; k++) {
      const uint32_t idx = (uint32_t)f * (uint32_t)pkts_per_frame + (uint32_t)k;
      for (uint16_t j = 0; j < payload_len; j++) payload[j] = (uint8_t)(idx + j);
      mbufs[nb] = make_st22_mbuf(first_seq + idx, ts + (uint32_t)f * 3003, (uint32_t)k,
                                 k == pkts_per_frame - 1, ilace, payload, payload_len, 0);
      if (!mbufs[nb]) {
        rte_pktmbuf_free_bulk(mbufs, nb);
        return -ENOMEM;
      }
      nb++;
      if (nb == burst || (f == nb_frames - 1 && k == pkts_per_frame - 1)) {
        ret += ut20_burst(ctx, MTL_SESSION_PORT_P, mbufs, (uint16_t)nb);
        for (int j = 0; j < nb; j++) rte_pktmbuf_free(mbufs[j]);
        nb = 0;
      }
    }
  }
  return ret;
}

uint64_t ut20_st22_last_frame_hash(const ut20_test_ctx* ctx) {
  return ctx->st22_frame_hash;
}

uint64_t ut20_fnv1a_hash(const void* data, size_t len) {
  return ut20_fnv1a(data, len);
}

uint16_t ut20_video_hdr_len(void) {
  return (uint16_t)sizeof(struct st_rfc4175_video_hdr);
}

/* ── observation ──────────────────────────────────────────────────────── */

void ut20_ctx_enable_delivery_log(ut20_test_ctx* ctx) {
  ctx->log_deliveries = true;
}

int ut20_delivery_count(const ut20_test_ctx* ctx) {
  return ctx->nb_deliveries;
}

const struct ut20_delivery* ut20_delivery_get(const ut20_test_ctx* ctx, int idx) {
  return &ctx->deliveries[idx];
}

int ut20_uframe_event_count(const ut20_test_ctx* ctx) {
  return ctx->nb_uframe_events;
}

const struct ut20_uframe_event* ut20_uframe_event_get(const ut20_test_ctx* ctx, int idx) {
  return &ctx->uframe_events[idx];
}

int ut20_slice_event_count(const ut20_test_ctx* ctx) {
  return ctx->nb_slice_events;
}

const struct ut20_slice_event* ut20_slice_event_get(const ut20_test_ctx* ctx, int idx) {
  return &ctx->slice_events[idx];
}

void ut20_user_stats(const ut20_test_ctx* ctx, struct st20_rx_user_stats* out) {
  *out = ctx->session.port_user_stats;
}

const char* ut20_handle_burst(const ut20_test_ctx* ctx) {
  const struct st_rx_video_session_impl* s = &ctx->session;
  if (s->handle_burst == rv_handle_plain_st20_burst) return "plain_st20";
  if (s->handle_burst == rv_handle_st20_burst) return "st20";
  if (s->handle_burst == rv_handle_st22_burst) return "st22";
  if (s->handle_burst == rv_handle_rtp_burst) return "rtp";
  if (s->handle_burst == rv_handle_hdr_split_burst) return "hdr_split";
  if (s->handle_burst == rv_handle_detect_burst) return "detect";
  if (s->handle_burst == rv_handle_detect_err_burst) return "detect_err";
  return NULL;
}

const char* ut20_reselect_hdr_split(ut20_test_ctx* ctx) {
  ctx->session.is_hdr_split = true;
  rv_select_handle_burst(&ctx->session);
  return ut20_handle_burst(ctx);
}

static void ut20_hdr_split_free_cb(void* addr, void* opaque) {
  (void)addr;
  (void)opaque;
}

int ut20_ctx_enable_hdr_split(ut20_test_ctx* ctx, int pkts_per_frame) {
  struct st_rx_video_session_impl* s = &ctx->session;
  struct st_rx_video_hdr_split_info* hs = &s->hdr_split_info;

  if (pkts_per_frame < 1 || pkts_per_frame > UT20_HDR_SPLIT_PLACES) return -EINVAL;
  /* rv_hdr_split_uinit() frees both */
  struct mt_hdr_split_slots* slots = mt_rte_zmalloc_socket(sizeof(*slots), s->socket_id);
  if (!slots) return -ENOMEM;
  hs->slots = slots;
  hs->pkt_len = ST_VIDEO_BPM_SIZE;
  hs->slot_size = sizeof(struct st20_rfc4175_rtp_hdr) +
                  sizeof(struct st20_rfc4175_extra_rtp_hdr) + hs->pkt_len;
  slots->stride = mt_hdr_split_stride(hs->slot_size, 0);
  slots->nb_slots = UT20_HDR_SPLIT_PLACES;
  slots->mbufs_per_frame = pkts_per_frame;
  hs->frames_size = (size_t)slots->nb_slots * slots->stride;
  slots->frames = mt_rte_zmalloc_socket(hs->frames_size, s->socket_id);
  if (!slots->frames) return -ENOMEM;
  slots->frames_iova = rte_malloc_virt2iova(slots->frames);

  s->is_hdr_split = true;
  s->st20_frame_size = (size_t)pkts_per_frame * ST_VIDEO_BPM_SIZE;
  s->st20_fb_size = s->st20_frame_size;
  s->st20_frame_bitmap_size = (pkts_per_frame + 7) / 8;
  return 0;
}

/* the RTP header at slot place, where the NIC starts to write a packet */
static uint8_t* ut20_hdr_split_slot(const ut20_test_ctx* ctx, int place) {
  const struct mt_hdr_split_slots* slots = ctx->session.hdr_split_info.slots;

  return (uint8_t*)slots->frames + (size_t)place * slots->stride + RTE_PKTMBUF_HEADROOM;
}

int ut20_feed_hdr_split_pkt(ut20_test_ctx* ctx, const struct ut20_pkt* p, int place) {
  const struct mt_hdr_split_slots* slots = ctx->session.hdr_split_info.slots;
  const size_t rtp_off =
      sizeof(struct st_rfc4175_video_hdr) - sizeof(struct st20_rfc4175_rtp_hdr);

  if (place < 0 || place >= UT20_HDR_SPLIT_PLACES) return -EINVAL;
  struct rte_mbuf* m = ut20_make_pkt(ut_pool(), p);
  if (!m) return -ENOMEM;
  struct rte_mbuf* seg = rte_pktmbuf_alloc(ut_pool());
  if (!seg) {
    rte_pktmbuf_free(m);
    return -ENOMEM;
  }

  /* the first segment ends at UDP, the RTP header and the pixels go to the slot */
  uint8_t* buf = ut20_hdr_split_slot(ctx, place) - RTE_PKTMBUF_HEADROOM;
  struct rte_mbuf_ext_shared_info* shinfo = &ctx->hdr_split_shinfo[place];
  shinfo->free_cb = ut20_hdr_split_free_cb;
  shinfo->fcb_opaque = NULL;
  rte_mbuf_ext_refcnt_set(shinfo, 1);
  rte_pktmbuf_attach_extbuf(seg, buf,
                            slots->frames_iova + (rte_iova_t)place * slots->stride,
                            slots->stride, shinfo);
  seg->data_off = RTE_PKTMBUF_HEADROOM;
  seg->data_len = m->data_len - rtp_off;
  memcpy(rte_pktmbuf_mtod(seg, void*), rte_pktmbuf_mtod_offset(m, void*, rtp_off),
         seg->data_len);
  m->data_len = rtp_off;
  m->next = seg;
  m->nb_segs = 2;

  int rc = ut20_burst(ctx, MTL_SESSION_PORT_P, &m, 1);
  rte_pktmbuf_free(m);
  return rc;
}

const uint8_t* ut20_hdr_split_payload(const ut20_test_ctx* ctx, int place) {
  return ut20_hdr_split_slot(ctx, place) + sizeof(struct st20_rfc4175_rtp_hdr);
}

uint32_t ut20_redundant_error_cnt(const ut20_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.redundant_error_cnt[port];
}

/* ── optional features ────────────────────────────────────────────────── */

void ut20_ctx_set_interlaced(ut20_test_ctx* ctx, bool interlaced) {
  ctx->session.ops.interlaced = interlaced;
}

static int ut20_notify_slice_ready(void* priv, void* frame,
                                   struct st20_rx_slice_meta* meta) {
  ut20_test_ctx* ctx = priv;
  (void)frame;
  if (ctx->nb_slice_events >= UT20_MAX_EVENTS) return 0;
  struct ut20_slice_event* e = &ctx->slice_events[ctx->nb_slice_events++];
  e->timestamp = meta->timestamp;
  e->frame_recv_size = meta->frame_recv_size;
  e->frame_recv_lines = meta->frame_recv_lines;
  e->second_field = meta->second_field;
  return 0;
}

void ut20_ctx_enable_slice(ut20_test_ctx* ctx, uint32_t slice_lines) {
  struct st_rx_video_session_impl* s = &ctx->session;

  s->ops.type = ST20_TYPE_SLICE_LEVEL;
  s->ops.notify_slice_ready = ut20_notify_slice_ready;
  s->slice_lines = slice_lines;
  s->slice_size =
      (uint64_t)s->ops.width * slice_lines * s->st20_pg.size / s->st20_pg.coverage;
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++)
    s->slots[i].slice_info = &ctx->slice_infos[i];
}

void ut20_ctx_enable_sim_loss(ut20_test_ctx* ctx, float rate, uint16_t burst_loss_max,
                              uint64_t seed) {
  struct st_rx_video_session_impl* s = &ctx->session;

  s->ops.flags |= ST20_RX_FLAG_SIMULATE_PKT_LOSS;
  s->sim_loss_rate = rate;
  s->burst_loss_max = burst_loss_max;
  s->burst_loss_cnt = 0;
  rte_srand(seed);
}

int ut20_ctx_enable_rtcp_rx(ut20_test_ctx* ctx, enum mtl_session_port port) {
  struct st_rx_video_session_impl* s = &ctx->session;
  struct mt_udp_hdr uhdr;
  struct mt_rtcp_rx_ops ops;

  memset(&uhdr, 0, sizeof(uhdr));
  memset(&ops, 0, sizeof(ops));
  ops.port = mt_port_logic2phy(s->port_maps, port);
  ops.name = "ut20_rtcp";
  ops.udp_hdr = &uhdr;
  ops.nacks_send_interval = (uint64_t)(250 * NS_PER_US);
  ops.seq_bitmap_size = 64;
  MT_TAILQ_INIT(&ctx->impl.stat_mgr.head);
  s->rtcp_rx[port] = mt_rtcp_rx_create(&ctx->impl, &ops);
  if (!s->rtcp_rx[port]) return -ENOMEM;
  s->ops.flags |= ST20_RX_FLAG_ENABLE_RTCP;
  return 0;
}

void ut20_rtcp_rx_stats(const ut20_test_ctx* ctx, enum mtl_session_port port,
                        struct ut20_rtcp_rx_stats* out) {
  const struct mt_rtcp_rx* rx = ctx->session.rtcp_rx[port];

  out->ssrc = rx->ssrc;
  out->last_seq = rx->last_seq;
  out->last_cont = rx->last_cont;
  out->rtp_received = rx->stat_rtp_received;
}

void ut20_ctx_disable_rtcp_rx(ut20_test_ctx* ctx, enum mtl_session_port port) {
  if (!ctx->session.rtcp_rx[port]) return;
  mt_rtcp_rx_free(ctx->session.rtcp_rx[port]);
  ctx->session.rtcp_rx[port] = NULL;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    if (ctx->session.rtcp_rx[i]) return;
  ctx->session.ops.flags &= ~ST20_RX_FLAG_ENABLE_RTCP;
}

int ut20_ctx_enable_pkt_ring(ut20_test_ctx* ctx, unsigned int count) {
  char name[32];

  snprintf(name, sizeof(name), "ut20_pktr_%p", (void*)ctx);
  ctx->pkt_ring =
      rte_ring_create(name, count, ctx->session.socket_id, RING_F_SP_ENQ | RING_F_SC_DEQ);
  if (!ctx->pkt_ring) return -ENOMEM;
  ctx->session.pkt_lcore_ring = ctx->pkt_ring;
  return 0;
}

int ut20_pkt_ring_count(const ut20_test_ctx* ctx) {
  return (int)rte_ring_count(ctx->pkt_ring);
}

uint32_t ut20_pkt_ring_drain(ut20_test_ctx* ctx) {
  struct rte_mbuf* m;
  uint32_t n = 0;

  while (rte_ring_sc_dequeue(ctx->pkt_ring, (void**)&m) == 0) {
    n += rte_mbuf_refcnt_read(m) == 1; /* the ring's reference alone */
    rte_pktmbuf_free(m);
  }
  return n;
}

/* ── session visit, detection and the pkt lcore ───────────────────────── */

int ut20_ctx_enable_rxq(ut20_test_ctx* ctx, uint16_t rx_burst_size) {
  struct st_rx_video_session_impl* s = &ctx->session;
  char name[32];

  for (int i = 0; i < s->ops.num_port; i++) {
    snprintf(name, sizeof(name), "ut20_rxq%d_%p", i, (void*)ctx);
    ctx->rxq[i].ring =
        rte_ring_create(name, 256, s->socket_id, RING_F_SP_ENQ | RING_F_SC_DEQ);
    if (!ctx->rxq[i].ring) return -ENOMEM;
    s->rxq[i] = &ctx->rxq[i].entry;
  }
  s->rx_burst_size = rx_burst_size;
  if (!ctx->rv_attached) rv_select_handle_burst(s);
  return 0;
}

int ut20_rxq_push(ut20_test_ctx* ctx, const struct ut20_pkt* pkts, int n) {
  for (int i = 0; i < n; i++) {
    struct rte_mbuf* m = ut20_make_pkt(ut_pool(), &pkts[i]);
    if (!m) return -ENOMEM;
    if (rte_ring_sp_enqueue(ctx->rxq[pkts[i].port].ring, m) < 0) {
      rte_pktmbuf_free(m);
      return -ENOSPC;
    }
  }
  return 0;
}

unsigned int ut20_pool_avail(void) {
  return rte_mempool_avail_count(ut_pool());
}

static int ut20_notify_event(void* priv, enum st_event event, void* args) {
  (void)args;
  if (event == ST_EVENT_VSYNC) ut20_order_add(priv, 'V');
  return 0;
}

void ut20_ctx_enable_vsync(ut20_test_ctx* ctx) {
  struct st_rx_video_session_impl* s = &ctx->session;

  s->ops.flags |= ST20_RX_FLAG_ENABLE_VSYNC;
  s->ops.notify_event = ut20_notify_event;
  s->ops.priv = ctx;
  s->vsync.meta.frame_time = (double)NS_PER_S;
  s->vsync.next_epoch_tsc = 0; /* the epoch already passed: the next visit signals it */
  s->vsync.init = true;
}

const char* ut20_event_order(const ut20_test_ctx* ctx) {
  return ctx->order;
}

void ut20_ctx_set_attached(ut20_test_ctx* ctx, bool attached) {
  ctx->session.attached = attached;
}

static int ut20_notify_detected(void* priv, const struct st20_detect_meta* meta,
                                struct st20_detect_reply* reply) {
  ut20_test_ctx* ctx = priv;
  (void)meta;
  *reply = ctx->detect_reply;
  return ctx->notify_detected_ret;
}

void ut20_ctx_set_notify_detected(ut20_test_ctx* ctx, int ret, uint32_t slice_lines,
                                  size_t uframe_size) {
  ctx->notify_detected_ret = ret;
  ctx->detect_reply.slice_lines = slice_lines;
  ctx->detect_reply.uframe_size = uframe_size;
  ctx->session.ops.notify_detected = ut20_notify_detected;
}

void ut20_ctx_set_ops_linesize(ut20_test_ctx* ctx, uint32_t linesize) {
  ctx->session.ops.linesize = linesize;
}

void ut20_ctx_set_ext_frames(ut20_test_ctx* ctx, size_t buf_len) {
  for (int i = 0; i < UT20_FRAME_COUNT; i++) {
    ctx->ext_frames[i].buf_addr = ctx->frame_storage[i];
    ctx->ext_frames[i].buf_iova = 0x1000 * (uint64_t)(i + 1);
    ctx->ext_frames[i].buf_len = buf_len;
  }
  ctx->session.ops.ext_frames = ctx->ext_frames;
}

uint32_t ut20_slice_lines(const ut20_test_ctx* ctx) {
  return ctx->session.slice_lines;
}

size_t ut20_uframe_size(const ut20_test_ctx* ctx) {
  return ctx->session.st20_uframe_size;
}

static void* ut20_pkt_lcore_main(void* arg) {
  rv_pkt_lcore_func(arg);
  return NULL;
}

int ut20_pkt_lcore_run(ut20_test_ctx* ctx) {
  struct st_rx_video_session_impl* s = &ctx->session;
  pthread_t thread;

  rte_atomic32_set(&s->pkt_lcore_stopped, 0);
  rte_atomic32_set(&s->pkt_lcore_active, 1);
  if (pthread_create(&thread, NULL, ut20_pkt_lcore_main, s)) return -EIO;
  while (!rte_ring_empty(s->pkt_lcore_ring)) mt_sleep_us(100);
  /* the lcore finishes the packet it took before it sees the stop */
  rte_atomic32_set(&s->pkt_lcore_active, 0);
  pthread_join(thread, NULL);
  return 0;
}

uint64_t ut20_slot_recv_size(const ut20_test_ctx* ctx, int slot, bool pkt_lcore) {
  const struct st_rx_video_slot_impl* sl = &ctx->session.slots[slot];
  return pkt_lcore ? sl->pkt_lcore_frame_recv_size : sl->frame_recv_size;
}

static int ut20_hdr_split_init(ut20_test_ctx* ctx, uint16_t nb_rx_desc, uint16_t burst,
                               enum st20_packing packing) {
  struct st_rx_video_session_impl* s = &ctx->session;
  int ret = ut20_hdr_split_port(ctx, nb_rx_desc);

  if (ret < 0) return ret;
  s->rx_burst_size = burst;
  s->is_hdr_split = true;
  s->ops.packing = packing;
  ret = rv_hdr_split_init(&ctx->impl, s);
  if (ret < 0) return ret;
  ret = mt_hdr_split_bind(ctx->hdr_split_pool, s->hdr_split_info.slots);
  if (ret < 0) return ret;
  rv_select_handle_burst(s);
  return 0;
}

int ut20_ctx_hdr_split_init(ut20_test_ctx* ctx, uint16_t nb_rx_desc, uint16_t burst) {
  ctx->impl.user_para.hdr_split_mode = MTL_HDR_SPLIT_UDP;
  return ut20_hdr_split_init(ctx, nb_rx_desc, burst, ST20_PACKING_GPM_SL);
}

int ut20_ctx_hdr_split_init_width(ut20_test_ctx* ctx, uint32_t width) {
  struct st_rx_video_session_impl* s = &ctx->session;

  s->ops.width = width;
  s->st20_bytes_in_line = (size_t)width / s->st20_pg.coverage * s->st20_pg.size;
  s->st20_frame_size = s->st20_bytes_in_line * s->ops.height;
  return ut20_ctx_hdr_split_init(ctx, 4, 2);
}

int ut20_ctx_split_st2110_init(ut20_test_ctx* ctx, bool single_line) {
  return ut20_ctx_split_st2110_init_desc(ctx, single_line, 4);
}

int ut20_ctx_split_st2110_init_desc(ut20_test_ctx* ctx, bool single_line,
                                    uint16_t nb_rx_desc) {
  struct st_rx_video_session_impl* s = &ctx->session;

  ctx->impl.user_para.hdr_split_mode = MTL_HDR_SPLIT_ST2110;
  s->st20_frames_cnt = UT20_SPLIT_FRAMES;
  s->ops.width = single_line ? 1228 : 720;
  s->ops.height = single_line ? 20 : 42;
  s->st20_bytes_in_line = (size_t)s->ops.width / 2 * 5;
  s->st20_linesize = s->st20_bytes_in_line;
  s->st20_frame_size = s->st20_bytes_in_line * s->ops.height;
  s->st20_fb_size = s->st20_frame_size;
  s->st20_frame_bitmap_size = (UT20_SPLIT_PKTS + 7) / 8;
  s->ops.linesize = ctx->split_linesize;
  return ut20_hdr_split_init(ctx, nb_rx_desc, 2,
                             single_line ? ST20_PACKING_GPM_SL : ST20_PACKING_BPM);
}

static uint8_t ut20_pixel_byte(uint32_t offset) {
  return offset * 7 + (offset >> 8) + 1;
}

static int ut20_feed_split_range(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                                 uint32_t off, uint32_t len, bool marker) {
  struct st_rx_video_session_impl* s = &ctx->session;
  uint32_t line = s->st20_bytes_in_line;
  uint32_t len1 = RTE_MIN(len, line - off % line);
  uint8_t wire[1500] = {0};
  uint32_t n = sizeof(struct st_rfc4175_video_hdr);
  struct st20_rfc4175_rtp_hdr* rtp = (void*)(wire + n - sizeof(*rtp));

  rtp->base.version = 2;
  rtp->base.marker = marker;
  rtp->base.seq_number = htons((uint16_t)seq);
  rtp->base.tmstamp = htonl(ts);
  rtp->seq_number_ext = htons((uint16_t)(seq >> 16));
  rtp->row_number = htons(off / line);
  rtp->row_offset = htons(off % line / 5 * 2);
  rtp->row_length = htons(len1);
  if (len1 < len) {
    struct st20_rfc4175_extra_rtp_hdr* extra = (void*)(wire + n);
    rtp->row_offset |= htons(ST20_SRD_OFFSET_CONTINUATION);
    extra->row_number = htons(off / line + 1);
    extra->row_length = htons(len - len1);
    n += sizeof(*extra);
  }
  for (uint32_t i = 0; i < len; i++) wire[n++] = ut20_pixel_byte(off + i);

  struct rte_mbuf* hdr = rte_pktmbuf_alloc(ut_pool());
  if (!hdr) return -ENOMEM;
  struct rte_mbuf* pay = rte_mbuf_raw_alloc(ctx->hdr_split_pool->mp);
  if (!pay) {
    rte_pktmbuf_free(hdr);
    return -ENOBUFS;
  }
  hdr->data_len = 128;
  memcpy(rte_pktmbuf_mtod(hdr, void*), wire, 128);
  pay->data_len = n > 128 ? n - 128 : 0;
  memcpy(rte_pktmbuf_mtod(pay, void*), wire + 128, pay->data_len);
  hdr->next = pay;
  hdr->nb_segs = 2;
  hdr->pkt_len = n;
  int rc = rv_handle_hdr_split_pkt(s, hdr, MTL_SESSION_PORT_P, true);
  rte_pktmbuf_free(hdr);
  return rc;
}

int ut20_feed_split_st2110(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, int pkt) {
  struct st_rx_video_session_impl* s = &ctx->session;
  bool single_line = s->ops.packing == ST20_PACKING_GPM_SL;
  uint32_t line = s->st20_bytes_in_line;
  /* 1228 pixels in packets of 1025, 1025 and 1020 bytes, or 1260 bytes over the lines */
  uint32_t off = single_line ? pkt / 3 * line + pkt % 3 * 1025 : pkt * 1260u;
  uint32_t len = single_line ? RTE_MIN(1025u, line - off % line) : 1260u;
  return ut20_feed_split_range(ctx, seq, ts, off, len, pkt == UT20_SPLIT_PKTS - 1);
}

int ut20_feed_split_st2110_empty(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, int pkt) {
  return ut20_feed_split_range(ctx, seq, ts, pkt * 1260, 0, false);
}

int ut20_start_pcap_gpu(ut20_test_ctx* ctx) {
  struct st_rx_video_session_impl* s = &ctx->session;

  /* only tested for NULL */
  s->hdr_split_info.gpu_scatter = (struct mt_gpu_scatter*)(uintptr_t)0x1;
  int ret = rv_start_pcap(s, MTL_SESSION_PORT_P, 1, false, NULL);
  s->hdr_split_info.gpu_scatter = NULL;
  return ret;
}

int ut20_split_st2110_wrong_bytes(const ut20_test_ctx* ctx) {
  const uint8_t* frame = ctx->last_frame;
  int wrong = 0;

  for (uint32_t i = 0; i < ctx->session.st20_frame_size; i++)
    wrong += frame[i] != ut20_pixel_byte(i);
  return wrong;
}

int ut20_split_st2110_frame_pos(const ut20_test_ctx* ctx) {
  const struct mt_hdr_split_slots* slots = ctx->session.hdr_split_info.slots;
  return (int)(((uint8_t*)ctx->last_frame - (uint8_t*)slots->frames) /
               slots->frame_stride);
}

int ut20_split_st2110_last_slot_room(ut20_test_ctx* ctx) {
  const struct mt_hdr_split_slots* slots = ctx->session.hdr_split_info.slots;
  return (int)slots->frame_stride - (int)slots->data_offs[slots->mbufs_per_frame - 1] -
         (int)mt_if_hdr_split_nic_buf_len(&ctx->impl.inf[MTL_PORT_P]);
}

int ut20_split_st2110_refs(const ut20_test_ctx* ctx, int pos) {
  const struct mt_hdr_split_slots* slots = ctx->session.hdr_split_info.slots;
  const uint8_t* addr = (uint8_t*)slots->frames + pos * slots->frame_stride;
  int refs = 0;

  for (int i = 0; i < ctx->session.st20_frames_cnt; i++)
    if (ctx->frames[i].addr == addr) refs += rte_atomic32_read(&ctx->frames[i].refcnt);
  return refs;
}

void ut20_split_st2110_hold(ut20_test_ctx* ctx) {
  ctx->hold_frames = true;
}

void* ut20_share_frame_addr(ut20_test_ctx* ctx) {
  struct st_frame_trans* frames = ctx->session.st20_frames;
  int other = frames[0].addr == ctx->last_frame;
  frames[other].addr = ctx->last_frame;
  rte_atomic32_set(&frames[other].refcnt, 1);
  return ctx->last_frame;
}

void ut20_split_st2110_release(ut20_test_ctx* ctx) {
  ut20_release_frame(ctx, ctx->last_frame);
}

void ut20_ctx_set_receive_incomplete(ut20_test_ctx* ctx) {
  ctx->session.ops.flags |= ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
}

void ut20_ctx_set_data_path_only(ut20_test_ctx* ctx) {
  ctx->session.ops.flags |= ST20_RX_FLAG_DATA_PATH_ONLY;
}

int ut20_feed_slotted_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                          uint16_t line_num, bool marker) {
  return ut20_feed_slotted_pkt_len(ctx, seq, ts, line_num, marker, UT20_PAYLOAD_PER_PKT);
}

int ut20_feed_slotted_pkt_len(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                              uint16_t line_num, bool marker, uint16_t row_length) {
  struct st_rx_video_session_impl* s = &ctx->session;
  size_t hdr_len =
      sizeof(struct st_rfc4175_video_hdr) - sizeof(struct st20_rfc4175_rtp_hdr);
  struct rte_mbuf* hdr = rte_pktmbuf_alloc(ut_pool());
  if (!hdr) return -ENOMEM;
  struct rte_mbuf* pay = rte_mbuf_raw_alloc(ctx->hdr_split_pool->mp);
  if (!pay) {
    rte_pktmbuf_free(hdr);
    return -ENOBUFS;
  }

  memset(rte_pktmbuf_mtod(hdr, void*), 0, hdr_len);
  hdr->data_len = hdr_len;

  struct st20_rfc4175_rtp_hdr* rtp = rte_pktmbuf_mtod(pay, struct st20_rfc4175_rtp_hdr*);
  memset(rtp, 0, sizeof(*rtp));
  rtp->base.version = 2;
  rtp->base.marker = marker;
  rtp->base.seq_number = htons((uint16_t)(seq & 0xFFFF));
  rtp->base.tmstamp = htonl(ts);
  rtp->seq_number_ext = htons((uint16_t)(seq >> 16));
  rtp->row_number = htons(line_num);
  rtp->row_length = htons(row_length);
  memset(&rtp[1], line_num, UT20_PAYLOAD_PER_PKT);
  pay->data_len = sizeof(*rtp) + UT20_PAYLOAD_PER_PKT;

  hdr->next = pay;
  hdr->nb_segs = 2;
  hdr->pkt_len = hdr->data_len + pay->data_len;
  int rc = rv_handle_hdr_split_pkt(s, hdr, MTL_SESSION_PORT_P, true);
  rte_pktmbuf_free(hdr);
  return rc;
}

void ut20_hdr_split_skip_slot(ut20_test_ctx* ctx) {
  rte_pktmbuf_free(rte_mbuf_raw_alloc(ctx->hdr_split_pool->mp));
}

int ut20_hdr_split_frame_row(const ut20_test_ctx* ctx, int pkt_idx) {
  const struct st20_rfc4175_rtp_hdr* rtp =
      (const struct st20_rfc4175_rtp_hdr*)((const uint8_t*)ctx->last_frame +
                                           (size_t)pkt_idx *
                                               ctx->session.hdr_split_info.slots->stride);
  return ntohs(rtp->row_number);
}

uint64_t ut20_stat_wrong_payload_hdr_split(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_wrong_payload_hdr_split;
}

uint64_t ut20_stat_copy_hdr_split(const ut20_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_copy_hdr_split;
}

int ut20_hdr_split_uinit_hw(ut20_test_ctx* ctx, int put_ret) {
  /* rv_uinit_hw() only hands the entry to the put */
  ctx->session.rxq[MTL_SESSION_PORT_P] = (struct mt_rxq_entry*)(uintptr_t)0x1;
  ut20_rxq_put_ret = put_ret;
  int ret = rv_uinit_hw(&ctx->session);
  ut20_rxq_put_ret = 0;
  return ret;
}

bool ut20_hdr_split_slots_kept(const ut20_test_ctx* ctx) {
  return ctx->session.hdr_split_info.slots_kept;
}

int ut20_hdr_split_update_src(ut20_test_ctx* ctx) {
  struct st_rx_source_info src;

  memset(&src, 0, sizeof(src));
  ut20_rxq_get_fails = true;
  int ret = rv_update_src(&ctx->mgr, &ctx->session, &src);
  ut20_rxq_get_fails = false;
  return ret;
}

int ut20_hdr_split_uinit(ut20_test_ctx* ctx) {
  return rv_hdr_split_uinit(&ctx->session);
}

bool ut20_hdr_split_frames_allocated(const ut20_test_ctx* ctx) {
  const struct mt_hdr_split_slots* slots = ctx->session.hdr_split_info.slots;
  return slots && slots->frames;
}

static int ut20_ops_notify_frame(void* priv, void* frame,
                                 struct st20_rx_frame_meta* meta) {
  (void)priv;
  (void)frame;
  (void)meta;
  return 0;
}

static int ut20_ops_notify_detected(void* priv, const struct st20_detect_meta* meta,
                                    struct st20_detect_reply* reply) {
  (void)priv;
  (void)meta;
  (void)reply;
  return 0;
}

int ut20_ops_check_hdr_split(uint32_t flags) {
  struct st20_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ops.num_port = 1;
  ops.ip_addr[MTL_SESSION_PORT_P][0] = 239;
  ops.ip_addr[MTL_SESSION_PORT_P][3] = 1;
  ops.type = ST20_TYPE_FRAME_LEVEL;
  ops.framebuff_cnt = 2;
  ops.notify_frame_ready = ut20_ops_notify_frame;
  ops.notify_detected = ut20_ops_notify_detected;
  ops.flags = ST20_RX_FLAG_HDR_SPLIT | flags;
  return rv_ops_check(&ops);
}

int ut20_ctx_use_gpu(ut20_test_ctx* ctx) {
  ut_ze_reset();
  ctx->gpu = ut_gpu_init(0, 0);
  if (!ctx->gpu) return -EIO;
  ctx->session.ops.gpu_direct_framebuffer_in_vram_device_address = true;
  ctx->session.ops.gpu_context = ctx->gpu;
  ctx->impl.page_size = 4096;
  return 0;
}

void ut20_dma_map_fail(bool fail) {
  ut20_dma_map_fails = fail;
}

int ut20_dma_mapped(void) {
  return ut20_dma_maps;
}

void ut20_ctx_set_split_linesize(ut20_test_ctx* ctx, uint32_t linesize) {
  ctx->split_linesize = linesize;
}

int ut20_ctx_split_packing(ut20_test_ctx* ctx, int packing, uint16_t max_pkt) {
  ctx->impl.pkt_udp_suggest_max_size = max_pkt;
  ctx->impl.user_para.hdr_split_mode = MTL_HDR_SPLIT_UDP;
  int ret = ut20_hdr_split_init(ctx, 4, 2, (enum st20_packing)packing);
  return ret < 0 ? ret : (int)ctx->session.hdr_split_info.pkt_len;
}

void ut20_ctx_set_split_ext_frame(ut20_test_ctx* ctx, void* addr, uint64_t iova,
                                  size_t len) {
  ctx->split_ext_frame.buf_addr = addr;
  ctx->split_ext_frame.buf_iova = iova;
  ctx->split_ext_frame.buf_len = len;
  ctx->session.ops.ext_frames = &ctx->split_ext_frame;
}

const void* ut20_split_frames(const ut20_test_ctx* ctx) {
  return ctx->session.hdr_split_info.slots->frames;
}

int ut20_split_sync(ut20_test_ctx* ctx, ptrdiff_t off) {
  struct st_rx_video_session_handle_impl handle = {.type = MT_HANDLE_RX_VIDEO,
                                                   .impl = &ctx->session};
  void* addr = ctx->last_frame;

  if (off) addr = (uint8_t*)ctx->session.hdr_split_info.slots->frames + off;
  return st20_rx_sync_framebuff(&handle, addr);
}

int ut20_split_put_frame(ut20_test_ctx* ctx) {
  struct st_rx_video_session_impl* s = &ctx->session;

  for (int i = 0; i < s->st20_frames_cnt; i++)
    if (s->st20_frames[i].addr == ctx->last_frame)
      return rv_frames_put(s, &s->st20_frames[i]);
  return -ENOENT;
}

bool ut20_split_gpu_poll(ut20_test_ctx* ctx, uint64_t* awake) {
  struct st_rx_video_hdr_split_info* hs = &ctx->session.hdr_split_info;
  bool poll = rv_hdr_split_gpu_poll(hs);

  memcpy(awake, (uint8_t*)hs->slots->frames + hs->gpu_map_size - sizeof(*awake),
         sizeof(*awake));
  return poll;
}

int ut20_feed_bad_split(ut20_test_ctx* ctx, enum ut20_bad_split bad) {
  struct st_rx_video_hdr_split_info* hs = &ctx->session.hdr_split_info;
  struct rte_mbuf* hdr = rte_pktmbuf_alloc(ut_pool());
  if (!hdr) return -ENOMEM;
  struct rte_mbuf* pay = NULL;

  memset(rte_pktmbuf_mtod(hdr, void*), 0, 128);
  hdr->data_len = 128;
  if (bad == UT20_BAD_SPLIT_SCRATCH || bad == UT20_BAD_SPLIT_NO_HDR_ROOM) {
    /* the last mbufs of the pool have no slot, they point to the scratch buffer */
    uint32_t nb_slots = hs->slots->nb_slots;
    if (bad == UT20_BAD_SPLIT_SCRATCH) pay = ctx->hdr_split_pool->mbufs[nb_slots];
    if (!pay) pay = ctx->hdr_split_pool->mbufs[0];
    if (bad == UT20_BAD_SPLIT_NO_HDR_ROOM) hdr->data_len = 60;
    pay->data_len = 100;
  } else if (bad != UT20_BAD_SPLIT_UNSPLIT) {
    pay = ctx->hdr_split_pool->mbufs[0];
    pay->data_len = bad == UT20_BAD_SPLIT_SHORT ? 4 : hs->slot_size + 1;
  }
  hdr->next = pay;
  int rc = rv_handle_hdr_split_pkt(&ctx->session, hdr, MTL_SESSION_PORT_P, true);
  hdr->next = NULL; /* the pool still owns pay */
  rte_pktmbuf_free(hdr);
  return rc;
}
