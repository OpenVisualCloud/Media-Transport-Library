/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#define _GNU_SOURCE /* as mt_main.h, before any system header */
#include "dma/mt_dma_auto_harness.h"

#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#undef MTL_HAS_USDT
#include <rte_dmadev.h>

#include "common/ut_common.h"
#include "mt_main.h"

#define UT_DMA_AUTO_PROBES_MAX (64)
#define UT_DMA_AUTO_ROOT_MAX (64)
#define UT_DMA_DEVS_MAX (16)

struct ut_dma_auto_ctx {
  struct mtl_main_impl impl;
  bool dma_inited;
  char root[UT_DMA_AUTO_ROOT_MAX];
  int nb_dmadev;
  int nb_probes;
  int probe_ret[UT_DMA_AUTO_PROBES_MAX];
  int probe_dmadevs[UT_DMA_AUTO_PROBES_MAX];
  char probe_bdf[UT_DMA_AUTO_PROBES_MAX][NAME_MAX + 1];
  int nb_fake_dmadev;
  char fake_dmadev_name[UT_DMA_DEVS_MAX][NAME_MAX + 1];
  int16_t fake_dmadev_numa[UT_DMA_DEVS_MAX];
  int init_warns;
};

static struct ut_dma_auto_ctx* ut_active_ctx;
static const char ut_dma_real_pci_dir[] = "/sys/bus/pci/devices";
static char ut_dma_pci_dir[UT_DMA_AUTO_ROOT_MAX] = "/sys/bus/pci/devices";

static int ut_rte_dev_probe(const char* devargs);
static uint16_t ut_rte_dma_count_avail(void);
static int16_t ut_rte_dma_next_dev(int16_t start_dev_id);
static int ut_rte_dma_info_get(int16_t dev_id, struct rte_dma_info* dev_info);

#define MT_DMA_PCI_DEVICES_DIR ut_dma_pci_dir
#define rte_dev_probe ut_rte_dev_probe
#define rte_dma_count_avail ut_rte_dma_count_avail
#define rte_dma_next_dev ut_rte_dma_next_dev
#define rte_dma_info_get ut_rte_dma_info_get
#include "mt_dma.c"
#include "mt_dma_auto.c"
#undef rte_dma_info_get
#undef rte_dma_next_dev
#undef rte_dma_count_avail
#undef rte_dev_probe

static int ut_rte_dev_probe(const char* devargs) {
  struct ut_dma_auto_ctx* ctx = ut_active_ctx;

  if (!ctx) return rte_dev_probe(devargs);
  if (ctx->nb_probes >= UT_DMA_AUTO_PROBES_MAX) return -ENOSPC;
  int call = ctx->nb_probes++;
  (void)snprintf(ctx->probe_bdf[call], sizeof(ctx->probe_bdf[call]), "%s", devargs);
  if (!ctx->probe_ret[call]) ctx->nb_dmadev += ctx->probe_dmadevs[call];
  return ctx->probe_ret[call];
}

static uint16_t ut_rte_dma_count_avail(void) {
  if (!ut_active_ctx) return rte_dma_count_avail();
  return ut_active_ctx->nb_dmadev;
}

/* The DMA devices of ut_dma_auto_add_dmadev(), else the real ones */
static int16_t ut_rte_dma_next_dev(int16_t start_dev_id) {
  struct ut_dma_auto_ctx* ctx = ut_active_ctx;

  if (!ctx || !ctx->nb_fake_dmadev) return rte_dma_next_dev(start_dev_id);
  if (start_dev_id >= ctx->nb_fake_dmadev) return -1;
  return start_dev_id;
}

static int ut_rte_dma_info_get(int16_t dev_id, struct rte_dma_info* dev_info) {
  struct ut_dma_auto_ctx* ctx = ut_active_ctx;

  if (!ctx || !ctx->nb_fake_dmadev) return rte_dma_info_get(dev_id, dev_info);
  memset(dev_info, 0, sizeof(*dev_info));
  dev_info->dev_name = ctx->fake_dmadev_name[dev_id];
  dev_info->numa_node = ctx->fake_dmadev_numa[dev_id];
  return 0;
}

static int ut_write_val(const char* dir, const char* attr, const char* fmt, long val) {
  char path[PATH_MAX];

  if (snprintf(path, sizeof(path), "%s/%s", dir, attr) >= (int)sizeof(path))
    return -ENAMETOOLONG;
  FILE* fp = fopen(path, "w");
  if (!fp) return -errno;
  (void)fprintf(fp, fmt, val);
  (void)fprintf(fp, "\n");
  return fclose(fp) ? -errno : 0;
}

static int ut_rm_entry(const char* path, const struct stat* sb, int flag,
                       struct FTW* ftw) {
  (void)sb;
  (void)flag;
  (void)ftw;
  return remove(path);
}

