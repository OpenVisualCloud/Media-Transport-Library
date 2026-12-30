/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the ARP table of a DPDK port. Host n has the address 10.0.0.n and a
 * MAC that ends with n.
 */

#ifndef TESTS_UNIT_MAIN_MT_ARP_HARNESS_H
#define TESTS_UNIT_MAIN_MT_ARP_HARNESS_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut_arpt_ctx ut_arpt_ctx;

/* the entries of the table */
int ut_arpt_entries(void);
/* the hosts that the timer asks again */
int ut_arpt_asked(ut_arpt_ctx* ctx);

ut_arpt_ctx* ut_arpt_create(void);
void ut_arpt_destroy(ut_arpt_ctx* ctx);

/* mt_arp_get_mac() for host n: the host whose MAC came, or its error */
int ut_arpt_get(ut_arpt_ctx* ctx, int n, int timeout_ms);
/* the ARP answer of host n arrives */
void ut_arpt_answer(ut_arpt_ctx* ctx, int n);

#ifdef __cplusplus
}
#endif

#endif /* TESTS_UNIT_MAIN_MT_ARP_HARNESS_H */
