/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * C harness for ST30 (audio) RX redundancy unit tests (session layer).
 */

#include <rte_atomic.h>
#include <stdlib.h>
#include <string.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "common/ut_rx_wire.h"
/* The session gets the queue and the group of the port's wire, without a NIC. */
#define mt_rxq_get ut30_rxq_get
#define mt_rxq_put ut30_rxq_put
#define mt_mcast_join ut30_mcast_join
#define mt_mcast_leave ut30_mcast_leave
#include "datapath/mt_queue.h"
static uint16_t ut30_rxq_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts,
                               const uint16_t nb_pkts);
#define mt_rxq_burst ut30_rxq_burst
#include "st2110/st_rx_audio_session.c"
#undef mt_rxq_get
#undef mt_rxq_put
#undef mt_rxq_burst
#undef mt_mcast_join
#undef mt_mcast_leave

/* ── tuning constants ─────────────────────────────────────────────────── */

#define UT30_FRAME_COUNT 2
#define UT30_FRAME_STORAGE 8
#define UT30_FRAME_CAPACITY 8192

/*
 * Audio config: 2-channel 48 kHz PCM16 @ 1 ms ptime.
 * Payload per packet = 48000 * 0.001 * 2ch * 2bytes = 192 bytes.
 */
#define UT30_CHANNELS 2
#define UT30_PKT_PAYLOAD 192

/* Bytes kept past the declared bitmap. A helper that trusts the packet index
 * writes into them, and ut30_bitmap_guard_intact() sees it. */
#define UT30_BITMAP_GUARD 16

/* ── opaque context ───────────────────────────────────────────────────── */

struct ut30_test_ctx {
  struct mtl_main_impl impl;
  struct st_rx_audio_sessions_mgr mgr;
  struct st_rx_audio_session_impl session;

  struct st_frame_trans frames[UT30_FRAME_STORAGE];
  uint8_t frame_storage[UT30_FRAME_STORAGE][UT30_FRAME_CAPACITY];
  uint8_t* bitmap_storage;
  size_t bitmap_alloc_bytes; /* declared size plus UT30_BITMAP_GUARD */

  bool hold_frames;
  struct st_rx_audio_session_handle_impl handle;

  uint64_t frames_complete;
  uint64_t frames_corrupted;
  enum st_frame_status last_status;

  /* ordered log of delivered frames for timeline assertions */
  uint64_t rec_ts[64];
  int rec_status[64];
  const void* rec_addr[64];
  int rec_n;
};

#include "session/st30_harness.h"

/* ── PTP time stub ────────────────────────────────────────────────────── */

static uint64_t ut30_ptp_time(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)port;
  impl->ptp_usync += 1000;
  return impl->ptp_usync;
}

/* ── frame-ready callback ─────────────────────────────────────────────── */

static int ut30_notify_frame_ready(void* priv, void* frame,
                                   struct st30_rx_frame_meta* meta) {
  ut30_test_ctx* ctx = priv;
  if (!ctx || !frame) return 0;

  if (meta) {
    ctx->last_status = meta->status;
    if (meta->status == ST_FRAME_STATUS_CORRUPTED)
      ctx->frames_corrupted++;
    else
      ctx->frames_complete++;
    if (ctx->rec_n < (int)(sizeof(ctx->rec_ts) / sizeof(ctx->rec_ts[0]))) {
      ctx->rec_ts[ctx->rec_n] = meta->timestamp;
      ctx->rec_status[ctx->rec_n] = meta->status;
      ctx->rec_addr[ctx->rec_n] = frame;
      ctx->rec_n++;
    }
  }

  if (ctx->hold_frames) return 0;

  struct st_rx_audio_session_impl* s = &ctx->session;
  for (int i = 0; i < s->st30_frames_cnt; i++) {
    if (!s->st30_frames) break;
    if (s->st30_frames[i].addr == frame) {
      rte_atomic32_dec(&s->st30_frames[i].refcnt);
      break;
    }
  }
  return 0;
}

/* ── init (delegates to common) ───────────────────────────────────────── */