ut_dma_auto_ctx* ut_dma_auto_create(void) {
  if (ut_eal_init() < 0) return NULL;

  struct ut_dma_auto_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;
  (void)snprintf(ctx->root, sizeof(ctx->root), "/tmp/mt_dma_auto_test.XXXXXX");
  if (!mkdtemp(ctx->root)) {
    free(ctx);
    return NULL;
  }
  for (int i = 0; i < UT_DMA_AUTO_PROBES_MAX; i++) ctx->probe_dmadevs[i] = 1;
  ctx->impl.type = MT_HANDLE_MAIN;

  (void)snprintf(ut_dma_pci_dir, sizeof(ut_dma_pci_dir), "%s", ctx->root);
  ut_active_ctx = ctx;
  return ctx;
}

void ut_dma_auto_destroy(ut_dma_auto_ctx* ctx) {
  if (!ctx) return;
  if (ctx->dma_inited) {
    mt_dma_uinit(&ctx->impl);
    mt_pthread_mutex_destroy(&mt_get_dma_mgr(&ctx->impl)->mutex);
  }
  ut_active_ctx = NULL;
  (void)snprintf(ut_dma_pci_dir, sizeof(ut_dma_pci_dir), "%s", ut_dma_real_pci_dir);
  nftw(ctx->root, ut_rm_entry, 16, FTW_DEPTH | FTW_PHYS);
  free(ctx);
}

void ut_dma_auto_add_port(ut_dma_auto_ctx* ctx, int socket_id) {
  struct mtl_init_params* p = mt_get_user_params(&ctx->impl);

  ctx->impl.inf[p->num_ports].socket_id = socket_id;
  p->num_ports++;
}

int ut_dma_auto_add_dev(ut_dma_auto_ctx* ctx, const char* bdf, uint16_t vendor,
                        uint16_t device, const char* driver, int numa_node) {
  char dir[PATH_MAX];
  int ret;

  if (snprintf(dir, sizeof(dir), "%s/%s", ctx->root, bdf) >= (int)sizeof(dir))
    return -ENAMETOOLONG;
  if (mkdir(dir, 0755) < 0) return -errno;
  ret = ut_write_val(dir, "vendor", "0x%04lx", vendor);
  if (ret < 0) return ret;
  ret = ut_write_val(dir, "device", "0x%04lx", device);
  if (ret < 0) return ret;
  ret = ut_write_val(dir, "numa_node", "%ld", numa_node);
  if (ret < 0) return ret;
  if (!driver) return 0;

  char link[PATH_MAX];
  char target[PATH_MAX];
  if (snprintf(link, sizeof(link), "%s/driver", dir) >= (int)sizeof(link))
    return -ENAMETOOLONG;
  if (snprintf(target, sizeof(target), "../../../bus/pci/drivers/%s", driver) >=
      (int)sizeof(target))
    return -ENAMETOOLONG;
  return symlink(target, link) < 0 ? -errno : 0;
}

void ut_dma_auto_set_probe(ut_dma_auto_ctx* ctx, int call, int ret, int nb_dmadev) {
  ctx->probe_ret[call] = ret;
  ctx->probe_dmadevs[call] = nb_dmadev;
}

static void ut_dma_count_warns(enum mtl_log_level level, const char* format, ...) {
  (void)format;
  if (level >= MTL_LOG_LEVEL_WARNING) ut_active_ctx->init_warns++;
}

int ut_dma_auto_init(ut_dma_auto_ctx* ctx, bool dma_auto) {
  struct mtl_init_params* p = mt_get_user_params(&ctx->impl);

  if (dma_auto) p->flags |= MTL_FLAG_DMA_AUTO;
  mtl_set_log_printer(ut_dma_count_warns);
  int ret = mt_dma_init(&ctx->impl);
  mtl_set_log_printer(NULL);
  if (!ret) ctx->dma_inited = true;
  return ret;
}

int ut_dma_auto_nb_probes(ut_dma_auto_ctx* ctx) {
  return ctx->nb_probes;
}

const char* ut_dma_auto_probe_bdf(ut_dma_auto_ctx* ctx, int call) {
  return ctx->probe_bdf[call];
}

int ut_dma_auto_add_dmadev(ut_dma_auto_ctx* ctx, const char* name, int numa_node) {
  if (ctx->nb_fake_dmadev >= UT_DMA_DEVS_MAX) return -ENOSPC;
  int id = ctx->nb_fake_dmadev++;
  (void)snprintf(ctx->fake_dmadev_name[id], sizeof(ctx->fake_dmadev_name[id]), "%s",
                 name);
  ctx->fake_dmadev_numa[id] = (int16_t)numa_node;
  return 0;
}

int ut_dma_auto_nb_dma_dev(ut_dma_auto_ctx* ctx) {
  return mt_get_dma_mgr(&ctx->impl)->num_dma_dev;
}

int ut_dma_auto_dma_dev_socket(ut_dma_auto_ctx* ctx, int idx) {
  return mt_get_dma_mgr(&ctx->impl)->devs[idx].soc_id;
}

int ut_dma_auto_init_warns(ut_dma_auto_ctx* ctx) {
  return ctx->init_warns;
}
