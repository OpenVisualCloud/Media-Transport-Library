/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The RX side of each port without a NIC: the queue a session gets and the multicast
 * group it joins. One session a port: no shared queue.
 */

#ifndef _UT_RX_WIRE_H_
#define _UT_RX_WIRE_H_

#include <rte_mbuf.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── seams of a harnessed RX session file ─────────────────────────────── */
struct mt_rxq_entry;
/* mt_rxq_get(): queue id port + 1; NULL while ut_rxw_fail_get() is set */
struct mt_rxq_entry* ut_rxw_get(int port);
/* mt_rxq_put() and mt_rxq_burst(), which gets no packet: false for a queue that is not
 * a wire's */
bool ut_rxw_put(struct mt_rxq_entry* entry);
bool ut_rxw_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts, uint16_t nb_pkts,
                  uint16_t* rx);
/* mt_mcast_join() and mt_mcast_leave(), host order */
int ut_rxw_join(uint32_t group, int port);
int ut_rxw_leave(uint32_t group, int port);

/* ── tests ────────────────────────────────────────────────────────────── */
/* zeroes every count */
void ut_rxw_reset(void);
void ut_rxw_fail_get(bool fail);
bool ut_rxw_has_queue(int port);
/* the queues of all ports that a session got and did not put */
int ut_rxw_queues_out(void);
/* the joins of the group of port less its leaves */
int ut_rxw_members(int port);
int ut_rxw_leaves(int port);
/* the leaves of a group that had no member on that port */
int ut_rxw_stray_leaves(void);

#ifdef __cplusplus
}
#endif

#endif /* _UT_RX_WIRE_H_ */
