/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Attack harness for the RTCP TX NACK path, see rtcp_attack_harness.h.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "common/ut_common.h"
#include "common/ut_tx_ring.h"
#include "dev/mt_dev.h"

/* rtcp_tx_harness.c compiles mt_rtcp.c too; give this copy private names so
 * the link cannot pick the other one. Mock the burst and read_front. */
#undef MTL_HAS_USDT
#define mt_rtcp_tx_buffer_rtp_packets ut_rtk_tx_buffer_rtp_packets
#define mt_rtcp_tx_buffer_reset ut_rtk_tx_buffer_reset
#define mt_rtcp_tx_parse_rtcp_packet ut_rtk_tx_parse_rtcp_packet
#define mt_rtcp_rx_parse_rtp_packet ut_rtk_rx_parse_rtp_packet
#define mt_rtcp_rx_send_nack_packet ut_rtk_rx_send_nack_packet
#define mt_rtcp_tx_create ut_rtk_tx_create
#define mt_rtcp_tx_free ut_rtk_tx_free
#define mt_rtcp_rx_create ut_rtk_rx_create
#define mt_rtcp_rx_free ut_rtk_rx_free
#define mt_txq_burst ut_rtk_txq_burst
#define mt_u64_fifo_read_front ut_rtk_fifo_read_front
#define mt_txq_get ut_rtk_txq_get
#define mt_txq_put ut_rtk_txq_put
#define mt_txq_flush ut_rtk_txq_flush
#define mt_txq_set_tx_bps ut_rtk_txq_set_tx_bps
#include "mt_stat.h"
#define mt_stat_register(impl, cb, priv, name) \
  ((void)(impl), (void)(cb), (void)(priv), (void)(name))
#define mt_stat_unregister(impl, cb, priv) ((void)(impl), (void)(cb), (void)(priv))
#include "mt_rtcp.c"
#undef mt_stat_unregister
#undef mt_stat_register
#undef mt_txq_set_tx_bps
#undef mt_txq_flush
#undef mt_txq_put
#undef mt_txq_get
#undef mt_txq_burst
#undef mt_u64_fifo_read_front

#include "session/rtcp_attack_harness.h"

int mt_u64_fifo_read_front(struct mt_u64_fifo* fifo, uint64_t* item);

#define UT_RTK_GUARD_SLOTS 16
#define UT_RTK_GUARD_VAL 0xdeadbeefcafef00dULL
#define UT_RTK_SENT_CAP (1u << 18)
#define UT_RTK_PKT_LEN (sizeof(struct mt_udp_hdr) + sizeof(struct st20_rfc4175_rtp_hdr))
#define UT_RTK_HOLD_MAX 256

struct ut_rtk_ctx {
  struct mt_rtcp_tx tx;
  struct ut_txr* queue; /* the NIC queue the retransmits go to, NULL frees them */
  uint64_t queue_ns;
  struct rte_mbuf* held[UT_RTK_HOLD_MAX];
  unsigned int held_cnt;
  struct mt_u64_fifo fifo;
  struct rte_mempool* src_pool;
  struct rte_mempool* copy_pool;
  unsigned int copy_avail_at_create;
  int burst_limit;
  uint32_t sent;
  uint16_t* sent_seq;
  uint16_t* sent_row_length;
  enum mtl_log_level old_log_level;
};

static ut_rtk_ctx* ut_rtk_active;
static uintptr_t ut_rtk_stack_top;
static size_t ut_rtk_stack_depth;

uint16_t ut_rtk_txq_burst(struct mt_txq_entry* entry, struct rte_mbuf** pkts,
                          uint16_t nb) {
  (void)entry;
  ut_rtk_ctx* ctx = ut_rtk_active;
  /* cap before the modeled ring takes them, so it owns exactly what is reported sent */
  uint16_t n = nb;
  if (ctx->burst_limit >= 0 && n > ctx->burst_limit) n = (uint16_t)ctx->burst_limit;
  uint16_t take = n;
  if (ctx->queue) {
    ctx->queue_ns += 1000;
    take = ut_txr_xmit(ctx->queue, pkts, n, ctx->queue_ns);
  }
  for (uint16_t i = 0; i < take; i++) {
    struct st20_rfc4175_rtp_hdr* rtp = rte_pktmbuf_mtod_offset(
        pkts[i], struct st20_rfc4175_rtp_hdr*, sizeof(struct mt_udp_hdr));
    if (ctx->sent < UT_RTK_SENT_CAP) {
      ctx->sent_seq[ctx->sent] = ntohs(rtp->base.seq_number);
      ctx->sent_row_length[ctx->sent] = ntohs(rtp->row_length);
    }
    ctx->sent++;
  }
  if (!ctx->queue) rte_pktmbuf_free_bulk(pkts, take);
  return take;
}

