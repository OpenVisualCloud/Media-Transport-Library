/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _UT_MT_ARP_HARNESS_H_
#define _UT_MT_ARP_HARNESS_H_

#ifdef __cplusplus
extern "C" {
#endif

/* arp_get_result() on an entry with no MAC, on a simulated clock: the reply sets the MAC
 * reply_after_ms into the wait and the instance aborts abort_after_ms into it, each never
 * when negative. Returns what the wait returned, *waited_ms is the time it slept. */
int ut_arp_wait(int reply_after_ms, int abort_after_ms, int timeout_ms, int* waited_ms);

#ifdef __cplusplus
}
#endif

#endif /* _UT_MT_ARP_HARNESS_H_ */
