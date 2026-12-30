/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "main/mt_arp_harness.h"

#include <stdlib.h>

#include "common/ut_common.h"

#undef MTL_HAS_USDT
#include "datapath/mt_queue.h"

/* Seams: the requests go nowhere, and no timer sends them again. */
static uint16_t ut_arpt_tx(struct mtl_main_impl* impl, enum mtl_port port,
                           struct rte_mbuf** pkts, uint16_t nb_pkts);
#define mt_sys_queue_tx_burst ut_arpt_tx
#define rte_eal_alarm_set(us, cb, arg) ((void)(cb), (void)(arg), 0)
#include "mt_arp.c"
#undef rte_eal_alarm_set
#undef mt_sys_queue_tx_burst

struct ut_arpt_ctx {
  struct mtl_main_impl impl;
  struct mt_arp_impl arp;
};

static uint16_t ut_arpt_tx(struct mtl_main_impl* impl, enum mtl_port port,
                           struct rte_mbuf** pkts, uint16_t nb_pkts) {
  (void)impl;
  (void)port;
  rte_pktmbuf_free_bulk(pkts, nb_pkts);
  return nb_pkts;
}

int ut_arpt_entries(void) {
  return MT_ARP_ENTRY_MAX;
}

int ut_arpt_asked(ut_arpt_ctx* ctx) {
  int asked = 0;

  for (int i = 0; i < MT_ARP_ENTRY_MAX; i++) {
    struct mt_arp_entry* entry = &ctx->arp.entries[i];
    if (entry->ip && !rte_atomic32_read(&entry->mac_ready)) asked++;
  }
  return asked;
}

ut_arpt_ctx* ut_arpt_create(void) {
  if (ut_eal_init() < 0) return NULL;
  ut_arpt_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.inf[MTL_PORT_P].tx_mbuf_pool = ut_pool();
  ctx->impl.arp[MTL_PORT_P] = &ctx->arp;
  ctx->arp.parent = &ctx->impl;
  ctx->arp.port = MTL_PORT_P;
  mt_pthread_mutex_init(&ctx->arp.mutex, NULL);
  return ctx;
}

void ut_arpt_destroy(ut_arpt_ctx* ctx) {
  if (!ctx) return;
  mt_pthread_mutex_destroy(&ctx->arp.mutex);
  free(ctx);
}

int ut_arpt_get(ut_arpt_ctx* ctx, int n, int timeout_ms) {
  uint8_t ip[MTL_IP_ADDR_LEN] = {10, 0, (uint8_t)(n >> 8), (uint8_t)n};
  struct rte_ether_addr mac = {0};
  int ret = mt_arp_get_mac(&ctx->impl, ip, &mac, MTL_PORT_P, timeout_ms);

  return ret < 0 ? ret : mac.addr_bytes[4] << 8 | mac.addr_bytes[5];
}

void ut_arpt_answer(ut_arpt_ctx* ctx, int n) {
  const uint8_t ip[MTL_IP_ADDR_LEN] = {10, 0, (uint8_t)(n >> 8), (uint8_t)n};
  struct rte_arp_hdr hdr = {.arp_hardware = htons(RTE_ARP_HRD_ETHER),
                            .arp_protocol = htons(RTE_ETHER_TYPE_IPV4),
                            .arp_hlen = RTE_ETHER_ADDR_LEN,
                            .arp_plen = MTL_IP_ADDR_LEN,
                            .arp_opcode = htons(RTE_ARP_OP_REPLY)};

  memcpy(&hdr.arp_data.arp_sip, ip, sizeof(ip));
  hdr.arp_data.arp_sha.addr_bytes[4] = (uint8_t)(n >> 8);
  hdr.arp_data.arp_sha.addr_bytes[5] = (uint8_t)n;
  mt_arp_parse(&ctx->impl, &hdr, sizeof(hdr), MTL_PORT_P);
}