static struct mt_txq_entry ut_rtk_queue_entry;

struct mt_txq_entry* ut_rtk_txq_get(struct mtl_main_impl* impl, enum mtl_port port,
                                    struct mt_txq_flow* flow) {
  (void)impl;
  (void)port;
  (void)flow;
  return &ut_rtk_queue_entry;
}

int ut_rtk_txq_put(struct mt_txq_entry* entry) {
  (void)entry;
  return 0;
}

int ut_rtk_txq_flush(struct mt_txq_entry* entry, struct rte_mbuf* pad) {
  (void)entry;
  (void)pad;
  return 0;
}

static int ut_rtk_set_bps_ret;
static int ut_rtk_set_bps_calls;
static uint64_t ut_rtk_set_bps_last;

int ut_rtk_txq_set_tx_bps(struct mt_txq_entry* entry, uint64_t bytes_per_sec) {
  (void)entry;
  ut_rtk_set_bps_calls++;
  ut_rtk_set_bps_last = bytes_per_sec;
  return ut_rtk_set_bps_ret;
}

__attribute__((noinline)) int ut_rtk_fifo_read_front(struct mt_u64_fifo* fifo,
                                                     uint64_t* item) {
  uintptr_t here = (uintptr_t)__builtin_frame_address(0);
  size_t depth = ut_rtk_stack_top > here ? ut_rtk_stack_top - here : 0;
  if (depth > ut_rtk_stack_depth) ut_rtk_stack_depth = depth;
  return mt_u64_fifo_read_front(fifo, item);
}

int ut_rtk_init(void) {
  return ut_eal_init();
}

static struct rte_mempool* ut_rtk_pool(unsigned int n) {
  static int seq;
  char name[32];
  snprintf(name, sizeof(name), "ut_rtk_%d", seq++);
  return rte_pktmbuf_pool_create(name, n, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE,
                                 rte_socket_id());
}

ut_rtk_ctx* ut_rtk_create(int ring_size, int rfc4175, unsigned int pool_n) {
  ut_rtk_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->fifo.data = calloc(ring_size + UT_RTK_GUARD_SLOTS, sizeof(uint64_t));
  ctx->sent_seq = calloc(UT_RTK_SENT_CAP, sizeof(uint16_t));
  ctx->sent_row_length = calloc(UT_RTK_SENT_CAP, sizeof(uint16_t));
  for (int i = 0; i < UT_RTK_GUARD_SLOTS; i++)
    ctx->fifo.data[ring_size + i] = UT_RTK_GUARD_VAL;
  ctx->fifo.size = ring_size;

  /* A ring of 65535 only probes the stack; it never gets packets. */
  unsigned int src_n = ring_size <= 4096 ? ring_size + 64 : 64;
  ctx->src_pool = ut_rtk_pool(src_n);
  ctx->copy_pool = ut_rtk_pool(pool_n ? pool_n : 4096);
  ctx->copy_avail_at_create = rte_mempool_avail_count(ctx->copy_pool);
  ctx->burst_limit = -1;

  struct mt_rtcp_tx* tx = &ctx->tx;
  tx->active = true;
  tx->mbuf_ring = &ctx->fifo;
  tx->mbuf_pool = ctx->copy_pool;
  tx->payload_format =
      rfc4175 ? MT_RTP_PAYLOAD_FORMAT_RFC4175 : MT_RTP_PAYLOAD_FORMAT_RAW;
  snprintf(tx->name, sizeof(tx->name), "ut_rtk");
  /* restored in ut_rtk_destroy() so later log-capturing suites still see warnings */
  ctx->old_log_level = mt_get_log_global_level();
  mt_set_log_global_level(MTL_LOG_LEVEL_CRIT);
  return ctx;
}

void ut_rtk_destroy(ut_rtk_ctx* ctx) {
  uint64_t item;
  while (mt_u64_fifo_get(&ctx->fifo, &item) >= 0)
    rte_pktmbuf_free((struct rte_mbuf*)item);
  ut_txr_destroy(ctx->queue);
  for (unsigned int i = 0; i < ctx->held_cnt; i++) rte_pktmbuf_free(ctx->held[i]);
  rte_mempool_free(ctx->src_pool);
  rte_mempool_free(ctx->copy_pool);
  free(ctx->fifo.data);
  free(ctx->sent_seq);
  free(ctx->sent_row_length);
  mt_set_log_global_level(ctx->old_log_level);
  free(ctx);
}

