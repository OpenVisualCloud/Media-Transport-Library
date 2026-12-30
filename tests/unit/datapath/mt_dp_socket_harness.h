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

enum ut_dps_put {
  UT_DPS_PUT_QUEUED, /* the packets are in the ring when the thread is told to stop */
  UT_DPS_PUT_LATE, /* they come, and then the stop, just after it found the ring empty */
  UT_DPS_PUT_REFUSED, /* the kernel refuses every packet */
};

/* Queues pkt_count packets on a TX socket entry with a send thread and frees it at once
 * with mt_tx_socket_put(). Without UT_DPS_PUT_REFUSED the thread's loop runs on this
 * thread before the free. Sets *datagrams
 * to what the receiver got and *put_ms to the time of the free. Returns 0, -ENODEV if the
 * host refuses the loopback sockets, another negative errno on other setup failures. */
int ut_dps_put_with_pkts(int pkt_count, enum ut_dps_put how, int* datagrams,
                         uint64_t* put_ms);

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