int ut30_init(void) {
  return ut_eal_init();
}

/* ── context create / destroy ─────────────────────────────────────────── */

ut30_test_ctx* ut30_ctx_create(int num_port) {
  ut30_test_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ut_rxw_reset();

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.tsc_hz = rte_get_tsc_hz();
  ctx->impl.ptp_usync = 0;
  for (int i = 0; i < MTL_PORT_MAX; i++) {
    ctx->impl.inf[i].parent = &ctx->impl;
    ctx->impl.inf[i].port = i;
    ctx->impl.inf[i].ptp_get_time_fn = ut30_ptp_time;
  }

  ctx->mgr.parent = &ctx->impl;
  ctx->mgr.idx = 0;

  for (int i = 0; i < UT30_FRAME_STORAGE; i++) {
    memset(&ctx->frames[i], 0, sizeof(ctx->frames[i]));
    ctx->frames[i].idx = i;
    ctx->frames[i].addr = ctx->frame_storage[i];
    rte_atomic32_set(&ctx->frames[i].refcnt, 0);
  }

  struct st_rx_audio_session_impl* s = &ctx->session;
  s->idx = 0;
  s->socket_id = rte_socket_id();
  s->mgr = &ctx->mgr;
  s->attached = true;
  s->usdt_dump_fd = -1;

  s->ops.type = ST30_TYPE_FRAME_LEVEL;
  s->ops.num_port = num_port;
  s->ops.channel = UT30_CHANNELS;
  s->ops.sampling = ST30_SAMPLING_48K;
  s->ops.fmt = ST30_FMT_PCM16;
  s->ops.ptime = ST30_PTIME_1MS;
  s->ops.framebuff_cnt = UT30_FRAME_COUNT;
  s->ops.notify_frame_ready = ut30_notify_frame_ready;
  s->ops.priv = ctx;
  s->ops.name = "ut30_test";
  s->ops.payload_type = 0;
  s->ops.ssrc = 0;

  s->st30_frames = ctx->frames;
  s->st30_frames_cnt = UT30_FRAME_COUNT;

  s->pkt_len = UT30_PKT_PAYLOAD;
  size_t pkt_multiple = UT30_FRAME_CAPACITY / UT30_PKT_PAYLOAD;
  if (!pkt_multiple) pkt_multiple = 1;
  s->st30_total_pkts = (int)pkt_multiple;
  s->st30_frame_size = pkt_multiple * UT30_PKT_PAYLOAD;
  s->ops.framebuff_size = (uint32_t)s->st30_frame_size;
  s->st30_pkt_size = UT30_PKT_PAYLOAD + sizeof(struct st_rfc3550_audio_hdr);
  s->rtp_ticks_per_frame =
      (uint32_t)(s->st30_frame_size / (st30_get_sample_size(s->ops.fmt) * UT30_CHANNELS));
  s->samples_per_pkt =
      (uint32_t)(s->pkt_len / (st30_get_sample_size(s->ops.fmt) * UT30_CHANNELS));
  size_t bitmap_size = ((size_t)s->st30_total_pkts + 7) / 8;
  ctx->bitmap_alloc_bytes = bitmap_size + UT30_BITMAP_GUARD;
  ctx->bitmap_storage = calloc(1, ctx->bitmap_alloc_bytes);
  if (!ctx->bitmap_storage) {
    free(ctx);
    return NULL;
  }
  s->frame_bitmap = ctx->bitmap_storage;
  s->frame_bitmap_size = bitmap_size;

  s->port_maps[MTL_SESSION_PORT_P] = MTL_PORT_P;
  s->port_maps[MTL_SESSION_PORT_R] = MTL_PORT_R;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    s->priv[i].session = s;
    s->priv[i].impl = &ctx->impl;
    s->priv[i].s_port = (enum mtl_session_port)i;
  }

  rx_audio_session_reset(s, false);
  return ctx;
}

struct mt_rxq_entry* ut30_rxq_get(struct mtl_main_impl* impl, enum mtl_port port,
                                  struct mt_rxq_flow* flow) {
  (void)impl;
  return ut_rxw_get(port, flow);
}