int ut_rtk_buffer(ut_rtk_ctx* ctx, uint16_t first, unsigned int n) {
  for (unsigned int i = 0; i < n; i++) {
    struct rte_mbuf* m = rte_pktmbuf_alloc(ctx->src_pool);
    if (!m) return -ENOMEM;
    uint8_t* p = (uint8_t*)rte_pktmbuf_append(m, UT_RTK_PKT_LEN);
    memset(p, 0, UT_RTK_PKT_LEN);
    struct st20_rfc4175_rtp_hdr* rtp =
        (struct st20_rfc4175_rtp_hdr*)(p + sizeof(struct mt_udp_hdr));
    rtp->base.seq_number = htons((uint16_t)(first + i));
    rtp->row_length = htons(1200);
    int ret = ut_rtk_tx_buffer_rtp_packets(&ctx->tx, &m, 1);
    rte_pktmbuf_free(m); /* the ring holds its own reference */
    if (ret < 0) return ret;
  }
  return 0;
}

void ut_rtk_reset(ut_rtk_ctx* ctx) {
  ut_rtk_tx_buffer_reset(&ctx->tx);
}

unsigned int ut_rtk_src_avail(ut_rtk_ctx* ctx) {
  return rte_mempool_avail_count(ctx->src_pool);
}

void ut_rtk_set_burst_limit(ut_rtk_ctx* ctx, int limit) {
  ctx->burst_limit = limit;
}

static __attribute__((noinline)) int ut_rtk_call_parse(ut_rtk_ctx* ctx, void* pkt,
                                                       size_t len) {
  ut_rtk_stack_top = (uintptr_t)__builtin_frame_address(0);
  ut_rtk_stack_depth = 0;
  return ut_rtk_tx_parse_rtcp_packet(&ctx->tx, (struct mt_rtcp_hdr*)pkt, len);
}

static struct ut_rtk_stats ut_rtk_parse_guarded(ut_rtk_ctx* ctx, const uint8_t* bytes,
                                                size_t len) {
  struct ut_rtk_stats s;
  memset(&s, 0, sizeof(s));
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  size_t data_pages = (len + page - 1) / page;
  if (!data_pages) data_pages = 1;
  size_t map_len = (data_pages + 1) * page;
  uint8_t* map =
      mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (map == MAP_FAILED) {
    s.ret = -ENOMEM;
    return s;
  }
  uint8_t* guard = map + data_pages * page;
  mprotect(guard, page, PROT_NONE);
  uint8_t* pkt = guard - len; /* last received byte touches the guard page */
  memcpy(pkt, bytes, len);

  struct mt_rtcp_tx* tx = &ctx->tx;
  uint32_t sent0 = ctx->sent;
  uint32_t nack0 = tx->stat_nack_received, succ0 = tx->stat_rtp_retransmit_succ;
  uint32_t fail0 = tx->stat_rtp_retransmit_fail;
  uint32_t obs0 = tx->stat_rtp_retransmit_fail_obsolete;
  uint32_t read0 = tx->stat_rtp_retransmit_fail_read;
  uint32_t nobuf0 = tx->stat_rtp_retransmit_fail_nobuf;
  uint32_t burst0 = tx->stat_rtp_retransmit_fail_burst;

  ut_rtk_active = ctx;
  s.ret = ut_rtk_call_parse(ctx, pkt, len);
  s.max_stack_depth = ut_rtk_stack_depth;

  s.nack_received = tx->stat_nack_received - nack0;
  s.succ = tx->stat_rtp_retransmit_succ - succ0;
  s.fail = tx->stat_rtp_retransmit_fail - fail0;
  s.fail_obsolete = tx->stat_rtp_retransmit_fail_obsolete - obs0;
  s.fail_read = tx->stat_rtp_retransmit_fail_read - read0;
  s.fail_nobuf = tx->stat_rtp_retransmit_fail_nobuf - nobuf0;
  s.fail_burst = tx->stat_rtp_retransmit_fail_burst - burst0;
  s.sent = ctx->sent - sent0;
  munmap(map, map_len);
  return s;
}

struct ut_rtk_stats ut_rtk_nack(ut_rtk_ctx* ctx, uint16_t len_field,
                                const struct ut_rtk_fci* fcis, uint32_t nb_fci,
                                size_t recv_len) {
  size_t build = sizeof(struct mt_rtcp_hdr) + nb_fci * sizeof(struct mt_rtcp_fci);
  if (build < recv_len) build = recv_len;
  uint8_t* buf = calloc(1, build);
  struct mt_rtcp_hdr* rtcp = (struct mt_rtcp_hdr*)buf;
  rtcp->flags = 0x80;
  rtcp->ptype = MT_RTCP_PTYPE_NACK;
  rtcp->len = htons(len_field);
  memcpy(rtcp->name, "IMTL", 4);
  for (uint32_t i = 0; i < nb_fci; i++) {
    rtcp->fci[i].start = htons(fcis[i].start);
    rtcp->fci[i].follow = htons(fcis[i].follow);
  }
  struct ut_rtk_stats s = ut_rtk_parse_guarded(ctx, buf, recv_len);
  free(buf);
  return s;
}

