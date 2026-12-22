/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the MTL_FLAG_PTP_SHARED_MEMORY page reader: the static reader
 * functions of mt_ptp_shared_memory.c, and a fake PCI device tree for
 * mt_ptp_shared_memory_open().
 */

#ifndef TESTS_UNIT_PTP_PTP_SHARED_MEMORY_HARNESS_H
#define TESTS_UNIT_PTP_PTP_SHARED_MEMORY_HARNESS_H

#include <stddef.h>
#include <stdint.h>

#include "mt_ptp_shared_memory.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A valid page: ptp_ns at guest_tsc, and a TSC of rte_get_tsc_hz(). */
void ut_ptp_shared_memory_page_init(struct mt_ptp_shared_memory_page* pg,
                                    uint64_t guest_tsc, uint64_t ptp_ns);
uint64_t ut_ptp_shared_memory_tsc(void);

uint64_t ut_ptp_shared_memory_extrapolate(const struct mt_ptp_shared_memory_page* sample,
                                          uint64_t now_tsc);
/* A reader of a page that the test owns; NULL if the page is not valid. */
struct mt_ptp_shared_memory_ctx* ut_ptp_shared_memory_open_page(
    struct mt_ptp_shared_memory_page* pg);
uint64_t ut_ptp_shared_memory_now_tsc(struct mt_ptp_shared_memory_ctx* ctx,
                                      uint64_t now_tsc);

/* An empty PCI device tree for mt_ptp_shared_memory_open(); 0 or a negative errno. */
int ut_ptp_shared_memory_tree_create(void);
void ut_ptp_shared_memory_tree_destroy(void);
/* A device of the tree with pg in a resource2 file of 4096 bytes; pg NULL gives none. */
int ut_ptp_shared_memory_tree_add(const char* bdf, uint16_t vendor, uint16_t device,
                                  const struct mt_ptp_shared_memory_page* pg);
/* Writes pg at offset 0 of the resource2 file of a device of the tree, as the host does.
 */
int ut_ptp_shared_memory_tree_write(const char* bdf,
                                    const struct mt_ptp_shared_memory_page* pg);
/* At the next TSC read of the library, a 2 ms pause and then a host write of pg. */
void ut_ptp_shared_memory_host_write_after_tsc(
    const char* bdf, const struct mt_ptp_shared_memory_page* pg);

#ifdef __cplusplus
}
#endif

#endif
