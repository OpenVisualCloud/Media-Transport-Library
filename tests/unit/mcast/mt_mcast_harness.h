/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the IGMP membership report unit tests: the multicast instance of
 * one port, whose system TX queue records each report it sends.
 */

#ifndef TESTS_UNIT_MCAST_MT_MCAST_HARNESS_H
#define TESTS_UNIT_MCAST_MT_MCAST_HARNESS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut_mcast_ctx ut_mcast_ctx;

/* The group records the harness keeps of a report. */
#define UT_MCAST_RECORDS_MAX 4

ut_mcast_ctx* ut_mcast_create(void);
void ut_mcast_destroy(ut_mcast_ctx* ctx);

/* mt_mcast_join() of group, an IPv4 address in network order, with any source. */
int ut_mcast_join(ut_mcast_ctx* ctx, uint32_t group);
/* The port has seen an IGMP query of the switch. */
void ut_mcast_set_query_seen(ut_mcast_ctx* ctx);
/* Removes the multicast instance of the port. */
void ut_mcast_drop(ut_mcast_ctx* ctx);
/* mt_mcast_report() of the port. */
int ut_mcast_report(ut_mcast_ctx* ctx);

/* The reports the port sent since the last ut_mcast_clear_sent(). */
int ut_mcast_sent(const ut_mcast_ctx* ctx);
void ut_mcast_clear_sent(ut_mcast_ctx* ctx);
/* The group records of the last report sent, and of each record its type and group. */
int ut_mcast_last_records(const ut_mcast_ctx* ctx);
uint8_t ut_mcast_last_record_type(const ut_mcast_ctx* ctx, int record);
uint32_t ut_mcast_last_record_group(const ut_mcast_ctx* ctx, int record);

#ifdef __cplusplus
}
#endif

#endif /* TESTS_UNIT_MCAST_MT_MCAST_HARNESS_H */