int ut30_rxq_put(struct mt_rxq_entry* entry) {
  ut_rxw_put(entry);
  return 0;
}

static uint16_t ut30_rxq_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts,
                               const uint16_t nb_pkts) {
  uint16_t rx = 0;
  ut_rxw_burst(entry, rx_pkts, nb_pkts, &rx);
  return rx;
}

int ut30_mcast_join(struct mtl_main_impl* impl, uint32_t group_addr, uint32_t source_addr,
                    enum mtl_port port) {
  (void)impl;
  return ut_rxw_join(group_addr, source_addr, port);
}

int ut30_mcast_leave(struct mtl_main_impl* impl, uint32_t group_addr,
                     uint32_t source_addr, enum mtl_port port) {
  (void)impl;
  (void)source_addr;
  return ut_rxw_leave(group_addr, port);
}

void ut30_ctx_destroy(ut30_test_ctx* ctx) {
  if (!ctx) return;
  ut_rxw_reset();
  if (ctx->session.st30_rtps_ring) rte_ring_free(ctx->session.st30_rtps_ring);
  free(ctx->bitmap_storage);
  free(ctx);
}

/* ── mbuf builder ─────────────────────────────────────────────────────── */

static struct rte_mbuf* make_audio_mbuf_full(uint16_t seq, uint32_t ts, uint8_t pt,
                                             uint32_t ssrc, uint32_t payload_len) {
  struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());
  if (!m) return NULL;

  size_t total = sizeof(struct st_rfc3550_audio_hdr) + payload_len;

  if (rte_pktmbuf_tailroom(m) < total) {
    rte_pktmbuf_free(m);
    return NULL;
  }

  uint8_t* buf = rte_pktmbuf_mtod(m, uint8_t*);
  memset(buf, 0, total);

  size_t hdr_offset =
      sizeof(struct st_rfc3550_audio_hdr) - sizeof(struct st_rfc3550_rtp_hdr);
  struct st_rfc3550_rtp_hdr* rtp = (struct st_rfc3550_rtp_hdr*)(buf + hdr_offset);
  rtp->version = 2;
  rtp->seq_number = htons(seq);
  rtp->tmstamp = htonl(ts);
  rtp->ssrc = htonl(ssrc);
  rtp->payload_type = pt;
  rtp->marker = 0;

  m->data_len = total;
  m->pkt_len = total;
  return m;
}

static struct rte_mbuf* make_audio_mbuf(uint16_t seq, uint32_t ts) {
  return make_audio_mbuf_full(seq, ts, 0, 0, UT30_PKT_PAYLOAD);
}

/* ── feed functions ───────────────────────────────────────────────────── */

int ut30_feed_pkt(ut30_test_ctx* ctx, uint16_t seq, uint32_t ts,
                  enum mtl_session_port port) {
  return ut30_feed_pkt_fill(ctx, seq, ts, port, 0);
}

void ut30_feed_burst(ut30_test_ctx* ctx, uint16_t seq_start, int count, uint32_t ts,
                     enum mtl_session_port port) {
  uint32_t spp = ctx->session.samples_per_pkt;
  for (int i = 0; i < count; i++) {
    ut30_feed_pkt(ctx, seq_start + i, ts + (uint32_t)i * spp, port);
  }
}

int ut30_feed_pkt_fill(ut30_test_ctx* ctx, uint16_t seq, uint32_t ts,
                       enum mtl_session_port port, uint8_t fill) {
  struct rte_mbuf* m = make_audio_mbuf(seq, ts);
  if (!m) return -1;
  memset(rte_pktmbuf_mtod(m, uint8_t*) + sizeof(struct st_rfc3550_audio_hdr), fill,
         UT30_PKT_PAYLOAD);
  int rc = rx_audio_session_handle_frame_pkt(&ctx->impl, &ctx->session, m, port);
  rte_pktmbuf_free(m);
  return rc;
}

