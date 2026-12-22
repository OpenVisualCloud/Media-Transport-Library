/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _MT_LIB_PTP_SHARED_MEMORY_HEAD_H_
#define _MT_LIB_PTP_SHARED_MEMORY_HEAD_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MT_PTP_SHARED_MEMORY_MAGIC 0x31305054504c544dULL /* "MTLPTP01" */
#define MT_PTP_SHARED_MEMORY_VERSION 1u
/* the age of the page sample at which the stat dump reports a stale page */
#define MT_PTP_SHARED_MEMORY_STALE_NS (1000ull * 1000 * 1000)

/* The page at offset 0 of BAR 2 of an ivshmem-plain device (PCI 1af4:1110), which a host
 * process writes; doc/design.md section 5.4.3 gives each field. */
struct mt_ptp_shared_memory_page {
  uint64_t magic;
  uint32_t version;
  uint32_t seq;
  uint64_t guest_tsc;
  uint64_t ptp_ns;
  double ns_per_tsc;
  int64_t gm_offset_ns;
  int64_t path_delay_ns;
  uint64_t host_mono_ns;
  uint64_t phc_resid_ns;
  uint8_t gm_id[8];
  uint8_t domain;
  uint8_t locked;
  int16_t utc_offset;
  uint32_t vmid;
  int64_t tsc_offset;
};

struct mt_ptp_shared_memory_ctx;

/* the object that exists on Windows while one MTL instance has the device mapped */
#define MT_PTP_SHARED_MEMORY_CLAIM_NAME "Global\\MtlPtpSharedMemory"

/** Maps the first ivshmem device with a valid page: through NetUIO on Windows, through
 * the resource2 file of sysfs on Linux. -ENODEV if no device has one; on Windows -EBUSY
 * if another MTL instance has the device. */
int mt_ptp_shared_memory_open(struct mt_ptp_shared_memory_ctx** out);
void mt_ptp_shared_memory_close(struct mt_ptp_shared_memory_ctx* ctx);
/** The PTP time now, from the anchor of this thread, which it takes from the page each
 * 5 ms; never 0, and never a few ns back. Safe on each data plane thread. */
uint64_t mt_ptp_shared_memory_now(struct mt_ptp_shared_memory_ctx* ctx);
/** True, with a warning, if the sample of s is older than MT_PTP_SHARED_MEMORY_STALE_NS
 * at now_tsc, or more than 1 ms ahead of it: a page of an earlier boot of the VM. */
bool mt_ptp_shared_memory_stale(const struct mt_ptp_shared_memory_page* s,
                                uint64_t now_tsc, int64_t* age_ns);
/** A consistent copy of the page; false if the page cannot be read now. */
bool mt_ptp_shared_memory_snapshot(const struct mt_ptp_shared_memory_ctx* ctx,
                                   struct mt_ptp_shared_memory_page* out);
/** The anchor refreshes that found no readable page since the last call; clears it. */
uint32_t mt_ptp_shared_memory_take_fallbacks(struct mt_ptp_shared_memory_ctx* ctx);

#ifdef __cplusplus
}
#endif

#endif
