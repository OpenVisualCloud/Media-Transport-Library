/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef TESTS_UNIT_DATAPATH_MT_DP_SOCKET_HARNESS_H
#define TESTS_UNIT_DATAPATH_MT_DP_SOCKET_HARNESS_H

/*
 * C API for driving the kernel-socket TX and RX paths (mt_dp_socket.c) over loopback.
 * Needs no NIC; SO_BINDTODEVICE needs no root on Linux 5.7 and later.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Builds a single-thread, GSO-enabled TX socket entry the way mt_tx_socket_get()
 * does for a flow to 127.0.0.1:<port A>, then bursts pkt_count GSO-sized
 * packets whose own UDP headers address 127.0.0.1:<port B>. Returns the count
 * mt_tx_socket_burst() accepted and sets *flow_port_datagrams and
 * *hdr_port_datagrams to what the receivers on A and B got. Returns -ENODEV if
 * the host refuses the loopback sockets, another negative errno on other setup
 * failures. */
int ut_dps_gso_burst(int pkt_count, int* flow_port_datagrams, int* hdr_port_datagrams);

/* Queues pkt_count packets on a TX socket entry with a send thread and frees it at once
 * with mt_tx_socket_put(). The kernel refuses every packet when refused; else the thread
 * runs in this one, told to stop, before the free. Sets *datagrams
 * to what the receiver got and *put_ms to the time of the free. Returns 0, -ENODEV if the
 * host refuses the loopback sockets, another negative errno on other setup failures. */
int ut_dps_put_with_pkts(int pkt_count, bool refused, int* datagrams, uint64_t* put_ms);

/* Sends one datagram from 127.0.0.1:<port S> to an RX socket entry on loopback and
 * takes it through rx_socket_recv_mbuf(). Sets *sender_port to S, and *src_port and
 * *src_addr to the UDP source port and IPv4 source address of the packet it built,
 * all in host order. Returns 0, -ENODEV if the host refuses the loopback sockets,
 * another negative errno on other setup failures. */
int ut_dps_rx_source(uint16_t* sender_port, uint16_t* src_port, uint32_t* src_addr);

#ifdef __cplusplus
}
#endif

#endif