int ut30_feed_pkt_pt(ut30_test_ctx* ctx, uint16_t seq, uint32_t ts,
                     enum mtl_session_port port, uint8_t payload_type) {
  struct rte_mbuf* m = make_audio_mbuf_full(seq, ts, payload_type, 0, UT30_PKT_PAYLOAD);
  if (!m) return -1;
  int rc = rx_audio_session_handle_frame_pkt(&ctx->impl, &ctx->session, m, port);
  rte_pktmbuf_free(m);
  return rc;
}

int ut30_feed_pkt_ssrc(ut30_test_ctx* ctx, uint16_t seq, uint32_t ts,
                       enum mtl_session_port port, uint32_t ssrc) {
  struct rte_mbuf* m = make_audio_mbuf_full(seq, ts, 0, ssrc, UT30_PKT_PAYLOAD);
  if (!m) return -1;
  int rc = rx_audio_session_handle_frame_pkt(&ctx->impl, &ctx->session, m, port);
  rte_pktmbuf_free(m);
  return rc;
}

int ut30_feed_pkt_len(ut30_test_ctx* ctx, uint16_t seq, uint32_t ts,
                      enum mtl_session_port port, uint32_t payload_len) {
  struct rte_mbuf* m = make_audio_mbuf_full(seq, ts, 0, 0, payload_len);
  if (!m) return -1;
  int rc = rx_audio_session_handle_frame_pkt(&ctx->impl, &ctx->session, m, port);
  rte_pktmbuf_free(m);
  return rc;
}

int ut30_feed_pkt_via_wrapper(ut30_test_ctx* ctx, uint16_t seq, uint32_t ts,
                              enum mtl_session_port port, uint8_t pt, uint32_t ssrc,
                              uint32_t payload_len) {
  struct rte_mbuf* m = make_audio_mbuf_full(seq, ts, pt, ssrc, payload_len);
  if (!m) return -1;
  struct rte_mbuf* mbufs[1] = {m};
  int rc = rx_audio_session_handle_mbuf(&ctx->session.priv[port], mbufs, 1);
  rte_pktmbuf_free(m);
  return rc;
}

/* ── config setters ───────────────────────────────────────────────────── */

void ut30_ctx_set_pt(ut30_test_ctx* ctx, uint8_t pt) {
  ctx->session.ops.payload_type = pt;
}

void ut30_ctx_set_ssrc(ut30_test_ctx* ctx, uint32_t ssrc) {
  ctx->session.ops.ssrc = ssrc;
}

void ut30_ctx_set_flags(ut30_test_ctx* ctx, uint32_t flags) {
  ctx->session.ops.flags = flags;
}

/* ── stat accessors ───────────────────────────────────────────────────── */

uint64_t ut30_stat_unrecovered(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_unrecovered;
}

uint64_t ut30_stat_redundant(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_redundant;
}

uint64_t ut30_stat_received(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_received;
}

uint64_t ut30_stat_lost_pkts(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_lost_packets;
}

int ut30_session_seq_id(const ut30_test_ctx* ctx) {
  return ctx->session.session_seq_id;
}

int ut30_frames_received(const ut30_test_ctx* ctx) {
  return rte_atomic32_read(&ctx->session.stat_frames_received);
}

uint64_t ut30_frames_complete(const ut30_test_ctx* ctx) {
  return ctx->frames_complete;
}

uint64_t ut30_frames_corrupted(const ut30_test_ctx* ctx) {
  return ctx->frames_corrupted;
}

int ut30_last_frame_status(const ut30_test_ctx* ctx) {
  return ctx->last_status;
}

void ut30_reset(ut30_test_ctx* ctx) {
  rx_audio_session_reset(&ctx->session, false);
}

int ut30_pkts_per_frame(const ut30_test_ctx* ctx) {
  return ctx->session.st30_total_pkts;
}

uint32_t ut30_pkt_len(const ut30_test_ctx* ctx) {
  return ctx->session.pkt_len;
}

uint32_t ut30_samples_per_pkt(const ut30_test_ctx* ctx) {
  return ctx->session.samples_per_pkt;
}

void ut30_set_samples_per_pkt(ut30_test_ctx* ctx, uint32_t spp) {
  ctx->session.samples_per_pkt = spp;
}

