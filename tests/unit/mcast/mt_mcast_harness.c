/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Includes the production mt_mcast.c so its system TX queue burst goes to the harness.
 */

#include "mcast/mt_mcast_harness.h"

#include <stdlib.h>
#include <string.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "datapath/mt_queue.h"
#include "mt_main.h"

struct ut_mcast_ctx {
  struct mtl_main_impl impl;
  int sent;
  int last_records;
  uint8_t last_type[UT_MCAST_RECORDS_MAX];
  uint32_t last_group[UT_MCAST_RECORDS_MAX];
};

static struct ut_mcast_ctx* ut_mcast_active;

static uint16_t ut_mcast_sys_tx_burst(struct mtl_main_impl* impl, enum mtl_port port,
                                      struct rte_mbuf** tx_pkts, uint16_t nb_pkts);

#define mt_sys_queue_tx_burst ut_mcast_sys_tx_burst
#include "mt_mcast.c"
#undef mt_sys_queue_tx_burst

static void ut_mcast_record(struct ut_mcast_ctx* ctx, struct rte_mbuf* pkt) {
  size_t offset = sizeof(struct rte_ether_hdr) + sizeof(struct rte_ipv4_hdr);
  struct mcast_mb_report_v3* report =
      rte_pktmbuf_mtod_offset(pkt, struct mcast_mb_report_v3*, offset);
  offset += sizeof(*report);

  ctx->sent++;
  ctx->last_records = ntohs(report->num_group_records);
  for (int i = 0; i < ctx->last_records && i < UT_MCAST_RECORDS_MAX; i++) {
    struct mcast_group_record* record =
        rte_pktmbuf_mtod_offset(pkt, struct mcast_group_record*, offset);
    ctx->last_type[i] = record->record_type;
    ctx->last_group[i] = record->multicast_addr;
    offset += sizeof(*record) + ntohs(record->num_sources) * sizeof(uint32_t);
  }
}

static uint16_t ut_mcast_sys_tx_burst(struct mtl_main_impl* impl, enum mtl_port port,
                                      struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  if (!ut_mcast_active || impl != &ut_mcast_active->impl)
    return mt_sys_queue_tx_burst(impl, port, tx_pkts, nb_pkts);
  for (uint16_t i = 0; i < nb_pkts; i++) {
    ut_mcast_record(ut_mcast_active, tx_pkts[i]);
    rte_pktmbuf_free(tx_pkts[i]);
  }
  return nb_pkts;
}

ut_mcast_ctx* ut_mcast_create(void) {
  if (ut_eal_init() < 0) return NULL;
  struct ut_mcast_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->impl.user_para.num_ports = 1;
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  inf->port_id = 0;
  inf->tx_mbuf_pool = ut_pool();
  /* no multicast MAC filter of the PMD */
  inf->drv_info.flags = MT_DRV_F_USE_KERNEL_CTL;
  if (mt_mcast_init(&ctx->impl) < 0 || !ctx->impl.mcast[MTL_PORT_P]) {
    free(ctx);
    return NULL;
  }
  ut_mcast_active = ctx;
  return ctx;
}

void ut_mcast_destroy(ut_mcast_ctx* ctx) {
  mt_mcast_uinit(&ctx->impl);
  ut_mcast_active = NULL;
  free(ctx);
}

int ut_mcast_join(ut_mcast_ctx* ctx, uint32_t group) {
  return mt_mcast_join(&ctx->impl, group, 0, MTL_PORT_P);
}

void ut_mcast_set_query_seen(ut_mcast_ctx* ctx) {
  ctx->impl.mcast[MTL_PORT_P]->has_external_query = true;
}

void ut_mcast_drop(ut_mcast_ctx* ctx) {
  mt_mcast_uinit(&ctx->impl);
}

int ut_mcast_report(ut_mcast_ctx* ctx) {
  return mt_mcast_report(&ctx->impl, MTL_PORT_P);
}

int ut_mcast_sent(const ut_mcast_ctx* ctx) {
  return ctx->sent;
}

void ut_mcast_clear_sent(ut_mcast_ctx* ctx) {
  ctx->sent = 0;
  ctx->last_records = 0;
}

int ut_mcast_last_records(const ut_mcast_ctx* ctx) {
  return ctx->last_records;
}

uint8_t ut_mcast_last_record_type(const ut_mcast_ctx* ctx, int record) {
  return ctx->last_type[record];
}

uint32_t ut_mcast_last_record_group(const ut_mcast_ctx* ctx, int record) {
  return ctx->last_group[record];
}
