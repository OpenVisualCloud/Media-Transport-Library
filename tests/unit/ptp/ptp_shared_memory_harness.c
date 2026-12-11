/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#define _GNU_SOURCE /* as mt_main.h, before any system header */
#include "ptp/ptp_shared_memory_harness.h"

#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"

#define UT_PTP_SHARED_MEMORY_ROOT_MAX (64)

static char ut_ptp_shared_memory_pci_dir[UT_PTP_SHARED_MEMORY_ROOT_MAX] = "/nonexistent";

#define MT_PTP_SHARED_MEMORY_PCI_DEVICES_DIR ut_ptp_shared_memory_pci_dir
#include "mt_ptp_shared_memory.c"
#undef MT_PTP_SHARED_MEMORY_PCI_DEVICES_DIR

void ut_ptp_shared_memory_page_init(struct mt_ptp_shared_memory_page* pg,
                                    uint64_t guest_tsc, uint64_t ptp_ns) {
  memset(pg, 0, sizeof(*pg));
  pg->magic = MT_PTP_SHARED_MEMORY_MAGIC;
  pg->version = MT_PTP_SHARED_MEMORY_VERSION;
  pg->seq = 2;
  pg->guest_tsc = guest_tsc;
  pg->ptp_ns = ptp_ns;
  pg->ns_per_tsc = 1e9 / (double)rte_get_tsc_hz();
}

uint64_t ut_ptp_shared_memory_tsc(void) {
  return rte_rdtsc();
}

uint64_t ut_ptp_shared_memory_extrapolate(const struct mt_ptp_shared_memory_page* sample,
                                          uint64_t now_tsc) {
  return page_extrapolate(sample->guest_tsc, sample->ptp_ns, sample->ns_per_tsc, now_tsc);
}

struct mt_ptp_shared_memory_ctx* ut_ptp_shared_memory_open_page(
    struct mt_ptp_shared_memory_page* pg) {
  return page_open(pg, sizeof(*pg));
}

uint64_t ut_ptp_shared_memory_now_tsc(struct mt_ptp_shared_memory_ctx* ctx,
                                      uint64_t now_tsc) {
  return page_now_tsc(ctx, now_tsc);
}

static int ut_write_file(const char* dir, const char* name, const void* data,
                         size_t size) {
  char path[PATH_MAX];

  if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path))
    return -ENAMETOOLONG;
  FILE* fp = fopen(path, "w");
  if (!fp) return -errno;
  size_t n = fwrite(data, 1, size, fp);
  if (fclose(fp) || n != size) return -EIO;
  return 0;
}

static int ut_rm_entry(const char* path, const struct stat* sb, int flag,
                       struct FTW* ftw) {
  (void)sb;
  (void)flag;
  (void)ftw;
  return remove(path);
}

int ut_ptp_shared_memory_tree_create(void) {
  if (ut_eal_init() < 0) return -EIO;
  (void)snprintf(ut_ptp_shared_memory_pci_dir, sizeof(ut_ptp_shared_memory_pci_dir),
                 "/tmp/mt_ptp_shared_memory_test.XXXXXX");
  return mkdtemp(ut_ptp_shared_memory_pci_dir) ? 0 : -errno;
}

void ut_ptp_shared_memory_tree_destroy(void) {
  (void)nftw(ut_ptp_shared_memory_pci_dir, ut_rm_entry, 8, FTW_DEPTH | FTW_PHYS);
  (void)snprintf(ut_ptp_shared_memory_pci_dir, sizeof(ut_ptp_shared_memory_pci_dir),
                 "/nonexistent");
}

int ut_ptp_shared_memory_tree_add(const char* bdf, uint16_t vendor, uint16_t device,
                                  const struct mt_ptp_shared_memory_page* pg) {
  char dir[PATH_MAX];
  char val[16];
  static uint8_t bar[4096];
  int ret;

  if (snprintf(dir, sizeof(dir), "%s/%s", ut_ptp_shared_memory_pci_dir, bdf) >=
      (int)sizeof(dir))
    return -ENAMETOOLONG;
  if (mkdir(dir, 0700) < 0) return -errno;
  (void)snprintf(val, sizeof(val), "0x%04x\n", vendor);
  ret = ut_write_file(dir, "vendor", val, strlen(val));
  if (ret < 0) return ret;
  (void)snprintf(val, sizeof(val), "0x%04x\n", device);
  ret = ut_write_file(dir, "device", val, strlen(val));
  if (ret < 0 || !pg) return ret;
  memset(bar, 0, sizeof(bar));
  memcpy(bar, pg, sizeof(*pg));
  return ut_write_file(dir, "resource2", bar, sizeof(bar));
}