bool ut30_bitmap_guard_intact(const ut30_test_ctx* ctx) {
  for (size_t i = ctx->session.frame_bitmap_size; i < ctx->bitmap_alloc_bytes; i++) {
    if (ctx->bitmap_storage[i] != 0) return false;
  }
  return true;
}

bool ut30_spare_frame_storage_intact(const ut30_test_ctx* ctx) {
  for (int i = ctx->session.st30_frames_cnt; i < UT30_FRAME_STORAGE; i++) {
    for (size_t j = 0; j < UT30_FRAME_CAPACITY; j++) {
      if (ctx->frame_storage[i][j] != 0) return false;
    }
  }
  return true;
}

int ut30_frame_log_count(const ut30_test_ctx* ctx) {
  return ctx->rec_n;
}

uint64_t ut30_frame_log_ts(const ut30_test_ctx* ctx, int i) {
  if (i < 0 || i >= ctx->rec_n) return 0;
  return ctx->rec_ts[i];
}

int ut30_frame_log_status(const ut30_test_ctx* ctx, int i) {
  if (i < 0 || i >= ctx->rec_n) return -1;
  return ctx->rec_status[i];
}

const void* ut30_frame_log_addr(const ut30_test_ctx* ctx, int i) {
  if (i < 0 || i >= ctx->rec_n) return NULL;
  return ctx->rec_addr[i];
}

uint64_t ut30_stat_port_pkts(const ut30_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].packets;
}

uint64_t ut30_stat_port_frames(const ut30_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].frames;
}

uint64_t ut30_stat_port_bytes(const ut30_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].bytes;
}

uint64_t ut30_stat_port_lost(const ut30_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].lost_packets;
}

uint64_t ut30_stat_port_reordered(const ut30_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].reordered_packets;
}

uint64_t ut30_stat_port_duplicates(const ut30_test_ctx* ctx, enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].duplicates_same_port;
}

uint64_t ut30_stat_port_err_packets(const ut30_test_ctx* ctx,
                                    enum mtl_session_port port) {
  return ctx->session.port_user_stats.common.port[port].err_packets;
}

uint64_t ut30_stat_frames_incomplete(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_frames_incomplete;
}

uint64_t ut30_stat_wrong_pt(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_wrong_pt_dropped;
}

uint64_t ut30_stat_wrong_ssrc(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_pkts_wrong_ssrc_dropped;
}

uint64_t ut30_stat_len_mismatch(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_pkts_len_mismatch_dropped;
}

uint64_t ut30_stat_slot_get_frame_fail(const ut30_test_ctx* ctx) {
  return ctx->session.port_user_stats.stat_slot_get_frame_fail;
}

void ut30_set_hold_frames(ut30_test_ctx* ctx, bool hold) {
  bool was_holding = ctx->hold_frames;
  ctx->hold_frames = hold;
  if (was_holding && !hold) {
    for (int i = 0; i < ctx->session.st30_frames_cnt; i++) {
      rte_atomic32_set(&ctx->frames[i].refcnt, 0);
    }
  }
}

void* ut30_detach_frames(ut30_test_ctx* ctx) {
  void* saved = ctx->session.st30_frames;
  ctx->session.st30_frames = NULL;
  return saved;
}

void ut30_reattach_frames(ut30_test_ctx* ctx, void* frames) {
  ctx->session.st30_frames = frames;
}

/* the app takes each pkt at once, so the ring never fills */
static int ut30_notify_rtp_ready(void* priv) {
  ut30_test_ctx* ctx = priv;
  void* m = NULL;

  while (rte_ring_sc_dequeue(ctx->session.st30_rtps_ring, &m) == 0)
    rte_pktmbuf_free((struct rte_mbuf*)m);
  return 0;
}

void ut30_ctx_enable_rtp(ut30_test_ctx* ctx) {
  struct st_rx_audio_session_impl* s = &ctx->session;
  char ring_name[32];

  snprintf(ring_name, sizeof(ring_name), "ut30_rtp_%p", (void*)ctx);
  s->st30_rtps_ring =
      rte_ring_create(ring_name, 128, s->socket_id, RING_F_SP_ENQ | RING_F_SC_DEQ);
  s->ops.type = ST30_TYPE_RTP_LEVEL;
  s->ops.notify_rtp_ready = ut30_notify_rtp_ready;
}