struct ut_rtk_stats ut_rtk_raw(ut_rtk_ctx* ctx, const uint8_t* bytes, size_t recv_len) {
  return ut_rtk_parse_guarded(ctx, bytes, recv_len);
}

uint16_t ut_rtk_sent_seq(ut_rtk_ctx* ctx, unsigned int idx) {
  return ctx->sent_seq[idx];
}

uint16_t ut_rtk_sent_row_length(ut_rtk_ctx* ctx, unsigned int idx) {
  return ctx->sent_row_length[idx];
}

int ut_rtk_fifo_guard_intact(ut_rtk_ctx* ctx) {
  for (int i = 0; i < UT_RTK_GUARD_SLOTS; i++)
    if (ctx->fifo.data[ctx->fifo.size + i] != UT_RTK_GUARD_VAL) return 0;
  return 1;
}

unsigned int ut_rtk_pool_avail(ut_rtk_ctx* ctx) {
  return rte_mempool_avail_count(ctx->copy_pool);
}

unsigned int ut_rtk_pool_avail_at_create(ut_rtk_ctx* ctx) {
  return ctx->copy_avail_at_create;
}

int ut_rtk_set_queue(ut_rtk_ctx* ctx, int ring_mode, uint16_t nb_tx_desc, bool hung) {
  ctx->queue = ut_txr_create((enum ut_txr_mode)ring_mode, nb_tx_desc, 32, 32,
                             hung ? UT_TXR_HUNG : 1);
  return ctx->queue ? 0 : -ENOMEM;
}

int ut_rtk_hold_copies(ut_rtk_ctx* ctx, unsigned int n) {
  for (unsigned int i = 0; i < n; i++) {
    if (ctx->held_cnt >= UT_RTK_HOLD_MAX) return -ENOSPC;
    struct rte_mbuf* m = rte_pktmbuf_alloc(ctx->copy_pool);
    if (!m) return -ENOMEM;
    ctx->held[ctx->held_cnt++] = m;
  }
  return 0;
}

unsigned int ut_rtk_tx_pool_size(uint16_t nb_tx_desc, uint16_t buffer_size) {
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  struct mt_udp_hdr udp_hdr;
  struct mt_rtcp_tx_ops ops;
  unsigned int size = 0;

  if (!impl) return 0;
  impl->inf[MTL_PORT_P].nb_tx_desc = nb_tx_desc;
  impl->inf[MTL_PORT_P].tx_deep = nb_tx_desc == MT_DEV_TX_DESC_DEEP;
  memset(&udp_hdr, 0, sizeof(udp_hdr));
  memset(&ops, 0, sizeof(ops));
  ops.name = "ut_rtk_pool";
  ops.udp_hdr = &udp_hdr;
  ops.buffer_size = buffer_size;
  ops.port = MTL_PORT_P;
  struct mt_rtcp_tx* tx = ut_rtk_tx_create(impl, &ops);
  if (tx) {
    size = tx->mbuf_pool->size;
    ut_rtk_tx_free(tx);
  }
  free(impl);
  return size;
}

struct ut_rtk_queue_rate ut_rtk_tx_create_queue_rate(enum st21_tx_pacing_way pacing,
                                                     int set_ret) {
  struct ut_rtk_queue_rate r = {false, 0, 0};
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  struct mt_udp_hdr udp_hdr;
  struct mt_rtcp_tx_ops ops;

  if (!impl) return r;
  impl->inf[MTL_PORT_P].nb_tx_desc = 512;
  impl->inf[MTL_PORT_P].tx_pacing_way = pacing;
  memset(&udp_hdr, 0, sizeof(udp_hdr));
  memset(&ops, 0, sizeof(ops));
  ops.name = "ut_rtk_rate";
  ops.udp_hdr = &udp_hdr;
  ops.buffer_size = 512;
  ops.port = MTL_PORT_P;
  ut_rtk_set_bps_ret = set_ret;
  ut_rtk_set_bps_calls = 0;
  ut_rtk_set_bps_last = UINT64_MAX;
  struct mt_rtcp_tx* tx = ut_rtk_tx_create(impl, &ops);
  r.created = tx != NULL;
  r.set_calls = ut_rtk_set_bps_calls;
  r.set_bps = ut_rtk_set_bps_last;
  if (tx) ut_rtk_tx_free(tx);
  free(impl);
  return r;
}

unsigned int ut_rtk_tx_pool_n(uint16_t nb_tx_desc, uint16_t buffer_size) {
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  unsigned int n;

  if (!impl) return 0;
  impl->inf[MTL_PORT_P].nb_tx_desc = nb_tx_desc;
  impl->inf[MTL_PORT_P].tx_deep = nb_tx_desc == MT_DEV_TX_DESC_DEEP;
  n = rtcp_tx_pool_n(impl, MTL_PORT_P, buffer_size);
  free(impl);
  return n;
}
