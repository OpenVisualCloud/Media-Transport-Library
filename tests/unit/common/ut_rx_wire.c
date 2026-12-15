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
  uint32_t group;
  int members;
  int leaves;
};

static struct ut_rxw ut_rxw_ports[UT_RXW_PORTS];
static bool ut_rxw_get_fails;
static int ut_rxw_strays;

static struct ut_rxw* ut_rxw_of(struct mt_rxq_entry* entry) {
  for (int i = 0; i < UT_RXW_PORTS; i++)
    if (entry == &ut_rxw_ports[i].entry) return &ut_rxw_ports[i];
  return NULL;
}

struct mt_rxq_entry* ut_rxw_get(int port) {
  struct ut_rxw* w = &ut_rxw_ports[port];

  if (ut_rxw_get_fails) return NULL;
  w->gets++;
  w->entry.queue_id = port + 1;
  return &w->entry;
}

bool ut_rxw_put(struct mt_rxq_entry* entry) {
  struct ut_rxw* w = ut_rxw_of(entry);

  if (!w) return false;
  w->puts++;
  return true;
}

bool ut_rxw_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts, uint16_t nb_pkts,
                  uint16_t* rx) {
  struct ut_rxw* w = ut_rxw_of(entry);

  (void)rx_pkts;
  (void)nb_pkts;
  if (!w) return false;
  *rx = 0;
  return true;
}

int ut_rxw_join(uint32_t group, int port) {
  struct ut_rxw* w = &ut_rxw_ports[port];

  if (w->members && w->group != ntohl(group)) return -EBUSY; /* one group a port */
  w->group = ntohl(group);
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

void ut_rxw_reset(void) {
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

int ut_rxw_leaves(int port) {
  return ut_rxw_ports[port].leaves;
}

int ut_rxw_stray_leaves(void) {
  return ut_rxw_strays;
}