void ut30_bump_slot_get_frame_fail(ut30_test_ctx* ctx, uint64_t n) {
  ctx->session.port_user_stats.stat_slot_get_frame_fail += n;
}

void ut30_feed_full_frame(ut30_test_ctx* ctx, uint16_t seq_start, uint32_t ts_start,
                          enum mtl_session_port port) {
  int pkts = ctx->session.st30_total_pkts;
  uint32_t spp = ctx->session.samples_per_pkt;
  for (int i = 0; i < pkts; i++) {
    ut30_feed_pkt(ctx, (uint16_t)(seq_start + i), ts_start + (uint32_t)i * spp, port);
  }
}

st30_rx_handle ut30_handle(ut30_test_ctx* ctx) {
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0);

  sch->rx_a_mgr.parent = &ctx->impl;
  rte_spinlock_init(&sch->rx_a_mgr.mutex[ctx->session.idx]);
  sch->rx_a_mgr.sessions[ctx->session.idx] = &ctx->session;
  ctx->handle.parent = &ctx->impl;
  ctx->handle.type = MT_HANDLE_RX_AUDIO;
  ctx->handle.sch = sch;
  ctx->handle.impl = &ctx->session;
  return &ctx->handle;
}

int ut30_update_source(ut30_test_ctx* ctx, struct st_rx_source_info* src) {
  return st30_rx_update_source(ut30_handle(ctx), src);
}

int ut30_queue_meta(ut30_test_ctx* ctx, struct st_queue_meta* meta) {
  return st30_rx_get_queue_meta(ut30_handle(ctx), meta);
}

void ut30_wire_send_pkt(ut30_test_ctx* ctx, uint16_t seq, uint32_t ts,
                        enum mtl_session_port port, const uint8_t ip[MTL_IP_ADDR_LEN],
                        uint16_t udp_port) {
  struct st_rx_audio_session_impl* s = &ctx->session;
  struct rte_mbuf* m = make_audio_mbuf(seq, ts);
  uint32_t addr;

  memcpy(&addr, ip, sizeof(addr));
  if (m) ut_rxw_send(mt_port_logic2phy(s->port_maps, port), ntohl(addr), udp_port, m);
}

void ut30_wire_poll(ut30_test_ctx* ctx) {
  for (int i = 0; i < UT_RXW_PKTS; i++) rx_audio_session_tasklet(&ctx->session);
}

void ut30_wire_send_frame(ut30_test_ctx* ctx, uint16_t seq_start, uint32_t ts_start,
                          enum mtl_session_port port, const uint8_t ip[MTL_IP_ADDR_LEN],
                          uint16_t udp_port) {
  struct st_rx_audio_session_impl* s = &ctx->session;

  for (int i = 0; i < s->st30_total_pkts; i++) {
    ut30_wire_send_pkt(ctx, (uint16_t)(seq_start + i),
                       ts_start + (uint32_t)i * s->samples_per_pkt, port, ip, udp_port);
    ut30_wire_poll(ctx);
  }
}

int ut30_redundant_error_threshold(void) {
  return ST_SESSION_REDUNDANT_ERROR_THRESHOLD;
}

void ut30_invoke_rx_audio_session_stat(ut30_test_ctx* ctx) {
  rx_audio_session_stat(&ctx->mgr, &ctx->session);
}

int ut30_ops_check_source(const struct st_rx_source_info* src) {
  struct st30_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ops.num_port = 2;
  memcpy(ops.ip_addr, src->ip_addr, sizeof(ops.ip_addr));
  ops.type = ST30_TYPE_FRAME_LEVEL;
  ops.framebuff_cnt = 2;
  ops.framebuff_size = 1024;
  ops.notify_frame_ready = ut30_notify_frame_ready;
  return rx_audio_ops_check(&ops);
}
