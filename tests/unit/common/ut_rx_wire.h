/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The RX side of each port without a NIC: the queue a session gets with its flow, the
 * multicast group it joins, and the wire. A packet of the wire reaches the queue only
 * while a session holds it with the flow of the packet and, for a group, while the port
 * is a member of it: a NIC without the flow, or a switch without the member, gives the
 * session nothing. One session a port: no shared queue.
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
struct mt_rxq_flow;
/* mt_rxq_get(): queue id port + 1, a NULL flow takes each packet; NULL while
 * ut_rxw_fail_get() is set */
struct mt_rxq_entry* ut_rxw_get(int port, const struct mt_rxq_flow* flow);
/* mt_rxq_put(), which drops the packets the queue held, and mt_rxq_burst(): false for a
 * queue that is not a wire's */
bool ut_rxw_put(struct mt_rxq_entry* entry);
bool ut_rxw_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts, uint16_t nb_pkts,
                  uint16_t* rx);
/* mt_mcast_join() and mt_mcast_leave(), addresses as mt_ip_to_u32() gives them */
int ut_rxw_join(uint32_t group, uint32_t source, int port);
int ut_rxw_leave(uint32_t group, int port);

/* ── tests ────────────────────────────────────────────────────────────── */
/* the packets a queue holds at most */
#define UT_RXW_PKTS (64)
/* A packet on the wire of port, to addr (host order: the group, or the sender of a
 * unicast flow) and udp_port; freed when the queue of the port does not take it. */
void ut_rxw_send(int port, uint32_t addr, uint16_t udp_port, struct rte_mbuf* m);
/* frees the queued packets and zeroes every count */
void ut_rxw_reset(void);
void ut_rxw_fail_get(bool fail);
bool ut_rxw_has_queue(int port);
/* the queues of all ports that a session got and did not put */
int ut_rxw_queues_out(void);
/* the joins of the group of port less its leaves */
int ut_rxw_members(int port);
/* the SSM source of the last join on port, host order: 0 for any */
uint32_t ut_rxw_source(int port);
/* another session of port joins or leaves group */
int ut_rxw_join_other(const uint8_t group[4], int port);
int ut_rxw_leave_other(const uint8_t group[4], int port);
int ut_rxw_leaves(int port);
/* the leaves of a group that had no member on that port */
int ut_rxw_stray_leaves(void);

#ifdef __cplusplus
}
#endif

#endif /* _UT_RX_WIRE_H_ */
