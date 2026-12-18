/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Harness for the RTCP RX side, see rtcp_rx_harness.h.
 */

#include <stdlib.h>
#include <string.h>

#include "common/ut_common.h"

/* rtcp_tx_harness.c and rtcp_attack_harness.c compile mt_rtcp.c too; give this copy
 * private names. Mock the sys queue burst the NACK goes out on. */
#undef MTL_HAS_USDT
#define mt_rtcp_tx_buffer_rtp_packets ut_rrx_tx_buffer_rtp_packets
#define mt_rtcp_tx_buffer_reset ut_rrx_tx_buffer_reset
#define mt_rtcp_tx_parse_rtcp_packet ut_rrx_tx_parse_rtcp_packet
#define mt_rtcp_rx_parse_rtp_packet ut_rrx_rx_parse_rtp_packet
#define mt_rtcp_rx_send_nack_packet ut_rrx_rx_send_nack_packet
#define mt_rtcp_tx_create ut_rrx_tx_create
#define mt_rtcp_tx_free ut_rrx_tx_free
#define mt_rtcp_rx_create ut_rrx_rx_create
#define mt_rtcp_rx_free ut_rrx_rx_free
#define mt_sys_queue_tx_burst ut_rrx_sys_queue_tx_burst
#include "mt_stat.h"
#define mt_stat_register(impl, cb, priv, name) \
  ((void)(impl), (void)(cb), (void)(priv), (void)(name))
#define mt_stat_unregister(impl, cb, priv) ((void)(impl), (void)(cb), (void)(priv))
#include "mt_rtcp.c"
#undef mt_stat_unregister
#undef mt_stat_register

#include "session/rtcp_rx_harness.h"

struct ut_rrx_ctx {
  struct mtl_main_impl* impl;
  struct mt_rtcp_rx* rx;
  int nb_fci;
  struct ut_rrx_fci fci[MT_RTCP_MAX_FCIS];
};

static ut_rrx_ctx* ut_rrx_active;

uint16_t ut_rrx_sys_queue_tx_burst(struct mtl_main_impl* impl, enum mtl_port port,
                                   struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  (void)impl;
  (void)port;
  ut_rrx_ctx* ctx = ut_rrx_active;
  struct mt_rtcp_hdr* rtcp =
      rte_pktmbuf_mtod_offset(tx_pkts[0], struct mt_rtcp_hdr*, sizeof(struct mt_udp_hdr));
  int n = ntohs(rtcp->len) + 1 - (int)(sizeof(*rtcp) / 4);
  if (n > MT_RTCP_MAX_FCIS) n = MT_RTCP_MAX_FCIS;
  for (int f = 0; f < n; f++) {
    ctx->fci[f].start = ntohs(rtcp->fci[f].start);
    ctx->fci[f].follow = ntohs(rtcp->fci[f].follow);
  }
  ctx->nb_fci = n;
  rte_pktmbuf_free_bulk(tx_pkts, nb_pkts);
  return nb_pkts;
}

ut_rrx_ctx* ut_rrx_create(uint16_t seq_bitmap_size, uint16_t seq_skip_window) {
  ut_rrx_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->impl = calloc(1, sizeof(*ctx->impl));
  if (!ctx->impl) {
    free(ctx);
    return NULL;
  }
  ctx->impl->tsc_hz = rte_get_tsc_hz();
  ctx->impl->inf[MTL_PORT_P].tx_mbuf_pool = ut_pool();

  struct mt_udp_hdr uhdr;
  memset(&uhdr, 0, sizeof(uhdr));
  struct mt_rtcp_rx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.port = MTL_PORT_P;
  ops.name = "ut_rrx";
  ops.udp_hdr = &uhdr;
  ops.seq_bitmap_size = seq_bitmap_size;
  ops.seq_skip_window = seq_skip_window;
  ctx->rx = ut_rrx_rx_create(ctx->impl, &ops);
  if (!ctx->rx) {
    free(ctx->impl);
    free(ctx);
    return NULL;
  }
  return ctx;
}

void ut_rrx_destroy(ut_rrx_ctx* ctx) {
  if (!ctx) return;
  ut_rrx_rx_free(ctx->rx);
  free(ctx->impl);
  free(ctx);
}

void ut_rrx_rtp_run(ut_rrx_ctx* ctx, uint16_t first, uint32_t n, const uint16_t* lost,
                    int nb_lost) {
  struct st_rfc3550_rtp_hdr rtp;
  memset(&rtp, 0, sizeof(rtp));
  rtp.version = 2;
  rtp.ssrc = htonl(0x1234);
  for (uint32_t i = 0; i < n; i++) {
    uint16_t seq = (uint16_t)(first + i);
    bool is_lost = false;
    for (int k = 0; k < nb_lost; k++)
      if (lost[k] == seq) is_lost = true;
    if (is_lost) continue;
    rtp.seq_number = htons(seq);
    ut_rrx_rx_parse_rtp_packet(ctx->rx, &rtp);
  }
}

int ut_rrx_nack(ut_rrx_ctx* ctx, struct ut_rrx_fci* out, int max) {
  ut_rrx_active = ctx;
  ctx->nb_fci = 0;
  ut_rrx_rx_send_nack_packet(ctx->rx);
  int n = ctx->nb_fci < max ? ctx->nb_fci : max;
  for (int i = 0; i < n; i++) out[i] = ctx->fci[i];
  return n;
}
