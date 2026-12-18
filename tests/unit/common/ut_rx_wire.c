/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "common/ut_rx_wire.h"

#include <errno.h>
#include <string.h>

#include "datapath/mt_queue.h"
#include "mt_util.h"

#define UT_RXW_PORTS (2)

struct ut_rxw {
  struct mt_rxq_entry entry;
  int gets;
  int puts;
  bool any_flow;
  uint32_t flow_addr;
  uint16_t flow_udp_port;
  uint32_t group;
  uint32_t source;
  int members;
  int leaves;
  struct rte_mbuf* pkts[UT_RXW_PKTS];
  uint16_t nb_pkts;
};

static struct ut_rxw ut_rxw_ports[UT_RXW_PORTS];
static bool ut_rxw_get_fails;
static int ut_rxw_strays;

static struct ut_rxw* ut_rxw_of(struct mt_rxq_entry* entry) {
  for (int i = 0; i < UT_RXW_PORTS; i++)
    if (entry == &ut_rxw_ports[i].entry) return &ut_rxw_ports[i];
  return NULL;
}

struct mt_rxq_entry* ut_rxw_get(int port, const struct mt_rxq_flow* flow) {
  struct ut_rxw* w = &ut_rxw_ports[port];

  if (ut_rxw_get_fails) return NULL;
  w->gets++;
  w->entry.queue_id = port + 1;
  w->any_flow = !flow;
  if (flow) {
    memcpy(&w->flow_addr, flow->dip_addr, sizeof(w->flow_addr));
    w->flow_addr = ntohl(w->flow_addr);
    w->flow_udp_port = flow->dst_port;
  }
  return &w->entry;
}

bool ut_rxw_put(struct mt_rxq_entry* entry) {
  struct ut_rxw* w = ut_rxw_of(entry);

  if (!w) return false;
  w->puts++;
  rte_pktmbuf_free_bulk(w->pkts, w->nb_pkts);
  w->nb_pkts = 0;
  return true;
}

bool ut_rxw_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts, uint16_t nb_pkts,
                  uint16_t* rx) {
  struct ut_rxw* w = ut_rxw_of(entry);

  if (!w) return false;
  uint16_t n = RTE_MIN(nb_pkts, w->nb_pkts);
  memcpy(rx_pkts, w->pkts, n * sizeof(rx_pkts[0]));
  w->nb_pkts -= n;
  memmove(w->pkts, &w->pkts[n], w->nb_pkts * sizeof(w->pkts[0]));
  *rx = n;
  return true;
}

int ut_rxw_join(uint32_t group, uint32_t source, int port) {
  struct ut_rxw* w = &ut_rxw_ports[port];

  if (w->members && w->group != ntohl(group)) return -EBUSY; /* one group a port */
  w->group = ntohl(group);
  w->source = ntohl(source);
  w->members++;
  return 0;
}

int ut_rxw_leave(uint32_t group, int port) {
  struct ut_rxw* w = &ut_rxw_ports[port];

  if (!w->members || w->group != ntohl(group)) {
    ut_rxw_strays++;
    return 0;
  }
  w->members--;
  w->leaves++;
  return 0;
}

static bool ut_rxw_takes(const struct ut_rxw* w, uint32_t addr, uint16_t udp_port) {
  if (w->gets == w->puts || w->nb_pkts >= UT_RXW_PKTS) return false;
  if (w->any_flow) return true;
  if (w->flow_addr != addr || w->flow_udp_port != udp_port) return false;
  return (addr >> 28) != 0xE || (w->members && w->group == addr);
}

void ut_rxw_send(int port, uint32_t addr, uint16_t udp_port, struct rte_mbuf* m) {
  struct ut_rxw* w = &ut_rxw_ports[port];

  if (!ut_rxw_takes(w, addr, udp_port)) {
    rte_pktmbuf_free(m);
    return;
  }
  w->pkts[w->nb_pkts++] = m;
}

void ut_rxw_reset(void) {
  for (int i = 0; i < UT_RXW_PORTS; i++)
    rte_pktmbuf_free_bulk(ut_rxw_ports[i].pkts, ut_rxw_ports[i].nb_pkts);
  memset(ut_rxw_ports, 0, sizeof(ut_rxw_ports));
  ut_rxw_get_fails = false;
  ut_rxw_strays = 0;
}

void ut_rxw_fail_get(bool fail) {
  ut_rxw_get_fails = fail;
}

bool ut_rxw_has_queue(int port) {
  return ut_rxw_ports[port].gets > ut_rxw_ports[port].puts;
}

int ut_rxw_queues_out(void) {
  int out = 0;

  for (int i = 0; i < UT_RXW_PORTS; i++)
    out += ut_rxw_ports[i].gets - ut_rxw_ports[i].puts;
  return out;
}

int ut_rxw_members(int port) {
  return ut_rxw_ports[port].members;
}

uint32_t ut_rxw_source(int port) {
  return ut_rxw_ports[port].source;
}

int ut_rxw_join_other(const uint8_t group[4], int port) {
  return ut_rxw_join(mt_ip_to_u32((uint8_t*)group), 0, port);
}

int ut_rxw_leave_other(const uint8_t group[4], int port) {
  return ut_rxw_leave(mt_ip_to_u32((uint8_t*)group), port);
}

int ut_rxw_leaves(int port) {
  return ut_rxw_ports[port].leaves;
}

int ut_rxw_stray_leaves(void) {
  return ut_rxw_strays;
}
