/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "mt_dev.h"

#include <rte_hypervisor.h>

#include "../mt_flow.h"
#include "../mt_hdr_split.h"
#include "../mt_log.h"
#include "../mt_sch.h"
#include "../mt_socket.h"
#include "../mt_stat.h"
#include "../mt_util.h"
#include "mt_af_xdp.h"

static const struct mt_dev_driver_info dev_drvs[] = {
    {
        /* put the default at the first */
        .name = "default",
        .port_type = MT_PORT_PF,
        .drv_type = MT_DRV_DEFAULT,
        .flow_type = MT_FLOW_ALL, /* or MT_FLOW_NONE? */
    },
    {
        .name = "net_ixgbe", /* For ixgbe */
        .port_type = MT_PORT_PF,
        .drv_type = MT_DRV_IXGBE,
        .flow_type = MT_FLOW_NONE,
    },
    {
        .name = "net_ice",
        .port_type = MT_PORT_PF,
        .drv_type = MT_DRV_ICE,
        .flow_type = MT_FLOW_ALL,
        .rl_type = MT_RL_TYPE_TM,
    },
    {
        .name = "net_i40e",
        .port_type = MT_PORT_PF,
        .drv_type = MT_DRV_I40E,
        .flow_type = MT_FLOW_ALL,
    },
    {
        .name = "net_iavf",
        .port_type = MT_PORT_VF,
        .drv_type = MT_DRV_IAVF,
        .flow_type = MT_FLOW_ALL,
        .rl_type = MT_RL_TYPE_TM,
        .flags = MT_DRV_F_USE_MC_ADDR_LIST,
    },
    {
        .name = "net_e1000_igb",
        .port_type = MT_PORT_PF,
        .drv_type = MT_DRV_E1000_IGB,
        .flow_type = MT_FLOW_ALL,
    },
    {
        .name = "net_igc",
        .port_type = MT_PORT_PF,
        .drv_type = MT_DRV_IGC,
        .flow_type = MT_FLOW_NO_IP,
    },
    {
        .name = "net_ena", /* aws */
        .port_type = MT_PORT_VF,
        .drv_type = MT_DRV_ENA,
        .flow_type = MT_FLOW_NONE,
        .flags = MT_DRV_F_NO_STATUS_RESET,
    },
    {
        .name = "mlx5_pci",
        .port_type = MT_PORT_PF,
        .drv_type = MT_DRV_MLX5,
        .flow_type = MT_FLOW_ALL,
    },
    /* below for other not MTL_PMD_DPDK_USER */
    {
        .name = "net_af_xdp",
        .port_type = MT_PORT_DPDK_AF_XDP,
        .drv_type = MT_DRV_DPDK_AF_XDP,
        .flow_type = MT_FLOW_ALL,
        .flags = MT_DRV_F_NO_CNI | MT_DRV_F_USE_KERNEL_CTL | MT_DRV_F_RX_POOL_COMMON |
                 MT_DRV_F_KERNEL_BASED,
    },
    {
        .name = "net_af_packet",
        .port_type = MT_PORT_DPDK_AF_PKT,
        .drv_type = MT_DRV_DPDK_AF_PKT,
        .flow_type = MT_FLOW_ALL,
        .flags = MT_DRV_F_USE_KERNEL_CTL | MT_DRV_F_RX_POOL_COMMON | MT_DRV_F_RX_NO_FLOW |
                 MT_DRV_F_KERNEL_BASED | MT_DRV_F_MCAST_IN_DP,
    },
    {
        .name = "kernel_socket",
        .port_type = MT_PORT_KERNEL_SOCKET,
        .drv_type = MT_DRV_KERNEL_SOCKET,
        .flow_type = MT_FLOW_ALL,
        .flags = MT_DRV_F_NOT_DPDK_PMD | MT_DRV_F_NO_CNI | MT_DRV_F_USE_KERNEL_CTL |
                 MT_DRV_F_RX_NO_FLOW | MT_DRV_F_MCAST_IN_DP | MT_DRV_F_KERNEL_BASED,
    },
    {
        .name = "native_af_xdp",
        .port_type = MT_PORT_NATIVE_AF_XDP,
        .drv_type = MT_DRV_NATIVE_AF_XDP,
        .flow_type = MT_FLOW_ALL,
        .flags = MT_DRV_F_NOT_DPDK_PMD | MT_DRV_F_NO_CNI | MT_DRV_F_USE_KERNEL_CTL |
                 MT_DRV_F_RX_POOL_COMMON | MT_DRV_F_MCAST_IN_DP | MT_DRV_F_KERNEL_BASED,
    }};

static int parse_driver_info(const char* driver, struct mt_dev_driver_info* drv_info) {
  for (size_t i = 0; i < MTL_ARRAY_SIZE(dev_drvs); i++) {
    if (!strcmp(dev_drvs[i].name, driver)) {
      *drv_info = dev_drvs[i];
      return 0;
    }
  }

  warn("%s, unknown nic driver %s, use the default drv info\n", __func__, driver);
  warn("%s, use the default drv info, please add one item in dev_drvs array\n", __func__);
  *drv_info = dev_drvs[0]; /* the default is always the first one in the arrays */
  return 0;
}

static void dev_eth_xstat(uint16_t port_id) {
  /* Get count */
  int cnt = rte_eth_xstats_get_names(port_id, NULL, 0);
  if (cnt < 0) {
    err("%s(%u), get names fail\n", __func__, port_id);
    return;
  }

  /* Get id-name lookup table */
  struct rte_eth_xstat_name names[cnt];
  memset(names, 0, cnt * sizeof(names[0]));
  if (cnt != rte_eth_xstats_get_names(port_id, &names[0], cnt)) {
    err("%s(%u), get cnt names fail\n", __func__, port_id);
    return;
  }

  /* Get stats themselves */
  struct rte_eth_xstat xstats[cnt];
  memset(xstats, 0, cnt * sizeof(xstats[0]));
  if (cnt != rte_eth_xstats_get(port_id, &xstats[0], cnt)) {
    err("%s(%u), cnt mismatch\n", __func__, port_id);
    return;
  }

  /* Display xstats, err level since this called only with error case */
  for (int i = 0; i < cnt; i++) {
    if (xstats[i].value) {
      err("%s: %" PRIu64 "\n", names[i].name, xstats[i].value);
    }
  }
}

static inline void diff_and_update(uint64_t* new, uint64_t* old) {
  uint64_t temp = *new;
  *new -= *old;
  *old = temp;
}

static void stat_update_dpdk(struct mtl_port_status* sum, struct rte_eth_stats* update,
                             enum mt_driver_type drv_type) {
  sum->rx_packets += update->ipackets;
  sum->tx_packets += update->opackets;
  sum->rx_bytes += update->ibytes;
  sum->tx_bytes += update->obytes;
  sum->rx_err_packets += update->ierrors;
  /* iavf wrong report the tx error */
  if (drv_type != MT_DRV_IAVF) sum->tx_err_packets += update->oerrors;
  sum->rx_hw_dropped_packets += update->imissed;
  sum->rx_nombuf_packets += update->rx_nombuf;
}

static int dev_inf_get_stat_dpdk(struct mt_interface* inf) {
  enum mtl_port port = inf->port;
  uint16_t port_id = inf->port_id;
  enum mt_driver_type drv_type = inf->drv_info.drv_type;
  struct rte_eth_stats stats;
  int ret;

  rte_spinlock_lock(&inf->stats_lock);

  ret = rte_eth_stats_get(port_id, &stats);
  if (ret < 0) {
    rte_spinlock_unlock(&inf->stats_lock);
    err("%s(%d), eth stats get fail %d\n", __func__, port, ret);
    return ret;
  }

  struct mtl_port_status* dev_stats_not_reset = inf->dev_stats_not_reset;
  if (dev_stats_not_reset) {
    dbg("%s(%d), diff_and_update\n", __func__, port);
    diff_and_update(&stats.ipackets, &dev_stats_not_reset->rx_packets);
    diff_and_update(&stats.opackets, &dev_stats_not_reset->tx_packets);
    diff_and_update(&stats.ibytes, &dev_stats_not_reset->rx_bytes);
    diff_and_update(&stats.obytes, &dev_stats_not_reset->tx_bytes);
    diff_and_update(&stats.ierrors, &dev_stats_not_reset->rx_err_packets);
    diff_and_update(&stats.oerrors, &dev_stats_not_reset->tx_err_packets);
    diff_and_update(&stats.imissed, &dev_stats_not_reset->rx_hw_dropped_packets);
    diff_and_update(&stats.rx_nombuf, &dev_stats_not_reset->rx_nombuf_packets);
  }

  struct mtl_port_status* stats_sum = &inf->stats_sum;
  stat_update_dpdk(stats_sum, &stats, drv_type);
  struct mtl_port_status* port_stats = &inf->user_stats_port;
  stat_update_dpdk(port_stats, &stats, drv_type);
  struct mtl_port_status* stats_admin = &inf->stats_admin;
  stat_update_dpdk(stats_admin, &stats, drv_type);

  if (!dev_stats_not_reset) {
    dbg("%s(%d), reset eth status\n", __func__, port);
    rte_eth_stats_reset(port_id);
  }

  rte_spinlock_unlock(&inf->stats_lock);
  return 0;
}

static void stat_update_sw(struct mtl_port_status* sum, struct mtl_port_status* update) {
  sum->rx_packets += update->rx_packets;
  sum->tx_packets += update->tx_packets;
  sum->rx_bytes += update->rx_bytes;
  sum->tx_bytes += update->tx_bytes;
  sum->rx_err_packets += update->rx_err_packets;
  sum->tx_err_packets += update->tx_err_packets;
  sum->rx_hw_dropped_packets += update->rx_hw_dropped_packets;
  sum->rx_nombuf_packets += update->rx_nombuf_packets;
}

static int dev_inf_get_stat_sw(struct mt_interface* inf) {
  struct mtl_port_status* stats = inf->dev_stats_sw;

  rte_spinlock_lock(&inf->stats_lock);

  struct mtl_port_status* stats_sum = &inf->stats_sum;
  stat_update_sw(stats_sum, stats);
  struct mtl_port_status* port_stats = &inf->user_stats_port;
  stat_update_sw(port_stats, stats);
  struct mtl_port_status* stats_admin = &inf->stats_admin;
  stat_update_sw(stats_admin, stats);

  memset(stats, 0, sizeof(*stats));

  rte_spinlock_unlock(&inf->stats_lock);
  return 0;
}

static int dev_inf_get_stat(struct mt_interface* inf) {
  if (inf->dev_stats_sw)
    return dev_inf_get_stat_sw(inf);
  else
    return dev_inf_get_stat_dpdk(inf);
}

static int dev_inf_stat(void* pri) {
  struct mt_interface* inf = pri;
  struct mtl_main_impl* impl = inf->parent;
  enum mtl_port port = inf->port;
  uint16_t port_id = inf->port_id;
  struct mtl_port_status* stats_sum;

  if (mt_if_port_is_down(impl, port)) {
    notice("DEV(%d): port is down\n", port);
    return 0;
  }

  dev_inf_get_stat(inf);
  stats_sum = &inf->stats_sum;

  double dump_period_s = mt_stat_dump_period_s(impl);
  double orate_m = (double)stats_sum->tx_bytes * 8 / dump_period_s / MTL_STAT_M_UNIT;
  double irate_m = (double)stats_sum->rx_bytes * 8 / dump_period_s / MTL_STAT_M_UNIT;

  notice("DEV(%d): Avr rate, tx: %f Mb/s, rx: %f Mb/s, pkts, tx: %" PRIu64
         ", rx: %" PRIu64 "\n",
         port, orate_m, irate_m, stats_sum->tx_packets, stats_sum->rx_packets);
  if (stats_sum->rx_hw_dropped_packets || stats_sum->rx_err_packets ||
      stats_sum->rx_nombuf_packets || stats_sum->tx_err_packets) {
    err("DEV(%d): Status: rx_hw_dropped_packets %" PRIu64 " rx_err_packets %" PRIu64
        " rx_nombuf_packets %" PRIu64 " tx_err_packets %" PRIu64 "\n",
        port, stats_sum->rx_hw_dropped_packets, stats_sum->rx_err_packets,
        stats_sum->rx_nombuf_packets, stats_sum->tx_err_packets);
    dev_eth_xstat(port_id);
  }

  if (!inf->dev_stats_not_reset && !inf->dev_stats_sw) {
    rte_eth_xstats_reset(port_id);
  }

  /* clear the stats_sum */
  memset(stats_sum, 0, sizeof(*stats_sum));

  return 0;
}

struct dev_eal_init_args {
  int argc;
  char** argv;
  int result;
};

static void* dev_eal_init_thread(void* arg) {
  struct dev_eal_init_args* init = arg;

  dbg("%s, start\n", __func__);
  init->result = rte_eal_init(init->argc, init->argv);
  return NULL;
}

static void dev_build_pci_devarg(const struct mtl_init_params* p, enum mtl_port port,
                                 char* out, size_t len) {
  uint32_t rl_burst_size = p->port_params[port].rl_burst_size;

  if (rl_burst_size)
    snprintf(out, len, "%s,rl_burst_size=%u", p->port[port], rl_burst_size);
  else
    snprintf(out, len, "%s", p->port[port]);
}

#ifndef WINDOWSENV
#include <dlfcn.h>
#include <sys/stat.h>

static bool dev_is_dir(const char* path) {
  struct stat st;
  return !stat(path, &st) && S_ISDIR(st.st_mode);
}

/* a dangling compiled-in PMD dir's tail after the eal_dir name, put beside eal_dir */
static int dev_eal_pmd_dir(const char* compiled_dir, const char* eal_dir, char* out,
                           size_t len) {
  const char* eal_name = strrchr(eal_dir, '/');
  size_t name_len;
  const char* tail = NULL;
  int ret;

  if (!compiled_dir[0] || dev_is_dir(compiled_dir)) return -EEXIST;
  eal_name = eal_name ? eal_name + 1 : eal_dir;
  name_len = strlen(eal_name);
  for (const char* c = strchr(compiled_dir, '/'); name_len && c; c = strchr(c + 1, '/')) {
    if (!strncmp(c + 1, eal_name, name_len) && c[1 + name_len] == '/')
      tail = c + 2 + name_len;
  }
  if (!tail) {
    tail = compiled_dir + strlen(compiled_dir);
    for (int slashes = 0; tail > compiled_dir; tail--) {
      if (*(tail - 1) == '/' && ++slashes == 2) break;
    }
  }
  ret = snprintf(out, len, "%s/%s", eal_dir, tail);
  if (ret < 0 || (size_t)ret >= len) return -ENAMETOOLONG;
  if (!dev_is_dir(out)) return -ENOENT;
  return 0;
}

static int dev_eal_loaded_pmd_dir(char* out, size_t len) {
  Dl_info dl_info;
  char eal_dir[PATH_MAX];
  int ret;

  if (!dladdr((void*)rte_eal_init, &dl_info) || !dl_info.dli_fname) return -ENOENT;
  /* a static DPDK is linked into the caller, its drivers too */
  const char* eal_name = strrchr(dl_info.dli_fname, '/');
  eal_name = eal_name ? eal_name + 1 : dl_info.dli_fname;
  if (strncmp(eal_name, "librte_eal", strlen("librte_eal"))) return -ENOENT;
  ret = snprintf(eal_dir, sizeof(eal_dir), "%s", dl_info.dli_fname);
  if (ret < 0 || (size_t)ret >= sizeof(eal_dir)) return -ENAMETOOLONG;
  char* slash = strrchr(eal_dir, '/');
  if (!slash) return -ENOENT;
  *slash = '\0';
  return dev_eal_pmd_dir(RTE_EAL_PMD_PATH, eal_dir, out, len);
}
#else
static int dev_eal_loaded_pmd_dir(char* out, size_t len) {
  MTL_MAY_UNUSED(out);
  MTL_MAY_UNUSED(len);
  return -ENOTSUP;
}
#endif

static int dev_eal_init(struct mtl_init_params* p, struct mt_kport_info* kport_info) {
  char* argv[MT_EAL_MAX_ARGS];
  int argc, ret;
  int num_ports = RTE_MIN(p->num_ports, MTL_PORT_MAX);
  static bool eal_initted = false; /* eal cann't re-enter in one process */
  bool has_afxdp = false;
  bool has_afpkt = false;
  char port_params[MTL_PORT_MAX][MT_EAL_PORT_ARG_MAX_LEN];
  char* port_param;
  int pci_ports = 0;
  enum mtl_pmd_type pmd;

  argc = 0;

  argv[argc] = MT_DPDK_LIB_NAME;
  argc++;
#ifndef WINDOWSENV
  argv[argc] = "--file-prefix";
  argc++;
  argv[argc] = MT_DPDK_LIB_NAME;
  argc++;
  argv[argc] = "--match-allocations";
  argc++;
#endif
  argv[argc] = "--in-memory";
  argc++;

  /* the EAL of Windows has no --socket-mem */
  char memory_mb[16];
  const char* user_memory_mb = getenv("MTL_EAL_MEMORY_MB");
  if (user_memory_mb && user_memory_mb[0]) {
    char* end;
    errno = 0;
    unsigned long mb = strtoul(user_memory_mb, &end, 10);
    if (!isdigit((unsigned char)user_memory_mb[0]) || *end || errno || !mb ||
        mb > INT32_MAX) {
      err("%s, MTL_EAL_MEMORY_MB %s is not a size in MB\n", __func__, user_memory_mb);
      return -EINVAL;
    }
    info("%s, eal memory: %lu MB (MTL_EAL_MEMORY_MB)\n", __func__, mb);
    snprintf(memory_mb, sizeof(memory_mb), "%lu", mb);
    argv[argc] = "-m";
    argc++;
    argv[argc] = memory_mb;
    argc++;
  }

  for (int i = 0; i < num_ports; i++) {
    pmd = p->pmd[i];
    if (pmd == MTL_PMD_KERNEL_SOCKET) {
      const char* if_name = mt_kernel_port2if(p->port[i]);
      if (!if_name) return -EINVAL;
      snprintf(kport_info->dpdk_port[i], MTL_PORT_MAX_LEN, "kernel_socket_%d", i);
      snprintf(kport_info->kernel_if[i], MTL_PORT_MAX_LEN, "%s", if_name);
      continue;
    } else if (pmd == MTL_PMD_NATIVE_AF_XDP) {
      const char* if_name = mt_native_afxdp_port2if(p->port[i]);
      if (!if_name) return -EINVAL;
      snprintf(kport_info->dpdk_port[i], MTL_PORT_MAX_LEN, "native_af_xdp_%d", i);
      snprintf(kport_info->kernel_if[i], MTL_PORT_MAX_LEN, "%s", if_name);
      continue;
    } else if (pmd == MTL_PMD_DPDK_AF_XDP) {
      argv[argc] = "--vdev";
      has_afxdp = true;
    } else if (pmd == MTL_PMD_DPDK_AF_PACKET) {
      argv[argc] = "--vdev";
      has_afpkt = true;
    } else if (pmd == MTL_PMD_DPDK_USER) {
      argv[argc] = "-a";
      pci_ports++;
    } else {
      err("%s(%d), unknown pmd %d\n", __func__, i, pmd);
      return -ENOTSUP;
    }
    argc++;
    port_param = port_params[i];
    memset(port_param, 0, sizeof(port_params[i]));

    uint16_t queue_pair_cnt = RTE_MAX(p->tx_queues_cnt[i], p->rx_queues_cnt[i]);
    if (p->pmd[i] == MTL_PMD_DPDK_AF_XDP) {
      const char* if_name = mt_dpdk_afxdp_port2if(p->port[i]);
      if (!if_name) return -EINVAL;
      snprintf(port_param, sizeof(port_params[i]),
               "net_af_xdp%d,iface=%s,start_queue=%u,queue_count=%u", i, if_name,
               MT_DPDK_AF_XDP_START_QUEUE, queue_pair_cnt);
      /* save kport info */
      snprintf(kport_info->dpdk_port[i], MTL_PORT_MAX_LEN, "net_af_xdp%d", i);
      snprintf(kport_info->kernel_if[i], MTL_PORT_MAX_LEN, "%s", if_name);
    } else if (p->pmd[i] == MTL_PMD_DPDK_AF_PACKET) {
      const char* if_name = mt_dpdk_afpkt_port2if(p->port[i]);
      if (!if_name) return -EINVAL;
      snprintf(port_param, sizeof(port_params[i]),
               "eth_af_packet%d,iface=%s,framesz=2048,blocksz=4096,qpairs=%u", i, if_name,
               queue_pair_cnt + 1);
      /* save kport info */
      snprintf(kport_info->dpdk_port[i], MTL_PORT_MAX_LEN, "eth_af_packet%d", i);
      snprintf(kport_info->kernel_if[i], MTL_PORT_MAX_LEN, "%s", if_name);
    } else {
      dev_build_pci_devarg(p, i, port_param, sizeof(port_params[i]));
    }
    info("%s(%d), port_param: %s\n", __func__, i, port_param);
    argv[argc] = port_param;
    argc++;
  }

  /* amend dma dev port */
  uint8_t num_dma_dev_port = RTE_MIN(p->num_dma_dev_port, MTL_DMA_DEV_MAX);
  dbg("%s, dma dev no %u\n", __func__, p->num_dma_dev_port);
  for (uint8_t i = 0; i < num_dma_dev_port; i++) {
    argv[argc] = "-a";
    pci_ports++;
    argc++;
    argv[argc] = p->dma_dev_port[i];
    argc++;
  }

  /* --main-lcore */
  char main_lcore[64];

  if (p->main_lcore) {
    argv[argc] = "--main-lcore";
    argc++;

    info("%s, main_lcore: %u\n", __func__, p->main_lcore);
    snprintf(main_lcore, sizeof(main_lcore), "%u", p->main_lcore);
    argv[argc] = main_lcore;
    argc++;
  }

  char lcores[MT_EAL_LCORES_MAX_LEN];
  const char* user_lcores = p->lcores ? p->lcores : getenv("MTL_LCORES");
  if (user_lcores && user_lcores[0]) {
    argv[argc] = "-l";
    argc++;
    info("%s, lcores: %s%s\n", __func__, user_lcores, p->lcores ? "" : " (MTL_LCORES)");
    int len = snprintf(lcores, sizeof(lcores), "%u,%s", p->main_lcore, user_lcores);
    if (len < 0 || len >= (int)sizeof(lcores)) {
      err("%s, lcores list too long: %s\n", __func__, user_lcores);
      return -EINVAL;
    }
    argv[argc] = lcores;
    argc++;
  }

#if RTE_VERSION >= RTE_VERSION_NUM(25, 11, 0, 0)
  /* the lcore id is the CPU id only if this DPDK numbers every CPU of the host */
  long cpus = sysconf(_SC_NPROCESSORS_CONF);
  if (cpus > RTE_MAX_LCORE) {
    warn("%s, %ld CPUs > RTE_MAX_LCORE %d, remap lcore ids: processes can share lcores\n",
         __func__, cpus, RTE_MAX_LCORE);
#ifdef WINDOWSENV
    warn("%s, rebuild DPDK with meson setup -Dmax_lcores=%ld\n", __func__, cpus);
#else
    warn("%s, rebuild DPDK with DPDK_MAX_LCORES=%ld ./script/mtl_build_dpdk.sh -f\n",
         __func__, cpus);
#endif
    argv[argc] = "--remap-lcore-ids";
    argc++;
  }
#endif

  if (!pci_ports) {
    argv[argc] = "--no-pci";
    argc++;
  }

  if (p->iova_mode > MTL_IOVA_MODE_AUTO && p->iova_mode < MTL_IOVA_MODE_MAX) {
    argv[argc] = "--iova-mode";
    argc++;
    if (p->iova_mode == MTL_IOVA_MODE_VA)
      argv[argc] = "va";
    else if (p->iova_mode == MTL_IOVA_MODE_PA)
      argv[argc] = "pa";
    argc++;
  }

  argv[argc] = "--log-level";
  argc++;
  if (p->log_level == MTL_LOG_LEVEL_DEBUG) {
    argv[argc] = "user*:debug";
  } else if (p->log_level == MTL_LOG_LEVEL_INFO) {
    if (has_afxdp && has_afpkt)
      argv[argc] = "pmd.net.af_xdp,pmd.net.af_packet,info";
    else if (has_afxdp)
      argv[argc] = "pmd.net.af_xdp,info";
    else if (has_afpkt)
      argv[argc] = "pmd.net.af_packet,info";
    else
      argv[argc] = "info";
  } else if (p->log_level == MTL_LOG_LEVEL_NOTICE) {
    argv[argc] = "notice";
  } else if (p->log_level == MTL_LOG_LEVEL_WARNING) {
    argv[argc] = "warning";
  } else if (p->log_level == MTL_LOG_LEVEL_ERR) {
    argv[argc] = "error";
  } else if (p->log_level == MTL_LOG_LEVEL_CRIT) {
    argv[argc] = "crit";
  } else {
    err("%s, unknown log level %d\n", __func__, p->log_level);
    return -EINVAL;
  }
  argc++;
  mt_set_log_global_level(p->log_level);

  if (p->flags & MTL_FLAG_RXTX_SIMD_512) {
    argv[argc] = "--force-max-simd-bitwidth=512";
    argc++;
  }

  char pmd_dir[PATH_MAX];
  if (!dev_eal_loaded_pmd_dir(pmd_dir, sizeof(pmd_dir))) {
    info("%s, pmd dir: %s\n", __func__, pmd_dir);
    argv[argc] = "-d";
    argc++;
    argv[argc] = pmd_dir;
    argc++;
  }

  argv[argc] = "--";
  argc++;

  if (eal_initted) {
    info("%s, eal not support re-init\n", __func__);
    return -EIO;
  }

  /* dpdk default pin CPU to main lcore in the call of rte_eal_init */
  struct dev_eal_init_args i_args;
  memset(&i_args, 0, sizeof(i_args));
  i_args.argc = argc;
  i_args.argv = argv;
  pthread_t eal_init_thread = 0;
  ret = pthread_create(&eal_init_thread, NULL, dev_eal_init_thread, &i_args);
  if (ret < 0) {
    err("%s, pthread_create fail\n", __func__);
    return ret;
  }
  info("%s, wait eal_init_thread done\n", __func__);
  pthread_join(eal_init_thread, NULL);
  ret = i_args.result;
  if (ret < 0) return ret;

  eal_initted = true;

  return 0;
}

int dev_rx_runtime_queue_start(struct mtl_main_impl* impl, enum mtl_port port) {
  struct mt_interface* inf = mt_if(impl, port);
  int ret;
  struct mt_rx_queue* rx_queue;

  for (uint16_t q = 0; q < inf->nb_rx_q; q++) {
    rx_queue = &inf->rx_queues[q];
    if (rx_queue->active) {
      ret = rte_eth_dev_rx_queue_start(inf->port_id, q);
      if (ret < 0)
        err("%s(%d), start runtime rx queue %d fail %d\n", __func__, port, q, ret);
    }
  }

  return 0;
}

/* flush all the old bufs in the rx queue already */
static int dev_flush_rx_queue(struct mt_interface* inf, struct mt_rx_queue* queue) {
  int mbuf_size = 128;
  int loop = inf->nb_rx_desc / mbuf_size;
  struct rte_mbuf* mbuf[mbuf_size];
  uint16_t rv;

  for (int i = 0; i < loop; i++) {
    rv = mt_dpdk_rx_burst(queue, &mbuf[0], mbuf_size);
    if (!rv) break;
    rte_pktmbuf_free_bulk(&mbuf[0], rv);
  }

  return 0;
}

#define ST_SHAPER_PROFILE_ID 1
#define ST_ROOT_NODE_ID 256
#define ST_TM_NONLEAF_NODES_NUM_PF 7
#define ST_TM_NONLEAF_NODES_NUM_VF 2
#define ST_TM_LAST_NONLEAF_NODE_ID_VF (ST_ROOT_NODE_ID + ST_TM_NONLEAF_NODES_NUM_VF - 1)
/* the first PF queue group, a node of the level above the queues */
#define ST_TM_PF_GROUP_NODE_ID (ST_ROOT_NODE_ID + ST_TM_NONLEAF_NODES_NUM_PF - 1)
/* the children of a node of ice levels 5 and 6, which the PMD does not report */
#define ST_TM_PF_CHILDREN_DEFAULT 8
#define ST_DEFAULT_RL_BPS (1024 * 1024 * 1024 / 8) /* 1g bit per second */

static uint32_t dev_rl_level_children(struct mt_interface* inf, uint32_t level) {
  struct rte_tm_level_capabilities cap;
  struct rte_tm_error error;

  memset(&cap, 0, sizeof(cap));
  memset(&error, 0, sizeof(error));
  if (rte_tm_level_capabilities_get(inf->port_id, level, &cap, &error) < 0 ||
      !cap.nonleaf.sched_n_children_max)
    return ST_TM_PF_CHILDREN_DEFAULT;
  return cap.nonleaf.sched_n_children_max;
}

/* a queue past the last group gets a parent that is not in the tree, so its add fails */
static uint32_t dev_rl_queue_parent(struct mt_interface* inf, uint16_t queue) {
  if (inf->drv_info.drv_type == MT_DRV_IAVF) return ST_TM_LAST_NONLEAF_NODE_ID_VF;
  return ST_TM_PF_GROUP_NODE_ID + queue / inf->tx_rl_queues_per_group;
}

/* the PF tree takes the queues of its queue groups, the children of the level above */
static uint32_t dev_rl_pf_tx_q_max(struct mt_interface* inf) {
  uint32_t group_level = ST_TM_NONLEAF_NODES_NUM_PF - 1;

  return dev_rl_level_children(inf, group_level) *
         dev_rl_level_children(inf, group_level - 1);
}

static uint32_t dev_rl_queue_level(struct mt_interface* inf) {
  return inf->drv_info.drv_type == MT_DRV_IAVF ? ST_TM_NONLEAF_NODES_NUM_VF
                                               : ST_TM_NONLEAF_NODES_NUM_PF;
}

static int dev_rl_init_nonleaf_nodes(struct mt_interface* inf) {
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  int ret;
  struct rte_tm_error error;
  struct rte_tm_node_params np;
  uint32_t parent_id = RTE_TM_NODE_ID_NULL;
  uint32_t nonleaf_nodes_num;
  uint32_t groups = 1;
  uint32_t added = 0;

  if (inf->tx_rl_root_active) return 0;

  memset(&error, 0, sizeof(error));
  memset(&np, 0, sizeof(np));

  np.shaper_profile_id = RTE_TM_SHAPER_PROFILE_ID_NONE;
  np.nonleaf.n_sp_priorities = 1;
  if (inf->drv_info.drv_type == MT_DRV_IAVF) {
    nonleaf_nodes_num = ST_TM_NONLEAF_NODES_NUM_VF;
  } else {
    nonleaf_nodes_num = ST_TM_NONLEAF_NODES_NUM_PF;
    uint32_t per_group = dev_rl_level_children(inf, nonleaf_nodes_num - 1);
    uint32_t max_groups = dev_rl_level_children(inf, nonleaf_nodes_num - 2);
    groups = RTE_MAX(RTE_MIN((inf->nb_tx_q + per_group - 1) / per_group, max_groups), 1u);
    inf->tx_rl_queues_per_group = per_group;
    info("%s(%d), %u queue groups of %u queues\n", __func__, port, groups, per_group);
  }

  /* a chain of one node on each level, then the groups on the last nonleaf level */
  for (uint32_t i = 0; i < nonleaf_nodes_num - 1 + groups; i++) {
    uint32_t level = RTE_MIN(i, nonleaf_nodes_num - 1);
    uint32_t node_id = ST_ROOT_NODE_ID + i;
    ret = rte_tm_node_add(port_id, node_id, parent_id, 0, 1, level, &np, &error);
    if (ret < 0) {
      err("%s(%d), node %u add error: (%d)%s\n", __func__, port, node_id, ret,
          mt_string_safe(error.message));
      while (added) rte_tm_node_delete(port_id, ST_ROOT_NODE_ID + --added, &error);
      return ret;
    }
    added++;
    if (level < nonleaf_nodes_num - 1) parent_id = node_id;
  }

  inf->tx_rl_nonleaf_nodes = added;
  inf->tx_rl_root_active = true;
  return 0;
}

static struct mt_rl_shaper* dev_rl_shaper_add(struct mt_interface* inf, uint64_t bps) {
  struct mt_rl_shaper* shapers = &inf->tx_rl_shapers[0];
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  int ret;
  struct rte_tm_error error;
  struct rte_tm_shaper_params sp;
  uint32_t shaper_profile_id;

  /* the ice PMD reads the peak rate as a 32-bit byte rate */
  if (inf->drv_info.drv_type == MT_DRV_ICE && bps > UINT32_MAX) {
    err("%s(%d), bps %" PRIu64 " above the ice limit %u\n", __func__, port, bps,
        UINT32_MAX);
    return NULL;
  }

  memset(&error, 0, sizeof(error));

  for (int i = 0; i < MT_MAX_RL_ITEMS; i++) {
    if (shapers[i].rl_bps) continue;

    shaper_profile_id = ST_SHAPER_PROFILE_ID + i;

    /* shaper profile with bandwidth */
    memset(&sp, 0, sizeof(sp));
    sp.peak.rate = bps;
    ret = rte_tm_shaper_profile_add(port_id, shaper_profile_id, &sp, &error);
    if (ret < 0) {
      err("%s(%d), shaper add error: (%d)%s\n", __func__, port, ret,
          mt_string_safe(error.message));
      return NULL;
    }

    info("%s(%d), bps %" PRIu64 " on shaper %d\n", __func__, port, bps,
         shaper_profile_id);
    shapers[i].rl_bps = bps;
    shapers[i].shaper_profile_id = shaper_profile_id;
    shapers[i].idx = i;
    return &shapers[i];
  }

  err("%s(%d), no space\n", __func__, port);
  return NULL;
}

static struct mt_rl_shaper* dev_rl_shaper_get(struct mt_interface* inf, uint64_t bps) {
  struct mt_rl_shaper* shapers = &inf->tx_rl_shapers[0];

  for (int i = 0; i < MT_MAX_RL_ITEMS; i++) {
    if (bps == shapers[i].rl_bps) return &shapers[i];
  }

  return dev_rl_shaper_add(inf, bps);
}

/* bps 0 adds each queue without a shaper */
static int dev_init_ratelimit_all(struct mt_interface* inf, uint64_t bps) {
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  struct rte_tm_error error;
  struct rte_tm_node_params qp;
  struct mt_tx_queue* tx_queue;
  int ret;

  memset(&error, 0, sizeof(error));

  for (uint16_t q = 0; q < inf->nb_tx_q; q++) {
    struct mt_rl_shaper* shaper = NULL;

    tx_queue = &inf->tx_queues[q];
    memset(&qp, 0, sizeof(qp));
    qp.shaper_profile_id = RTE_TM_SHAPER_PROFILE_ID_NONE;
    if (bps) {
      shaper = dev_rl_shaper_get(inf, bps);
      if (!shaper) {
        err("%s(%d), rl shaper get fail for q %d\n", __func__, port, q);
        return -EIO;
      }
      qp.shaper_profile_id = shaper->shaper_profile_id;
    }
    qp.leaf.cman = RTE_TM_CMAN_TAIL_DROP;
    qp.leaf.wred.wred_profile_id = RTE_TM_WRED_PROFILE_ID_NONE;
    ret = rte_tm_node_add(port_id, q, dev_rl_queue_parent(inf, q), 0, 1,
                          dev_rl_queue_level(inf), &qp, &error);
    if (ret < 0) {
      err("%s(%d), q %d add fail %d(%s)\n", __func__, port, q, ret,
          mt_string_safe(error.message));
      return ret;
    }
    tx_queue->rl_shapers_mapping = shaper ? shaper->idx : -1;
    tx_queue->rl_node = true;
    tx_queue->bps = bps;
    if (shaper)
      info("%s(%d), q %d link to shaper id %d\n", __func__, port, q,
           shaper->shaper_profile_id);
    else
      info("%s(%d), q %d link to no shaper\n", __func__, port, q);
  }

  ret = rte_tm_hierarchy_commit(port_id, 1, &error);
  if (ret < 0)
    err("%s(%d), commit error (%d)%s\n", __func__, port, ret,
        mt_string_safe(error.message));

  dbg("%s(%d), succ\n", __func__, port);
  return ret;
}

/* bps 0 drops the shaper; -ENOSYS: the PMD has no shaper update */
static int dev_tx_queue_update_rl_shaper(struct mt_interface* inf, uint16_t queue,
                                         uint64_t bps) {
  enum mtl_port port = inf->port;
  struct mt_tx_queue* tx_queue = &inf->tx_queues[queue];
  uint32_t profile_id = RTE_TM_SHAPER_PROFILE_ID_NONE;
  struct mt_rl_shaper* shaper = NULL;
  struct rte_tm_error error;
  int ret;

  if (bps) {
    shaper = dev_rl_shaper_get(inf, bps);
    if (!shaper) {
      err("%s(%d), rl shaper get fail for q %d\n", __func__, port, queue);
      return -EIO;
    }
    profile_id = shaper->shaper_profile_id;
  }

  memset(&error, 0, sizeof(error));
  ret = rte_tm_node_shaper_update(inf->port_id, queue, profile_id, &error);
  if (ret < 0) {
    if (ret != -ENOSYS)
      err("%s(%d), q %d shaper update fail %d(%s)\n", __func__, port, queue, ret,
          mt_string_safe(error.message));
    return ret;
  }

  tx_queue->rl_shapers_mapping = shaper ? shaper->idx : -1;
  tx_queue->bps = bps;
  info("%s(%d), q %d update to bps %" PRIu64 "\n", __func__, port, queue, bps);
  return 0;
}

static bool dev_hdr_split_bound(struct mt_interface* inf) {
  if (!inf->rx_queues) return false;
  for (uint16_t q = 0; q < inf->nb_rx_q; q++) {
    struct mt_hdr_split_pool* hp = inf->rx_queues[q].hdr_split;
    if (hp && hp->slots) return true;
  }
  return false;
}

/* a new queue node; bps 0 links the queue to no shaper, which the PMD and the PF apply
 * as no limit */
static int dev_tx_queue_relink_shaper(struct mt_interface* inf, uint16_t queue,
                                      uint64_t bps) {
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  struct mt_tx_queue* tx_queue = &inf->tx_queues[queue];
  int ret;
  struct rte_tm_error error;
  struct rte_tm_node_params qp;
  struct mt_rl_shaper* shaper = NULL;

  memset(&error, 0, sizeof(error));

  /* the commit stops and starts the port, which runs the pool ops of a bound hdr split
   * queue outside the session lock */
  if (dev_hdr_split_bound(inf)) {
    warn("%s(%d), no rate limit change for q %d while a hdr split session runs\n",
         __func__, port, queue);
    return -EBUSY;
  }

  /* delete old queue node */
  if (tx_queue->rl_node) {
    ret = rte_tm_node_delete(port_id, queue, &error);
    if (ret < 0) {
      err("%s(%d), node %d delete fail %d(%s)\n", __func__, port, queue, ret,
          mt_string_safe(error.message));
      return ret;
    }
    tx_queue->rl_shapers_mapping = -1;
    tx_queue->rl_node = false;
  }

  memset(&qp, 0, sizeof(qp));
  qp.shaper_profile_id = RTE_TM_SHAPER_PROFILE_ID_NONE;
  if (bps) {
    shaper = dev_rl_shaper_get(inf, bps);
    if (!shaper) {
      err("%s(%d), rl shaper get fail for q %d\n", __func__, port, queue);
      return -EIO;
    }
    qp.shaper_profile_id = shaper->shaper_profile_id;
  }
  qp.leaf.cman = RTE_TM_CMAN_TAIL_DROP;
  qp.leaf.wred.wred_profile_id = RTE_TM_WRED_PROFILE_ID_NONE;
  ret = rte_tm_node_add(port_id, queue, dev_rl_queue_parent(inf, queue), 0, 1,
                        dev_rl_queue_level(inf), &qp, &error);
  if (ret < 0) {
    err("%s(%d), q %d add fail %d(%s)\n", __func__, port, queue, ret,
        mt_string_safe(error.message));
    return ret;
  }
  tx_queue->rl_shapers_mapping = shaper ? shaper->idx : -1;
  tx_queue->rl_node = true;
  if (bps)
    info("%s(%d), q %d link to bps %" PRIu64 "\n", __func__, port, queue, bps);
  else
    info("%s(%d), q %d link to no shaper\n", __func__, port, queue);
  rte_atomic32_set(&inf->resetting, true);
  mt_pthread_mutex_lock(&inf->vf_cmd_mutex);
  ret = rte_tm_hierarchy_commit(port_id, 1, &error);
  mt_pthread_mutex_unlock(&inf->vf_cmd_mutex);
  rte_atomic32_set(&inf->resetting, false);
  if (ret < 0) {
    err("%s(%d), commit error (%d)%s\n", __func__, port, ret,
        mt_string_safe(error.message));
    return ret;
  }

  tx_queue->bps = bps;

  return 0;
}

/* bps 0 drops the shaper */
static int dev_tx_queue_set_rl_rate(struct mt_interface* inf, uint16_t queue,
                                    uint64_t bps) {
  struct mt_tx_queue* tx_queue = &inf->tx_queues[queue];
  int ret;

  /* not changed */
  if (bps == tx_queue->bps) return 0;

  /* a PF commit restarts the port; iavf sends queue rates to the PF only at a commit */
  if (tx_queue->rl_node && inf->drv_info.drv_type != MT_DRV_IAVF) {
    ret = dev_tx_queue_update_rl_shaper(inf, queue, bps);
    if (ret != -ENOSYS) return ret;
  }

  /* a VF reset can hold the rx queues for minutes */
  if (inf->hdr_split_rx_queues_end <= inf->system_rx_queues_end)
    return dev_tx_queue_relink_shaper(inf, queue, bps);

  /* no hdr split bind while the commit runs */
  mt_pthread_mutex_lock(&inf->rx_queues_mutex);
  ret = dev_tx_queue_relink_shaper(inf, queue, bps);
  mt_pthread_mutex_unlock(&inf->rx_queues_mutex);
  return ret;
}

static int dev_stop_port(struct mt_interface* inf) {
  int ret;
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;

  if (!(inf->status & MT_IF_STAT_PORT_STARTED)) {
    info("%s(%d), port not started\n", __func__, port);
    return 0;
  }

  if (!(inf->drv_info.flags & MT_DRV_F_NOT_DPDK_PMD)) {
    ret = rte_eth_dev_stop(port_id);
    if (ret < 0) err("%s(%d), rte_eth_dev_stop fail %d\n", __func__, port, ret);
  }

  inf->status &= ~MT_IF_STAT_PORT_STARTED;
  info("%s(%d), succ\n", __func__, port);
  return 0;
}

static int dev_close_port(struct mt_interface* inf) {
  int ret;
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;

  if (!(inf->status & MT_IF_STAT_PORT_CONFIGURED)) {
    info("%s(%d), port not started\n", __func__, port);
    return 0;
  }

  if (!(inf->drv_info.flags & MT_DRV_F_NOT_DPDK_PMD)) {
    ret = rte_eth_dev_close(port_id);
    if (ret < 0) err("%s(%d), rte_eth_dev_close fail %d\n", __func__, port, ret);
  }

  inf->status &= ~MT_IF_STAT_PORT_CONFIGURED;
  info("%s(%d), succ\n", __func__, port);
  return 0;
}

static int dev_detect_link(struct mt_interface* inf, bool relaxed) {
  /* get link speed for the port */
  struct rte_eth_link eth_link;
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  int err;
  int interval_ms =
      relaxed ? MT_DEV_LINK_POLL_INTERVAL_MS_RELAXED : MT_DEV_LINK_POLL_INTERVAL_MS;

  if (inf->drv_info.flags & MT_DRV_F_NOT_DPDK_PMD) {
    dbg("%s(%d), not dpdk based\n", __func__, port);
    return 0;
  }

  memset(&eth_link, 0, sizeof(eth_link));

  for (int i = 0; i < MT_DEV_LINK_POLL_COUNT; i++) {
    err = rte_eth_link_get_nowait(port_id, &eth_link);
    if (err < 0) {
      err("%s, failed to get link status for port %d, ret %d\n", __func__, port_id, err);
      return err;
    }

    if (eth_link.link_status) {
      inf->link_speed = eth_link.link_speed;
      mt_eth_link_dump(port_id);
      return 0;
    }
    mt_sleep_ms(interval_ms); /* only happen on CVL PF and CNV PF */
  }

  mt_eth_link_dump(port_id);
  err("%s(%d), link not connected for %s\n", __func__, port,
      mt_get_user_params(inf->parent)->port[port]);
  return -EIO;
}

static int dev_start_timesync(struct mt_interface* inf) {
  int ret, i = 0, max_retry = 100;
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  struct timespec spec;

  for (i = 0; i < max_retry; i++) {
    ret = rte_eth_timesync_enable(port_id);
    if (ret < 0) {
      err("%s(%d), rte_eth_timesync_enable fail %d\n", __func__, port, ret);
      return ret;
    }

    memset(&spec, 0, sizeof(spec));
    ret = rte_eth_timesync_read_time(port_id, &spec);
    if (ret < 0) {
      err("%s(%d), rte_eth_timesync_read_time fail %d\n", __func__, port, ret);
      return ret;
    }
    if (spec.tv_sec || spec.tv_nsec) {
      /* read and print time */
      rte_eth_timesync_read_time(port_id, &spec);
      struct tm t;
      char date_time[64];
      localtime_r(&spec.tv_sec, &t);
      strftime(date_time, sizeof(date_time), "%Y-%m-%d %H:%M:%S", &t);
      info("%s(%d), init ptp time %s, i %d\n", __func__, port, date_time, i);
      break;
    }
    dbg("%s(%d), tv_sec %" PRIu64 " tv_nsec %" PRIu64 ", i %d\n", __func__, port,
        spec.tv_sec, spec.tv_nsec, i);
    mt_sleep_ms(10);
  }
  if (i >= max_retry) {
    err("%s(%d), fail to get read time\n", __func__, port);
    return -EIO;
  }

  return 0;
}

static const struct rte_eth_conf dev_port_conf = {.txmode = {
                                                      .offloads = 0,
                                                  }};

/* 1:1 map with hash % reta_size % nb_rx_q */
static int dev_config_rss_reta(struct mt_interface* inf) {
  enum mtl_port port = inf->port;
  uint16_t reta_size = inf->dev_info.reta_size;
  int reta_group_size = reta_size / RTE_ETH_RETA_GROUP_SIZE;
  struct rte_eth_rss_reta_entry64 entries[reta_group_size];
  int ret;

  if (!inf->nb_rx_q) {
    err("%s(%d), no rx queue for rss reta\n", __func__, port);
    return -EINVAL;
  }

  memset(entries, 0, sizeof(entries));
  for (int i = 0; i < reta_group_size; i++) {
    entries[i].mask = UINT64_MAX;
    for (int j = 0; j < RTE_ETH_RETA_GROUP_SIZE; j++) {
      entries[i].reta[j] = (i * RTE_ETH_RETA_GROUP_SIZE + j) % inf->nb_rx_q;
    }
  }
  ret = rte_eth_dev_rss_reta_update(inf->port_id, entries, reta_size);
  if (ret < 0) {
    err("%s(%d), rss reta update fail %d\n", __func__, port, ret);
    return ret;
  }

  info("%s(%d), reta size %u\n", __func__, port, reta_size);
  return 0;
}

/* before DPDK 26.07 iavf and ice cleanup frees no mbufs, they wait for reuse */
#ifndef MT_DEV_TX_CLEANUP_FREES
#define MT_DEV_TX_CLEANUP_FREES (RTE_VERSION >= RTE_VERSION_NUM(26, 7, 0, 0))
#endif

/* a shaped iavf/ice port whose PMD frees each burst, on the default ring; set before
 * pacing, so AUTO on tsc stays deep */
static bool dev_tx_deep(struct mt_interface* inf) {
  enum st21_tx_pacing_way pacing = inf->tx_pacing_way;
  enum mt_driver_type drv = inf->drv_info.drv_type;
  bool shaped =
      pacing == ST21_TX_PACING_WAY_RL || pacing == ST21_TX_PACING_WAY_TSN ||
      (pacing == ST21_TX_PACING_WAY_AUTO && inf->drv_info.rl_type == MT_RL_TYPE_TM);

  return shaped && MT_DEV_TX_CLEANUP_FREES && (drv == MT_DRV_IAVF || drv == MT_DRV_ICE) &&
         !mt_user_shared_txq(inf->parent, inf->port) &&
         !mt_get_user_params(inf->parent)->nb_tx_desc;
}

static uint16_t dev_rx_data_room(struct mtl_main_impl* impl, struct mt_interface* inf) {
  if (impl->rx_pool_data_size) return impl->rx_pool_data_size; /* user suggested */
  /* to avoid igc/ixgbe nic split mbuf */
  if (inf->drv_info.drv_type == MT_DRV_IGC || inf->drv_info.drv_type == MT_DRV_IXGBE)
    return MT_MBUF_DEFAULT_DATA_SIZE;
  return ST_PKT_MAX_ETHER_BYTES;
}

static uint16_t dev_sys_rx_queues(struct mtl_main_impl* impl) {
  if (mt_user_no_system_rxq(impl)) return 0;
  uint16_t queues = 1; /* cni rx */
  if (mt_user_ptp_service(impl)) queues++;
#ifdef MTL_HAS_TAP
  queues++;
#endif
  return queues;
}

/* bytes a mbuf takes in an ice/iavf session queue's pool: its own or the mono one */
static uint32_t dev_rx_elem_size(struct mtl_main_impl* impl, struct mt_interface* inf) {
  uint32_t data_room = mt_user_rx_mono_pool(impl) ? MT_MBUF_DEFAULT_DATA_SIZE
                                                  : dev_rx_data_room(impl, inf);

  data_room = RTE_ALIGN_CEIL(data_room, MT_MBUF_CACHE_SIZE) + MT_MBUF_HEADROOM_SIZE;
  return rte_mempool_calc_obj_size(
      sizeof(struct rte_mbuf) + sizeof(struct mt_muf_priv_data) + data_room, 0, NULL);
}

/* rx queues mt_dev_if_init() gives port; dev_probe_port_info() fills max_rx_queues */
static uint32_t dev_port_rx_queues(struct mtl_main_impl* impl, enum mtl_port port) {
  struct mtl_init_params* p = mt_get_user_params(impl);
  uint16_t max_rx_queues = mt_if(impl, port)->dev_info.max_rx_queues;
  uint32_t nb_rx_q = p->rx_queues_cnt[port];

  if (mt_pmd_is_dpdk_af_packet(impl, port)) return 1;
  if (mt_pmd_is_dpdk_user(impl, port)) {
    if (p->rx_sessions_cnt_max) nb_rx_q = p->rx_sessions_cnt_max;
    nb_rx_q += dev_sys_rx_queues(impl);
  }
  if (max_rx_queues) nb_rx_q = RTE_MIN(nb_rx_q, max_rx_queues);
  return nb_rx_q;
}

static uint32_t dev_socket_rx_queues(struct mtl_main_impl* impl, int socket) {
  uint32_t nb_rx_q = 0;

  for (int i = 0; i < mt_num_ports(impl); i++)
    if (mt_socket_id(impl, i) == socket) nb_rx_q += dev_port_rx_queues(impl, i);
  return nb_rx_q;
}

/* 2048 when the mbufs of nb_rx_q rings of 2048 fit the L3 share, else 1024 */
static uint16_t dev_rx_desc_by_l3(uint64_t l3_size, uint32_t nb_rx_q,
                                  uint32_t elem_size) {
  if (!l3_size || !nb_rx_q) return MT_DEV_RX_DESC;
  uint64_t fit = l3_size * MT_DEV_RX_L3_PERCENT / 100 / ((uint64_t)nb_rx_q * elem_size);
  return fit >= MT_DEV_RX_DESC ? MT_DEV_RX_DESC : MT_DEV_RX_DESC_MIN;
}

/* ice/iavf, dedicated rx queues and cpus, and a known node L3 share */
static bool dev_rx_l3_fit(struct mt_interface* inf) {
  struct mtl_main_impl* impl = inf->parent;
  enum mt_driver_type drv = inf->drv_info.drv_type;

  return (drv == MT_DRV_ICE || drv == MT_DRV_IAVF) && !mt_user_tasklet_thread(impl) &&
         !mt_user_shared_rxq(impl, inf->port) && !mt_has_srss(impl, inf->port) &&
         rte_hypervisor_get() == RTE_HYPERVISOR_NONE && mt_l3_size(inf->socket_id);
}

/* the ring depth at which the rx mbufs of every rx queue of the socket fill its L3 */
static uint32_t dev_rx_l3_desc(struct mt_interface* inf) {
  struct mtl_main_impl* impl = inf->parent;
  uint64_t bytes_per_desc =
      (uint64_t)dev_socket_rx_queues(impl, inf->socket_id) * dev_rx_elem_size(impl, inf);

  return bytes_per_desc ? mt_l3_size(inf->socket_id) / bytes_per_desc : 0;
}

static uint16_t dev_rx_desc_default(struct mt_interface* inf) {
  struct mtl_main_impl* impl = inf->parent;

  if (!inf->rx_l3_fit) return MT_DEV_RX_DESC;
  uint32_t elem_size = dev_rx_elem_size(impl, inf);
  uint32_t nb_rx_q = dev_socket_rx_queues(impl, inf->socket_id);
  uint64_t l3_size = mt_l3_size(inf->socket_id);
  uint16_t nb_rx_desc = dev_rx_desc_by_l3(l3_size, nb_rx_q, elem_size);

  info("%s(%d), nb_rx_desc %u for l3 %" PRIu64
       " over %u rx queues of socket %d, mbuf %u, a user nb_rx_desc overrides it\n",
       __func__, inf->port, nb_rx_desc, l3_size, nb_rx_q, inf->socket_id, elem_size);
  return nb_rx_desc;
}

static int dev_config_port(struct mt_interface* inf) {
  struct mtl_main_impl* impl = inf->parent;
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  inf->tx_deep = dev_tx_deep(inf);
  inf->rx_l3_fit = dev_rx_l3_fit(inf);
  inf->rx_l3_desc = inf->rx_l3_fit ? dev_rx_l3_desc(inf) : 0;
  uint16_t nb_rx_desc = MT_DEV_RX_DESC;
  uint16_t nb_tx_desc = inf->tx_deep ? MT_DEV_TX_DESC_DEEP : MT_DEV_TX_DESC;
  int ret;
  struct mtl_init_params* p = mt_get_user_params(impl);
  uint16_t nb_rx_q = inf->nb_rx_q, nb_tx_q = inf->nb_tx_q;
  struct rte_eth_conf port_conf = dev_port_conf;

  if (inf->drv_info.flags & MT_DRV_F_NOT_DPDK_PMD) {
    inf->nb_tx_desc = nb_tx_desc;
    inf->nb_rx_desc = nb_rx_desc;
    inf->status |= MT_IF_STAT_PORT_CONFIGURED;
    info("%s(%d), not dpdk based tx_q(%d with %d desc) rx_q (%d with %d desc)\n",
         __func__, port, nb_tx_q, nb_tx_desc, nb_rx_q, nb_rx_desc);
    return 0;
  }

  if (inf->feature & MT_IF_FEATURE_TX_MULTI_SEGS) {
#if RTE_VERSION >= RTE_VERSION_NUM(22, 3, 0, 0)
    port_conf.txmode.offloads |= RTE_ETH_TX_OFFLOAD_MULTI_SEGS;
#else
    port_conf.txmode.offloads |= DEV_TX_OFFLOAD_MULTI_SEGS;
#endif
  }

  if (inf->feature & MT_IF_FEATURE_TX_OFFLOAD_IPV4_CKSUM) {
#if RTE_VERSION >= RTE_VERSION_NUM(22, 3, 0, 0)
    port_conf.txmode.offloads |= RTE_ETH_TX_OFFLOAD_IPV4_CKSUM;
#else
    port_conf.txmode.offloads |= DEV_TX_OFFLOAD_IPV4_CKSUM;
#endif
  }

  if (inf->feature &
      (MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP | MT_IF_FEATURE_PTP_RX_TIMESTAMP)) {
#if RTE_VERSION >= RTE_VERSION_NUM(22, 3, 0, 0)
    port_conf.rxmode.offloads |= RTE_ETH_RX_OFFLOAD_TIMESTAMP;
#else
    port_conf.rxmode.offloads |= DEV_RX_OFFLOAD_TIMESTAMP;
#endif
  }

#if RTE_VERSION >= RTE_VERSION_NUM(23, 3, 0, 0)
  if (inf->feature & MT_IF_FEATURE_TX_OFFLOAD_SEND_ON_TIMESTAMP) {
    port_conf.txmode.offloads |= RTE_ETH_TX_OFFLOAD_SEND_ON_TIMESTAMP;
  }
#endif

  dbg("%s(%d), rss mode %d\n", __func__, port, inf->rss_mode);
  if (mt_has_srss(impl, port)) {
    struct rte_eth_rss_conf* rss_conf;
    rss_conf = &port_conf.rx_adv_conf.rss_conf;

    rss_conf->rss_key = NULL;
    if (inf->rss_mode == MTL_RSS_MODE_L3) {
      rss_conf->rss_hf = RTE_ETH_RSS_IPV4;
    } else if (inf->rss_mode == MTL_RSS_MODE_L3_L4) {
      rss_conf->rss_hf = RTE_ETH_RSS_NONFRAG_IPV4_UDP;
    } else {
      err("%s(%d), not support rss_mode %d\n", __func__, port, inf->rss_mode);
      return -EIO;
    }
    if (rss_conf->rss_hf != (inf->dev_info.flow_type_rss_offloads & rss_conf->rss_hf)) {
      err("%s(%d), not support rss offload %" PRIx64 ", mode %d\n", __func__, port,
          rss_conf->rss_hf, inf->rss_mode);
      return -EIO;
    }
    port_conf.rxmode.mq_mode = RTE_ETH_MQ_RX_RSS;
  }

  ret = rte_eth_dev_configure(port_id, nb_rx_q, nb_tx_q, &port_conf);
  if (ret < 0) {
    err("%s(%d), rte_eth_dev_configure fail %d\n", __func__, port, ret);
    return ret;
  }

  if (mt_has_virtio_user(impl, port)) {
    port_conf = dev_port_conf;
    ret = rte_eth_dev_configure(inf->virtio_port_id, 1, 1, &port_conf);
    if (ret < 0) {
      err("%s(%d), rte_eth_dev_configure virtio port fail %d\n", __func__, port, ret);
      return ret;
    }
  }

  /* apply if user has rx_tx_desc config */
  if (p->nb_tx_desc) nb_tx_desc = p->nb_tx_desc;
  nb_rx_desc = p->nb_rx_desc ? p->nb_rx_desc : dev_rx_desc_default(inf);

  ret = rte_eth_dev_adjust_nb_rx_tx_desc(port_id, &nb_rx_desc, &nb_tx_desc);
  if (ret < 0) {
    err("%s(%d), rte_eth_dev_adjust_nb_rx_tx_desc fail %d\n", __func__, port, ret);
    return ret;
  }
  /* iavf vector RX flags every mbuf timestamp-valid without checking TS_VALID, and a
   * power-of-2 ring selects vector RX. Workaround only for HW RX timestamps (-32 at
   * nb_max), remove when fixed upstream; see KB §7 iavf HW RX timestamp workaround. */
  if ((inf->feature & MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP) &&
      inf->drv_info.drv_type == MT_DRV_IAVF && rte_is_power_of_2(nb_rx_desc)) {
    uint16_t adjusted = nb_rx_desc + 32 > inf->dev_info.rx_desc_lim.nb_max
                            ? nb_rx_desc - 32
                            : nb_rx_desc + 32;
    info("%s(%d), nb_rx_desc %u -> %u, iavf vector rx corrupts hw rx timestamps\n",
         __func__, port, nb_rx_desc, adjusted);
    nb_rx_desc = adjusted;
  }
  inf->nb_tx_desc = nb_tx_desc;
  inf->nb_rx_desc = nb_rx_desc;

  /* enable PTYPE for packet classification by NIC */
  uint32_t ptypes[16];
  uint32_t set_ptypes[16];
  uint32_t ptype_mask = RTE_PTYPE_L2_ETHER_TIMESYNC | RTE_PTYPE_L2_ETHER_ARP |
                        RTE_PTYPE_L2_ETHER_VLAN | RTE_PTYPE_L2_ETHER_QINQ |
                        RTE_PTYPE_L4_ICMP | RTE_PTYPE_L3_IPV4 | RTE_PTYPE_L4_UDP |
                        RTE_PTYPE_L4_FRAG;
  int num_ptypes =
      rte_eth_dev_get_supported_ptypes(port_id, ptype_mask, ptypes, RTE_DIM(ptypes));
  for (int i = 0; i < num_ptypes; i++) {
    set_ptypes[i] = ptypes[i];
  }
  if (num_ptypes >= 5) {
    ret = rte_eth_dev_set_ptypes(port_id, ptype_mask, set_ptypes, num_ptypes);
    if (ret < 0) {
      err("%s(%d), rte_eth_dev_set_ptypes fail %d\n", __func__, port, ret);
      return ret;
    }
  } else {
    warn("%s(%d), failed to setup all ptype, only %d supported\n", __func__, port,
         num_ptypes);
  }

  inf->status |= MT_IF_STAT_PORT_CONFIGURED;
  info("%s(%d), tx_q(%d with %d desc) rx_q (%d with %d desc)\n", __func__, port, nb_tx_q,
       nb_tx_desc, nb_rx_q, nb_rx_desc);
  return 0;
}

#if !MT_DEV_SIMULATE_MALICIOUS_PKT
static bool dev_pkt_valid(struct mt_interface* inf, uint16_t queue,
                          struct rte_mbuf* pkt) {
  uint32_t pkt_len = pkt->pkt_len;
  enum mtl_port port = inf->port;

  if ((pkt_len <= 16) || (pkt_len > MTL_MTU_MAX_BYTES)) {
    err("%s(%d:%u), invalid pkt_len %u at %p\n", __func__, port, queue, pkt_len, pkt);
    return false;
  }
  if (pkt->nb_segs > 2) {
    err("%s(%d:%u), invalid nb_segs %u at %p\n", __func__, port, queue, pkt->nb_segs,
        pkt);
    return false;
  }

  return true;
}
#endif

static uint16_t dev_tx_pkt_check(uint16_t port, uint16_t queue, struct rte_mbuf** pkts,
                                 uint16_t nb_pkts, void* priv) {
  struct mt_interface* inf = priv;
  MTL_MAY_UNUSED(port);
  MTL_MAY_UNUSED(nb_pkts);

#if MT_DEV_SIMULATE_MALICIOUS_PKT /* for recovery test */
  if (port == 0 && queue > 0 && nb_pkts) {
    if (!inf->simulate_malicious_pkt_tsc)
      inf->simulate_malicious_pkt_tsc = mt_get_tsc(inf->parent);

    uint64_t cur_tsc = mt_get_tsc(inf->parent);
    uint64_t diff = cur_tsc - inf->simulate_malicious_pkt_tsc;
    if (diff > ((uint64_t)NS_PER_S * 30)) {
      pkts[0]->nb_segs = 100;
      err("%s(%d), trigger error pkt on queue %u\n", __func__, port, queue);
      inf->simulate_malicious_pkt_tsc = cur_tsc;
    }
  }
#else
  for (uint16_t i = 0; i < nb_pkts; i++) {
    if (!dev_pkt_valid(inf, queue, pkts[i])) {
      /* should never happen, replace with dummy pkt */
      rte_pktmbuf_free(pkts[i]);
      if (inf->tx_deep) rte_mbuf_refcnt_update(inf->pad, 1);
      pkts[i] = inf->pad;
    }
  }
#endif

  return nb_pkts;
}

static bool dev_igc_timesync_required(const struct mt_interface* inf) {
  struct mtl_main_impl* impl = inf->parent;

  return (inf->drv_info.drv_type == MT_DRV_IGC) &&
         (mt_user_ptp_service(impl) || mt_user_hw_timestamp(impl));
}

/* the PF timesync of mt_dev_create(); IGC has its own path in dev_start_eth_port() */
static bool dev_timesync_wanted(const struct mt_interface* inf) {
  struct mtl_main_impl* impl = inf->parent;

  return (mt_user_ptp_service(impl) || mt_user_hw_timestamp(impl)) &&
         inf->drv_info.port_type == MT_PORT_PF && !dev_igc_timesync_required(inf);
}

/*
 * ice: enable timesync before rte_eth_dev_start(). ice_timesync_enable()
 * rejects a post-start call unless RTE_ETH_RX_OFFLOAD_TIMESTAMP is configured,
 * and ice_dev_start() checks ad->ptp_ena to enable RX descriptor timestamps
 * and select the scalar RX path. Other PFs enable after start, as DPDK
 * ptpclient does (ixgbe and igb reset the MAC on start, clearing timesync).
 */
static bool dev_timesync_before_start(const struct mt_interface* inf) {
  return inf->drv_info.drv_type == MT_DRV_ICE;
}

static uint32_t dev_rx_timestamp_feature(const struct mt_interface* inf) {
  struct mtl_main_impl* impl = inf->parent;
#if RTE_VERSION >= RTE_VERSION_NUM(22, 3, 0, 0)
  bool capa = inf->dev_info.rx_offload_capa & RTE_ETH_RX_OFFLOAD_TIMESTAMP;
#else
  bool capa = inf->dev_info.rx_offload_capa & DEV_RX_OFFLOAD_TIMESTAMP;
#endif

  if (!capa) return 0;
  if (mt_user_hw_timestamp(impl)) return MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP;
  /* ice latches the timesync RX stamp of an L2 PTP packet only, never of an L4 one */
  if (mt_user_ptp_service(impl) && inf->port == MTL_PORT_P &&
      inf->drv_info.drv_type == MT_DRV_ICE)
    return MT_IF_FEATURE_PTP_RX_TIMESTAMP;
  return 0;
}

static int dev_if_init_rx_timestamp(struct mt_interface* inf) {
  struct mtl_main_impl* impl = inf->parent;
  uint32_t rx_timestamp = dev_rx_timestamp_feature(inf);
  int ret;

  if (!rx_timestamp) return 0;
  if (!impl->dynfield_offset) {
    ret = rte_mbuf_dyn_rx_timestamp_register(&impl->dynfield_offset,
                                             &impl->dyn_rx_timestamp_flag);
    if (ret < 0 && rx_timestamp == MT_IF_FEATURE_PTP_RX_TIMESTAMP) {
      warn("%s(%d), rte_mbuf_dyn_rx_timestamp_register fail %d, ptp t2 from the api\n",
           __func__, inf->port, ret);
      return 0;
    }
    if (ret < 0) {
      err("%s, rte_mbuf_dyn_rx_timestamp_register fail\n", __func__);
      return ret;
    }
    info("%s, rte_mbuf_dyn_rx_timestamp_register: mbuf dynfield offset: %d\n", __func__,
         impl->dynfield_offset);
  }
  inf->feature |= rx_timestamp;
  return 0;
}

static void dev_enable_timesync(struct mt_interface* inf) {
  if (dev_start_timesync(inf) >= 0) inf->feature |= MT_IF_FEATURE_TIMESYNC;
}

static void dev_set_user_mac(struct mt_interface* inf) {
  struct rte_ether_addr mac;
  enum mtl_port port = inf->port;
  struct mtl_init_params* p = mt_get_user_params(inf->parent);

  /* af_packet and af_xdp would set the MAC of the host netdev, which keeps it */
  if (!mt_pmd_is_dpdk_user(inf->parent, port)) return;
  memcpy(mac.addr_bytes, p->port_params[port].mac_addr, RTE_ETHER_ADDR_LEN);
  if (rte_is_zero_ether_addr(&mac)) return;
  int ret = rte_eth_dev_default_mac_addr_set(inf->port_id, &mac);
  if (ret < 0 && inf->virtio_port_active)
    warn("%s(%d), set mac " RTE_ETHER_ADDR_PRT_FMT
         " fail %d, the port keeps its mac but the virtio_user netdev has this one: the "
         "nic drops the kernel traffic to it, unless MTL_FLAG_NIC_RX_PROMISCUOUS\n",
         __func__, port, RTE_ETHER_ADDR_BYTES(&mac), ret);
  else if (ret < 0)
    warn("%s(%d), set mac " RTE_ETHER_ADDR_PRT_FMT " fail %d, the port keeps its mac\n",
         __func__, port, RTE_ETHER_ADDR_BYTES(&mac), ret);
  else
    info("%s(%d), mac " RTE_ETHER_ADDR_PRT_FMT "\n", __func__, port,
         RTE_ETHER_ADDR_BYTES(&mac));
}

static int dev_start_eth_port(struct mt_interface* inf) {
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  bool igc_timesync = dev_igc_timesync_required(inf);
  int ret;

  if (igc_timesync) {
    /* IGC sizes RX timestamp prefixes from queues configured before port start. */
    ret = rte_eth_timesync_enable(port_id);
    if (ret < 0) {
      err("%s(%d), rte_eth_timesync_enable fail %d\n", __func__, port, ret);
      return ret;
    }
  }

  ret = rte_eth_dev_start(port_id);
  if (ret < 0) {
    err("%s(%d), rte_eth_dev_start fail %d\n", __func__, port, ret);
    return ret;
  }

  inf->status |= MT_IF_STAT_PORT_STARTED;

  dev_set_user_mac(inf);

  if (igc_timesync) {
    /* IGC port start clears timesync registers, so enable and validate them again. */
    ret = dev_start_timesync(inf);
    if (ret < 0) {
      err("%s(%d), dev_start_timesync fail %d\n", __func__, port, ret);
      return ret;
    }
    inf->feature |= MT_IF_FEATURE_TIMESYNC;
  }

  return 0;
}

/* A non NULL payload_pool sets the queue up for hdr split, the payload in its own mbuf */
static int dev_rx_queue_setup(struct mt_interface* inf, uint16_t q,
                              struct rte_mempool* payload_pool) {
  struct mtl_main_impl* impl = inf->parent;
  enum mtl_port port = inf->port;
  uint16_t nb_rx_desc = mt_if_nb_rx_desc(impl, port);
  struct rte_eth_rxconf rx_conf = inf->dev_info.default_rxconf;
  struct rte_mempool* mbuf_pool = inf->rx_queues[q].mbuf_pool
                                      ? inf->rx_queues[q].mbuf_pool
                                      : mt_sys_rx_mempool(impl, port);
  int ret;

  if (!mbuf_pool) {
    err("%s(%d), no mbuf_pool for queue %d\n", __func__, port, q);
    return -ENOMEM;
  }

  rx_conf.offloads = 0;
  rx_conf.rx_nseg = 0;
  rx_conf.rx_seg = NULL;
  if (!payload_pool) {
    ret = rte_eth_rx_queue_setup(inf->port_id, q, nb_rx_desc, inf->socket_id, &rx_conf,
                                 mbuf_pool);
  } else {
    union rte_eth_rxseg rx_usegs[2] = {};

    if (mt_get_user_params(inf->parent)->hdr_split_mode == MTL_HDR_SPLIT_ST2110)
      rx_usegs[0].split.length = MT_HDR_SPLIT_ST2110_LEN;
    else
      rx_usegs[0].split.proto_hdr =
          RTE_PTYPE_L2_ETHER | RTE_PTYPE_L3_IPV4_EXT_UNKNOWN | RTE_PTYPE_L4_UDP;
    rx_usegs[0].split.mp = mbuf_pool;
    rx_usegs[1].split.mp = payload_pool;
    rx_conf.offloads = RTE_ETH_RX_OFFLOAD_BUFFER_SPLIT;
    rx_conf.rx_nseg = 2;
    rx_conf.rx_seg = rx_usegs;
    ret = rte_eth_rx_queue_setup(inf->port_id, q, nb_rx_desc, inf->socket_id, &rx_conf,
                                 NULL);
  }
  if (ret < 0)
    err("%s(%d), rte_eth_rx_queue_setup fail %d for queue %d\n", __func__, port, ret, q);
  return ret;
}

static int dev_start_port(struct mt_interface* inf) {
  int ret;
  struct mtl_main_impl* impl = inf->parent;
  uint16_t port_id = inf->port_id;
  enum mtl_port port = inf->port;
  int socket_id = inf->socket_id;
  uint16_t nb_rx_q = inf->nb_rx_q, nb_tx_q = inf->nb_tx_q;
  uint16_t nb_tx_desc = mt_if_nb_tx_desc(impl, port);
  struct rte_eth_txconf tx_port_conf;

  if (inf->drv_info.flags & MT_DRV_F_NOT_DPDK_PMD) {
    inf->status |= MT_IF_STAT_PORT_STARTED;
    info("%s(%d), not dpdk based\n", __func__, port);
    return 0;
  }

  for (uint16_t q = 0; q < nb_rx_q; q++) {
    struct rte_mempool* payload_pool =
        mt_if_has_hdr_split(impl, port) ? mt_if_hdr_split_pool(inf, q) : NULL;
    ret = dev_rx_queue_setup(inf, q, payload_pool);
    if (ret < 0) return ret;
  }

  /* iavf/ice scalar xmit (MULTI_SEGS) frees a done rs batch per burst, empty ones too,
   * while fewer than tx_free_thresh are free: here while 2 batches are in use */
  uint16_t tx_rs_thresh = inf->dev_info.default_txconf.tx_rs_thresh;
  bool tx_reclaim = inf->tx_deep && tx_rs_thresh && nb_tx_desc >= 3 * tx_rs_thresh;
  inf->tx_reclaim_rs_thresh = tx_reclaim ? tx_rs_thresh : 0;
  for (uint16_t q = 0; q < nb_tx_q; q++) {
    tx_port_conf = inf->dev_info.default_txconf;
    if (tx_reclaim) tx_port_conf.tx_free_thresh = nb_tx_desc - 2 * tx_rs_thresh;
#if RTE_VERSION >= RTE_VERSION_NUM(23, 3, 0, 0)
    if (inf->feature & MT_IF_FEATURE_TX_OFFLOAD_SEND_ON_TIMESTAMP) {
      tx_port_conf.offloads |= RTE_ETH_TX_OFFLOAD_SEND_ON_TIMESTAMP;
    }
#endif
    ret = rte_eth_tx_queue_setup(port_id, q, nb_tx_desc, socket_id, &tx_port_conf);
    if (ret < 0) {
      err("%s(%d), rte_eth_tx_queue_setup fail %d for queue %d\n", __func__, port, ret,
          q);
      return ret;
    }
  }
  if (mt_get_user_params(impl)->flags & MTL_FLAG_TX_NO_BURST_CHK) {
    info("%s(%d), no tx burst check\n", __func__, port);
  } else {
    for (uint16_t q = 0; q < nb_tx_q; q++)
      rte_eth_add_tx_callback(port_id, q, dev_tx_pkt_check, inf);
  }

  ret = dev_start_eth_port(inf);
  if (ret < 0) return ret;

  if (mt_has_virtio_user(impl, port)) {
    struct rte_mempool* mbuf_pool = inf->rx_queues[0].mbuf_pool
                                        ? inf->rx_queues[0].mbuf_pool
                                        : mt_sys_rx_mempool(impl, port);
    ret = rte_eth_rx_queue_setup(inf->virtio_port_id, 0, 0, socket_id, NULL, mbuf_pool);
    if (ret < 0) {
      err("%s(%d), rte_eth_rx_queue_setup fail %d for virtio port\n", __func__, port,
          ret);
      return ret;
    }
    ret = rte_eth_tx_queue_setup(inf->virtio_port_id, 0, 0, socket_id, NULL);
    if (ret < 0) {
      err("%s(%d), rte_eth_tx_queue_setup fail %d for virtio port\n", __func__, port,
          ret);
      return ret;
    }
    ret = rte_eth_dev_start(inf->virtio_port_id);
    if (ret < 0) {
      err("%s(%d), rte_eth_dev_start virtio port fail %d\n", __func__, port, ret);
      return ret;
    }
  }

  if (mt_has_srss(impl, port)) {
    ret = dev_config_rss_reta(inf);
    if (ret < 0) {
      err("%s(%d), rss reta config fail %d\n", __func__, port, ret);
      return ret;
    }
  }

  if (mt_get_user_params(impl)->flags & MTL_FLAG_NIC_RX_PROMISCUOUS) {
    /* Enable RX in promiscuous mode if it's required. */
    warn("%s(%d), enable promiscuous\n", __func__, port);
    rte_eth_promiscuous_enable(port_id);
  }
  rte_eth_stats_reset(port_id); /* reset stats */

  info("%s(%d), rx_defer %d tx_reclaim_rs_thresh %u\n", __func__, port,
       (inf->feature & MT_IF_FEATURE_RUNTIME_RX_QUEUE) ? 1 : 0,
       inf->tx_reclaim_rs_thresh);
  return 0;
}

/*
 * The slots sit at base iova + offset, so hdr split needs IOVA as VA. The pool refuses a
 * slot still in use, which only the ice bulk alloc Rx path takes back cleanly; ice picks
 * it when rx_free_thresh and nb_rx_desc meet its preconditions.
 */
static int dev_hdr_split_check(struct mtl_main_impl* impl, struct mt_interface* inf) {
  enum mtl_port port = inf->port;
  uint16_t nb_rx_desc = inf->nb_rx_desc;
  uint16_t thresh = inf->dev_info.default_rxconf.rx_free_thresh;
  uint32_t slots = mt_get_user_params(impl)->hdr_split_slots;
  uint32_t in_use_max = mt_hdr_split_in_use_max(nb_rx_desc, thresh);
  const char* cause = NULL;

  if (inf->hdr_split_rx_queues_end <= inf->system_rx_queues_end) return 0;

  if (slots && (slots < in_use_max)) {
    err("%s(%d), hdr_split_slots %u must be at least %u\n", __func__, port, slots,
        in_use_max);
    return -EINVAL;
  }
  if (impl->iova_mode != RTE_IOVA_VA)
    cause = "IOVA is not VA";
  else if ((thresh < MT_HDR_SPLIT_RX_STAGE) || (thresh >= nb_rx_desc) ||
           (nb_rx_desc % thresh))
    cause = "rx_free_thresh and nb_rx_desc miss the bulk alloc Rx path";
  if (!cause) return 0;

  err("%s(%d), no hdr split queues as %s, nb_rx_desc %u rx_free_thresh %u\n", __func__,
      port, cause, nb_rx_desc, thresh);
  inf->feature &= ~MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
  inf->hdr_split_rx_queues_end = inf->system_rx_queues_end;
  return 0;
}

/* ice takes its scattered Rx path, which has no buffer split, when a frame of the MTU
 * exceeds the buffer of the header pool */
static bool dev_hdr_split_nic_buf_ok(struct mt_interface* inf, struct rte_mempool* pool) {
  uint32_t buf_len =
      RTE_ALIGN_FLOOR(rte_pktmbuf_data_room_size(pool) - RTE_PKTMBUF_HEADROOM, 128);
  uint16_t mtu = RTE_ETHER_MTU;

  rte_eth_dev_get_mtu(inf->port_id, &mtu);
  if (buf_len >= (uint32_t)mtu + MT_HDR_SPLIT_ETH_OVERHEAD) return true;

  err("%s(%d), no hdr split queues as the rx buffer %u is below mtu %u + %u\n", __func__,
      inf->port, buf_len, mtu, MT_HDR_SPLIT_ETH_OVERHEAD);
  inf->feature &= ~MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
  inf->hdr_split_rx_queues_end = inf->system_rx_queues_end;
  return false;
}

static int dev_if_uinit_rx_queues(struct mt_interface* inf) {
  enum mtl_port port = inf->port;
  struct mt_rx_queue* rx_queue;

  if (!inf->rx_queues) return 0;

  for (uint16_t q = 0; q < inf->nb_rx_q; q++) {
    rx_queue = &inf->rx_queues[q];

    if (rx_queue->active) {
      warn("%s(%d), rx queue %d still active\n", __func__, port, q);
    }
    if (rx_queue->flow_rsp) {
      warn("%s(%d), flow %d still active\n", __func__, port, q);
      mt_rx_flow_free(inf->parent, port, rx_queue->flow_rsp);
      rx_queue->flow_rsp = NULL;
    }
    if (rx_queue->mbuf_pool) {
      mt_mempool_free(rx_queue->mbuf_pool);
      rx_queue->mbuf_pool = NULL;
    }
    if (rx_queue->hdr_split) {
      mt_hdr_split_pool_free(rx_queue->hdr_split);
      rx_queue->hdr_split = NULL;
      rx_queue->mbuf_payload_pool = NULL;
    }
  }

  mt_rte_free(inf->rx_queues);
  inf->rx_queues = NULL;

  return 0;
}

static unsigned int dev_tx_sys_pool_elements(struct mtl_main_impl* impl,
                                             struct mt_interface* inf) {
  unsigned int elements = inf->nb_tx_desc + 1024;

  if (mt_user_tx_mono_pool(impl)) {
    /* append as tx queues, double as tx ring */
    elements += inf->nb_tx_q * inf->nb_tx_desc * 2;
    /* a deep port's queues free into the cache of each scheduler on an EAL lcore */
    if (inf->tx_deep)
      elements +=
          RTE_MIN((unsigned int)MT_MAX_SCH_NUM, rte_lcore_count()) * MT_MBUF_CACHE_SLACK;
  }
  return elements;
}

static int dev_if_init_rx_queues(struct mtl_main_impl* impl, struct mt_interface* inf) {
  if (!inf->nb_rx_q) return 0;

  struct mt_rx_queue* rx_queues =
      mt_rte_zmalloc_socket(sizeof(*rx_queues) * inf->nb_rx_q, inf->socket_id);
  if (!rx_queues) {
    err("%s(%d), rx_queues zmalloc fail, queues %u\n", __func__, inf->port, inf->nb_rx_q);
    return -ENOMEM;
  }

  for (uint16_t q = 0; q < inf->nb_rx_q; q++) {
    rx_queues[q].queue_id = q;
    rx_queues[q].port = inf->port;
    rx_queues[q].port_id = inf->port_id;
  }
  inf->rx_queues = rx_queues; /* dev_if_uinit_rx_queues() frees it when a pool fails */

  /* with MTL_FLAG_RX_MONO_POOL every queue takes the port's rx_mbuf_pool */
  if (!mt_user_rx_mono_pool(impl)) {
    for (uint16_t q = 0; q < inf->nb_rx_q; q++) {
      /* Create mempool to hold the rx queue mbufs. */
      unsigned int mbuf_elements = inf->nb_rx_desc + 1024;
      char pool_name[ST_MAX_NAME_LEN];
      snprintf(pool_name, ST_MAX_NAME_LEN, "%sP%dQ%d_MBUF", MT_RX_MEMPOOL_PREFIX,
               inf->port, q);
      struct rte_mempool* mbuf_pool = NULL;

      if (inf->drv_info.flags & MT_DRV_F_RX_POOL_COMMON) {
        /* no priv for af_xdp/af_packet */
        mbuf_pool = mt_mempool_create(impl, inf->port, pool_name, mbuf_elements,
                                      MT_MBUF_CACHE_SIZE, 0, 2048);
      } else {
        if (q < inf->system_rx_queues_end)
          mbuf_pool = mt_mempool_create_common(impl, inf->port, pool_name, mbuf_elements);
        else {
          mbuf_pool = mt_mempool_create(
              impl, inf->port, pool_name, mbuf_elements, MT_MBUF_CACHE_SIZE,
              sizeof(struct mt_muf_priv_data), dev_rx_data_room(impl, inf));
        }
      }
      if (!mbuf_pool) {
        dev_if_uinit_rx_queues(inf);
        return -ENOMEM;
      }
      rx_queues[q].mbuf_pool = mbuf_pool;
      rx_queues[q].mbuf_elements = mbuf_elements;

      /* hdr split payload mbuf */
      if ((q >= inf->system_rx_queues_end) && (q < inf->hdr_split_rx_queues_end) &&
          dev_hdr_split_nic_buf_ok(inf, mbuf_pool)) {
        uint32_t slots = mt_get_user_params(impl)->hdr_split_slots;
        /* DMA targets of the unbound mbufs, as large as a header pool buffer; no packet
         * reaches the queue before a session binds, so they share the buffers */
        uint32_t nb_scratch = mt_hdr_split_in_use_max(
            inf->nb_rx_desc, inf->dev_info.default_rxconf.rx_free_thresh);
        snprintf(pool_name, ST_MAX_NAME_LEN, "%sP%dQ%d_HS_%d", MT_RX_MEMPOOL_PREFIX,
                 inf->port, q, impl->mempool_idx++);
        struct mt_hdr_split_pool* hp = mt_hdr_split_pool_create(
            pool_name, slots ? slots : MT_HDR_SPLIT_SLOTS_DEFAULT, nb_scratch,
            rte_pktmbuf_data_room_size(mbuf_pool), inf->socket_id);
        if (!hp) {
          dev_if_uinit_rx_queues(inf);
          return -ENOMEM;
        }
        rx_queues[q].hdr_split = hp;
        rx_queues[q].mbuf_payload_pool = hp->mp;
      }
    }
  }

  info("%s(%d), rx_queues %u malloc succ\n", __func__, inf->port, inf->nb_rx_q);
  return 0;
}

static int dev_if_uinit_tx_queues(struct mt_interface* inf) {
  enum mtl_port port = inf->port;
  struct mt_tx_queue* tx_queue;

  if (!inf->tx_queues) return 0;

  mt_pthread_mutex_lock(&inf->tx_queues_mutex);
  for (uint16_t q = 0; q < inf->nb_tx_q; q++) {
    tx_queue = &inf->tx_queues[q];
    if (tx_queue->active) {
      warn("%s(%d), tx_queue %d still active\n", __func__, port, q);
    }
  }
  mt_pthread_mutex_unlock(&inf->tx_queues_mutex);

  mt_rte_free(inf->tx_queues);
  inf->tx_queues = NULL;

  return 0;
}

static int dev_if_init_tx_queues(struct mt_interface* inf) {
  if (!inf->nb_tx_q) return 0;

  struct mt_tx_queue* tx_queues =
      mt_rte_zmalloc_socket(sizeof(*tx_queues) * inf->nb_tx_q, inf->socket_id);
  if (!tx_queues) {
    err("%s(%d), tx_queues %u malloc alloc\n", __func__, inf->port, inf->nb_tx_q);
    return -ENOMEM;
  }

  for (uint16_t q = 0; q < inf->nb_tx_q; q++) {
    tx_queues[q].port = inf->port;
    tx_queues[q].port_id = inf->port_id;
    tx_queues[q].queue_id = q;
    tx_queues[q].rl_shapers_mapping = -1;
  }
  inf->tx_queues = tx_queues;

  info("%s(%d), tx_queues %u malloc succ\n", __func__, inf->port, inf->nb_tx_q);
  return 0;
}

static enum st21_tx_pacing_way dev_if_pacing_way(struct mtl_main_impl* impl,
                                                 enum mtl_port port) {
  struct mtl_init_params* p = mt_get_user_params(impl);

  if (p->pacing != ST21_TX_PACING_WAY_TSN || p->tx_queues_cnt[port] ||
      p->tx_sessions_cnt_max)
    return p->pacing;
  info("%s(%d), use tsc as no tx queue requested\n", __func__, port);
  return ST21_TX_PACING_WAY_TSC;
}

/* detect pacing */
/* deletes the nodes a failed rl init left; the driver may have cleared them already */
static void dev_rl_drop_hierarchy(struct mt_interface* inf) {
  uint16_t port_id = inf->port_id;
  struct rte_tm_error error;

  for (uint16_t q = 0; q < inf->nb_tx_q; q++) {
    rte_tm_node_delete(port_id, q, &error);
    inf->tx_queues[q].rl_node = false;
    inf->tx_queues[q].rl_shapers_mapping = -1;
    inf->tx_queues[q].bps = 0;
  }
  while (inf->tx_rl_nonleaf_nodes)
    rte_tm_node_delete(port_id, ST_ROOT_NODE_ID + --inf->tx_rl_nonleaf_nodes, &error);
  inf->tx_rl_root_active = false;
}

static int dev_if_select_pacing(struct mt_interface* inf) {
  enum mtl_port port = inf->port;
  int ret;
  bool auto_detect = false;

  if (mt_user_shared_txq(inf->parent, inf->port)) {
    /* every session sends on a shared queue, which only tsc paces */
    if (inf->tx_pacing_way != ST21_TX_PACING_WAY_AUTO &&
        inf->tx_pacing_way != ST21_TX_PACING_WAY_TSC) {
      err("%s(%d), %s pacing asked, but shared tx queue paces tsc only\n", __func__, port,
          st_tx_pacing_way_name(inf->tx_pacing_way));
      return -EINVAL;
    }
    info("%s(%d), use tsc as shared tx queue\n", __func__, port);
    inf->tx_pacing_way = ST21_TX_PACING_WAY_TSC;
    return 0;
  }

  /* pacing select for auto */
  if (ST21_TX_PACING_WAY_AUTO == inf->tx_pacing_way) {
    auto_detect = true;
    if (inf->drv_info.rl_type == MT_RL_TYPE_TM) {
      info("%s(%d), try rl as drv support TM\n", __func__, port);
      inf->tx_pacing_way = ST21_TX_PACING_WAY_RL;
    } else {
      info("%s(%d), use tsc as default\n", __func__, port);
      inf->tx_pacing_way = ST21_TX_PACING_WAY_TSC;
      return 0;
    }
  }

  if (ST21_TX_PACING_WAY_RL == inf->tx_pacing_way) {
    if (inf->drv_info.rl_type == MT_RL_TYPE_NONE) {
      err("%s(%d), this port not support rl\n", __func__, port);
      return -EINVAL;
    }
    if (inf->drv_info.rl_type == MT_RL_TYPE_XDP_QUEUE_SYSFS) {
      /* detect done in the xdp pacing init already */
      return 0;
    }
    uint32_t pf_tx_q_max =
        inf->drv_info.drv_type == MT_DRV_ICE ? dev_rl_pf_tx_q_max(inf) : 0;
    if (pf_tx_q_max && inf->nb_tx_q > pf_tx_q_max) {
      if (auto_detect) {
        warn(
            "%s(%d), use tsc as rl on an ice pf takes at most %u tx queues, not %u "
            "(the system queue included)\n",
            __func__, port, pf_tx_q_max, inf->nb_tx_q);
        inf->tx_pacing_way = ST21_TX_PACING_WAY_TSC;
        return 0;
      }
      err("%s(%d), rl on an ice pf takes at most %u tx queues, not %u (the system queue "
          "included)\n",
          __func__, port, pf_tx_q_max, inf->nb_tx_q);
      return -ENOTSUP;
    }
    ret = dev_rl_init_nonleaf_nodes(inf);
    if (ret < 0) {
      /* Same fallback as a failing queue rate limit below: rl was this port's
       * own choice, not the user's, and a driver that will not build the tm
       * hierarchy has no rl to offer -- so tsc, with a line saying what was
       * given up, rather than refusing to initialize at all.
       */
      if (auto_detect) {
        warn("%s(%d), fallback to tsc as rl root init fail %d\n", __func__, port, ret);
        inf->tx_pacing_way = ST21_TX_PACING_WAY_TSC;
        return 0;
      }
      err("%s(%d), root init error %d\n", __func__, port, ret);
      return ret;
    }
    /* one commit of every queue node, a PF commit restarts the port; iavf shapes each */
    ret = dev_init_ratelimit_all(
        inf, inf->drv_info.drv_type == MT_DRV_IAVF ? ST_DEFAULT_RL_BPS : 0);
    if (ret < 0) { /* fallback to tsc if no rl */
      if (auto_detect) {
        warn("%s(%d), fallback to tsc as rl init fail\n", __func__, port);
        inf->tx_pacing_way = ST21_TX_PACING_WAY_TSC;
        if (inf->drv_info.drv_type != MT_DRV_IAVF) {
          /* a failed ice commit can leave the port stopped */
          if (inf->tx_rl_root_active) dev_rl_drop_hierarchy(inf);
          if (inf->status & MT_IF_STAT_PORT_STARTED) {
            ret = rte_eth_dev_start(inf->port_id);
            if (ret < 0) {
              err("%s(%d), port restart after rl fallback fail %d\n", __func__, port,
                  ret);
              return ret;
            }
          }
        }
      } else {
        err("%s(%d), rl init fail\n", __func__, port);
        return ret;
      }
    }
  } else if (ST21_TX_PACING_WAY_TSN == inf->tx_pacing_way) {
    if (!(inf->feature & MT_IF_FEATURE_TX_OFFLOAD_SEND_ON_TIMESTAMP)) {
      err("%s(%d), this port not support tsn launch time\n", __func__, port);
      return -EINVAL;
    }
    /* tsn launch time is compared against the phc, the packet timestamp must be
     * phc-synced: only the built-in ptp service disciplines the phc when PF is used
     */
    if (mt_user_ptp_tsc_source(inf->parent) || !mt_user_ptp_service(inf->parent)) {
      err("%s(%d), tsn pacing requires ptp synced with phc, enable MTL_FLAG_PTP_ENABLE "
          "(--ptp)\n",
          __func__, port);
      return -EINVAL;
    }
    if (mt_user_ptp_shared_memory(inf->parent)) {
      err("%s(%d), tsn pacing needs the ptp service on the phc, not "
          "MTL_FLAG_PTP_SHARED_MEMORY\n",
          __func__, port);
      return -EINVAL;
    }
    /* a phc the port cannot read leaves ptp on software time, which the nic never sees */
    if (!(inf->feature & MT_IF_FEATURE_TIMESYNC)) {
      err("%s(%d), tsn pacing requires hw timesync, which did not start\n", __func__,
          port);
      return -EINVAL;
    }
  } else if (ST21_TX_PACING_WAY_PTP == inf->tx_pacing_way) {
    /* ptp pacing reads mt_get_ptp_time(), tsc or system time without a ptp source */
    if (mt_user_ptp_tsc_source(inf->parent) ||
        (!mt_user_ptp_service(inf->parent) && !mt_user_ptp_time_fn(inf->parent))) {
      err("%s(%d), ptp pacing needs a ptp time: MTL_FLAG_PTP_ENABLE (--ptp) or "
          "ptp_get_time_fn, and not MTL_FLAG_PTP_SOURCE_TSC\n",
          __func__, port);
      return -EINVAL;
    }
  }

  return 0;
}

/* MTL DPDK patch "net/iavf: reject TM ops without QoS capability", from 26.07.91 */
#if RTE_VERSION >= RTE_VERSION_NUM(26, 7, 91, 0)
#define MT_DEV_HAS_IAVF_TM_QOS_CHECK
#endif

/* the PF replays old VF queue rates on queue enable; a no-shaper commit clears them */
static void dev_if_clear_iavf_queue_rate(struct mt_interface* inf) {
#ifdef MT_DEV_HAS_IAVF_TM_QOS_CHECK
  enum mtl_port port = inf->port;
  struct rte_tm_capabilities cap;
  struct rte_tm_error error;
  int ret;

  if (inf->drv_info.drv_type != MT_DRV_IAVF ||
      inf->tx_pacing_way == ST21_TX_PACING_WAY_RL)
    return;
  if (inf->tx_rl_root_active) dev_rl_drop_hierarchy(inf); /* auto rl init failed */

  memset(&error, 0, sizeof(error));
  /* probe only: -ENOTSUP means the PF gave no QoS offload */
  ret = rte_tm_capabilities_get(inf->port_id, &cap, &error);
  if (ret == -ENOTSUP) {
    info("%s(%d), no tm on this vf, no queue rate to clear\n", __func__, port);
    return;
  }

  ret = dev_rl_init_nonleaf_nodes(inf);
  if (ret >= 0) ret = dev_init_ratelimit_all(inf, 0);
  if (ret < 0)
    warn("%s(%d), queue rate clear fail %d, a stale PF queue rate may cap tx\n", __func__,
         port, ret);
#else
  MTL_MAY_UNUSED(inf);
#endif
}

static int dev_if_init_pacing(struct mt_interface* inf) {
  int ret = dev_if_select_pacing(inf);

  if (ret < 0) return ret;
  dev_if_clear_iavf_queue_rate(inf);
  return 0;
}

static int dev_if_init_virtio_user(struct mt_interface* inf) {
#ifndef WINDOWSENV
  enum mtl_port port = inf->port;
  struct mtl_main_impl* impl = inf->parent;
  uint16_t port_id = inf->port_id;
  int ret;
  char name[IF_NAMESIZE];
  char args[256];
  struct rte_ether_addr addr = {0};

  /* dev_set_user_mac() runs later, at the port start */
  memcpy(addr.addr_bytes, mt_get_user_params(impl)->port_params[port].mac_addr,
         RTE_ETHER_ADDR_LEN);
  if (rte_is_zero_ether_addr(&addr)) rte_eth_macaddr_get(port_id, &addr);

  snprintf(name, sizeof(name), "virtio_user%u",
           (uint8_t)port_id); /* to limit name length, assume port_id < 255 */
  snprintf(
      args, sizeof(args),
      "path=/dev/vhost-net,queues=1,queue_size=%u,iface=%s,mac=" RTE_ETHER_ADDR_PRT_FMT,
      1024, name, RTE_ETHER_ADDR_BYTES(&addr));

  ret = rte_eal_hotplug_add("vdev", name, args);
  if (ret < 0) {
    err("%s(%d), cannot create virtio port\n", __func__, port);
    return ret;
  }

  uint16_t virtio_port_id;
  ret = rte_eth_dev_get_port_by_name(name, &virtio_port_id);
  if (ret < 0) {
    err("%s(%d), cannot get virtio port id\n", __func__, port);
    return ret;
  }
  inf->virtio_port_id = virtio_port_id;

  ret = mt_socket_set_if_ip(name, mt_sip_addr(impl, port), mt_sip_netmask(impl, port));
  if (ret < 0) {
    err("%s(%d), cannot set interface ip\n", __func__, port);
    return ret;
  }

  ret = mt_socket_set_if_up(name);
  if (ret < 0) {
    err("%s(%d), cannot set interface up\n", __func__, port);
    return ret;
  }

  snprintf(impl->kport_info.kernel_if[port], IF_NAMESIZE, "%s", name);

  inf->virtio_port_active = true;

  info("%s(%d), succ, kernel interface %s\n", __func__, port, name);
  return 0;
#else
  MTL_MAY_UNUSED(inf);
  warn("%s, virtio_user not support on Windows, you may need TAP\n", __func__);
  return -ENOTSUP;
#endif
}

static uint64_t ptp_from_real_time(struct mtl_main_impl* impl, enum mtl_port port) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(port);
  return mt_get_real_time();
}

static uint64_t ptp_from_user(struct mtl_main_impl* impl, enum mtl_port port) {
  struct mtl_init_params* p = mt_get_user_params(impl);
  MTL_MAY_UNUSED(port);

  return p->ptp_get_time_fn(p->priv);
}

static uint64_t ptp_from_tsc(struct mtl_main_impl* impl, enum mtl_port port) {
  struct mt_interface* inf = mt_if(impl, port);
  uint64_t tsc = mt_get_tsc(impl);
  return inf->real_time_base + tsc - inf->tsc_time_base;
}

struct mt_tx_queue* mt_dev_get_tx_queue(struct mtl_main_impl* impl, enum mtl_port port,
                                        struct mt_txq_flow* flow) {
  struct mt_interface* inf = mt_if(impl, port);
  uint64_t bytes_per_sec = flow->bytes_per_sec;
  struct mt_tx_queue* tx_queue;
  bool has_kept = false;
  bool drop_kept = false;
  int ret;

  if (mt_user_shared_txq(impl, port)) {
    err("%s(%d), conflict with shared tx queue mode, use tsq api instead\n", __func__,
        port);
    return NULL;
  }

  mt_pthread_mutex_lock(&inf->tx_queues_mutex);
retry:
  for (uint16_t q = 0; q < inf->nb_tx_q; q++) {
    if ((ST21_TX_PACING_WAY_TSN == inf->tx_pacing_way) &&
        (MT_DRV_IGC == inf->drv_info.drv_type)) {
      /*
       * igc corresponding network card i225/i226, implements TSN pacing based on
       * LaunchTime Tx feature. Currently, igc driver enables LaunchTime Tx feature
       * of queue 0 by hard coding static configuration. So, traffic requires
       * LaunchTime based pacing must be transmitted over queue 0.
       */
      if (flow->flags & MT_TXQ_FLOW_F_LAUNCH_TIME) {
        /* If require LaunchTime based pacing, queue 0 is the only choice. */
        if (q != 0) break;
      } else {
        /* If not require LaunchTime based pacing, queue 0 is invisible. */
        if (q == 0) continue;
      }
    }
    tx_queue = &inf->tx_queues[q];
    if (tx_queue->active || tx_queue->fatal_error) continue;

    /* the release keeps the rate on a PMD without the shaper update */
    bool no_rl = !bytes_per_sec || inf->tx_pacing_way != ST21_TX_PACING_WAY_RL;
    if (no_rl && tx_queue->rl_node && tx_queue->bps &&
        inf->drv_info.drv_type != MT_DRV_IAVF) {
      if (drop_kept) {
        ret = dev_tx_queue_set_rl_rate(inf, q, 0);
      } else {
        ret = dev_tx_queue_update_rl_shaper(inf, q, 0);
        /* the commit restarts the port: first try each free queue the rate cannot cap */
        if (ret == -ENOSYS) {
          if (!bytes_per_sec || bytes_per_sec > tx_queue->bps) {
            has_kept = true;
            continue;
          }
          ret = 0;
        }
      }
      if (ret < 0) {
        warn("%s(%d), q %u keeps its rate %d, skip it\n", __func__, port, q, ret);
        continue;
      }
    }

    if (inf->tx_pacing_way == ST21_TX_PACING_WAY_RL && bytes_per_sec) {
      ret = dev_tx_queue_set_rl_rate(inf, q, bytes_per_sec);
      /* a hdr split session runs and the PMD has no live update: only a queue that has
       * the rate already */
      if (ret == -EBUSY) continue;
      if (ret < 0) {
        if (!mt_user_auto_pacing(impl)) {
          err("%s(%d), q %u rl rate fail %d\n", __func__, port, q, ret);
          mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
          return NULL;
        }
        err("%s(%d), fallback to tsc as rl fail\n", __func__, port);
        inf->tx_pacing_way = ST21_TX_PACING_WAY_TSC;
        if (tx_queue->bps && tx_queue->bps < bytes_per_sec) continue;
      }
    } else if (inf->tx_pacing_way == ST21_TX_PACING_WAY_TSN) {
      /* Record stream bps so dev_flush_tx_eager() scales its drain deadline
       * to future launch times instead of line rate. */
      tx_queue->bps = bytes_per_sec;
    }
    tx_queue->active = true;
    mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
    if (inf->tx_pacing_way == ST21_TX_PACING_WAY_RL) {
      float bps_g = (float)tx_queue->bps * 8 / (1000 * 1000 * 1000);
      info("%s(%d), q %d with speed %fg bps\n", __func__, port, q, bps_g);
    } else {
      info("%s(%d), q %d without rl\n", __func__, port, q);
    }
    return tx_queue;
  }
  if (has_kept && !drop_kept) {
    drop_kept = true;
    goto retry;
  }
  mt_pthread_mutex_unlock(&inf->tx_queues_mutex);

  err("%s(%d), fail to find free tx queue\n", __func__, port);
  return NULL;
}

/* ice has no runtime rx queue setup: the pool mbufs move to the session slots, or back
 * to the scratch buffers, while the queue is stopped, as ice returns the ring mbufs at
 * stop and refills from the pool at start */
static int dev_hdr_split_rebind(struct mt_interface* inf, uint16_t q,
                                struct mt_hdr_split_slots* slots) {
  struct mt_hdr_split_pool* hp = inf->rx_queues[q].hdr_split;
  bool restart = !(inf->feature & MT_IF_FEATURE_RUNTIME_RX_QUEUE);
  int ret;

  if (restart) {
    ret = rte_eth_dev_rx_queue_stop(inf->port_id, q);
    if (ret < 0) {
      err("%s(%d), stop rx queue %d fail %d\n", __func__, inf->port, q, ret);
      return ret;
    }
  }
  ret = slots ? mt_hdr_split_bind(hp, slots) : mt_hdr_split_unbind(hp);
  /* a mbuf still in use may point at the session, keep the queue stopped */
  if ((ret < 0) && !slots) return ret;
  if (!restart) return ret;

  int start_ret = rte_eth_dev_rx_queue_start(inf->port_id, q);
  if (start_ret < 0) {
    err("%s(%d), start rx queue %d fail %d\n", __func__, inf->port, q, start_ret);
    if (!ret && slots) {
      /* the session frees its slots after this fail, start the queue unbound */
      ret = mt_hdr_split_unbind(hp);
      if (ret < 0) return ret;
      rte_eth_dev_rx_queue_start(inf->port_id, q);
    }
    if (!ret) ret = start_ret;
  }
  return ret;
}

struct mt_rx_queue* mt_dev_get_rx_queue(struct mtl_main_impl* impl, enum mtl_port port,
                                        struct mt_rxq_flow* flow) {
  struct mt_interface* inf = mt_if(impl, port);
  int ret;
  struct mt_rx_queue* rx_queue;

  if (mt_has_srss(impl, port)) {
    err("%s(%d), conflict with srss mode, use srss api instead\n", __func__, port);
    return NULL;
  }

  if (mt_user_shared_rxq(impl, port)) {
    err("%s(%d), conflict with shared rx queue mode, use rsq api instead\n", __func__,
        port);
    return NULL;
  }

  bool hdr_split = flow && (flow->flags & MT_RXQ_FLOW_F_HDR_SPLIT);
  if (hdr_split && !mt_if_has_hdr_split(impl, port)) {
    err("%s(%d), port has no hdr split feature\n", __func__, port);
    return NULL;
  }

  mt_pthread_mutex_lock(&inf->rx_queues_mutex);
  for (uint16_t q = 0; q < inf->nb_rx_q; q++) {
    rx_queue = &inf->rx_queues[q];
    if (rx_queue->active) continue;
    /* a hdr split flow takes only a hdr split queue, any other flow only another queue */
    if (hdr_split != !!mt_if_hdr_split_pool(inf, q)) continue;

    /* free the dummy flow if any */
    if (rx_queue->flow_rsp) {
      mt_rx_flow_free(impl, port, rx_queue->flow_rsp);
      rx_queue->flow_rsp = NULL;
    }

    memset(&rx_queue->flow, 0, sizeof(rx_queue->flow));
    if (flow && !(flow->flags & MT_RXQ_FLOW_F_SYS_QUEUE)) {
      rx_queue->flow_rsp = mt_rx_flow_create(impl, port, q, flow);
      if (!rx_queue->flow_rsp) {
        err("%s(%d), create flow fail for queue %d\n", __func__, port, q);
        mt_pthread_mutex_unlock(&inf->rx_queues_mutex);
        return NULL;
      }
      rx_queue->flow = *flow;
    }

    ret = hdr_split ? dev_hdr_split_rebind(inf, q, flow->hdr_split_slots) : 0;
    if (!ret && (inf->feature & MT_IF_FEATURE_RUNTIME_RX_QUEUE)) {
      ret = rte_eth_dev_rx_queue_start(inf->port_id, q);
      if ((ret < 0) && hdr_split) dev_hdr_split_rebind(inf, q, NULL);
    }
    if (ret < 0) {
      err("%s(%d), start rx queue %d fail %d\n", __func__, port, q, ret);
      if (rx_queue->flow_rsp) {
        mt_rx_flow_free(impl, port, rx_queue->flow_rsp);
        rx_queue->flow_rsp = NULL;
      }
      /* a queue that keeps the hdr split slots stays taken, as after a failed put */
      rx_queue->active = hdr_split && rx_queue->hdr_split->slots;
      mt_pthread_mutex_unlock(&inf->rx_queues_mutex);
      return NULL;
    }
    rx_queue->active = true;
    mt_pthread_mutex_unlock(&inf->rx_queues_mutex);

    dev_flush_rx_queue(inf, rx_queue);
    if (flow) {
      uint8_t* ip = flow->dip_addr;
      info("%s(%d), q %u ip %u.%u.%u.%u port %u\n", __func__, port, q, ip[0], ip[1],
           ip[2], ip[3], flow->dst_port);
    } else {
      info("%s(%d), q %u\n", __func__, port, q);
    }
    return rx_queue;
  }
  mt_pthread_mutex_unlock(&inf->rx_queues_mutex);

  err("%s(%d), fail to find free rx queue\n", __func__, port);
  return NULL;
}

uint16_t mt_dpdk_tx_burst_busy(struct mtl_main_impl* impl, struct mt_tx_queue* queue,
                               struct rte_mbuf** tx_pkts, uint16_t nb_pkts,
                               int timeout_ms) {
  uint16_t sent = 0;
  uint64_t start_ts = mt_get_tsc(impl);

  /* Send this vector with busy looping */
  while (sent < nb_pkts) {
    if (timeout_ms > 0) {
      int ms = (mt_get_tsc(impl) - start_ts) / NS_PER_MS;
      if (ms > timeout_ms) {
        warn("%s(%u), fail as timeout to %d ms\n", __func__, mt_dev_tx_queue_id(queue),
             timeout_ms);
        return sent;
      }
    }
    sent += mt_dpdk_tx_burst(queue, &tx_pkts[sent], nb_pkts - sent);
  }

  return sent;
}

/* a send gives up after this with nothing accepted, plus one batch's drain time */
#define MT_DEV_TX_FLUSH_STALL_NS (2 * (uint64_t)NS_PER_MS)
/* the most bytes a pkt takes on the wire: 1518 and the preamble and gap */
#define MT_DEV_TX_FLUSH_PKT_WIRE_BYTES (1538)
#define MT_DEV_TX_FLUSH_POLL_NS (10 * (uint64_t)NS_PER_US)

/* sends until all are queued, nothing went in for stall_ns, or the deadline passes */
static uint16_t dev_flush_tx_send(struct mtl_main_impl* impl, struct mt_tx_queue* queue,
                                  struct rte_mbuf** pkts, uint16_t nb_pkts,
                                  uint64_t stall_ns, uint64_t deadline) {
  uint16_t sent = 0;
  uint64_t progress = mt_get_tsc(impl);

  while (sent < nb_pkts) {
    uint64_t now = mt_get_tsc(impl);
    if (now >= deadline || now - progress > stall_ns) break;
    uint16_t tx = mt_dpdk_tx_burst(queue, &pkts[sent], nb_pkts - sent);
    if (!tx) continue;
    sent += tx;
    progress = now;
  }
  return sent;
}

/* the PMD frees done batches in order, one a burst while 2 are in use: the mark, a copy
 * of pad with 2 batches of pads behind it, is freed after every mbuf queued before it */
static int dev_flush_tx_eager(struct mtl_main_impl* impl, struct mt_tx_queue* queue,
                              struct rte_mbuf* pad) {
  enum mtl_port port = queue->port;
  struct mt_interface* inf = mt_if(impl, port);
  uint16_t rs = inf->tx_reclaim_rs_thresh;
  uint16_t pads_left = 2 * rs;
  struct rte_mbuf* pads[32];
  uint64_t bps = queue->bps;
  uint64_t start = mt_get_tsc(impl);
  uint64_t stall_ns = MT_DEV_TX_FLUSH_STALL_NS;
  uint64_t deadline = start + MT_DEV_TX_FLUSH_STALL_NS;
  uint64_t last_poll = 0;

  if (!bps) bps = (uint64_t)inf->link_speed * 1000 * 1000 / 8;
  if (bps) {
    stall_ns += (uint64_t)rs * MT_DEV_TX_FLUSH_PKT_WIRE_BYTES * NS_PER_S / bps;
    deadline +=
        (uint64_t)inf->nb_tx_desc * MT_DEV_TX_FLUSH_PKT_WIRE_BYTES * NS_PER_S / bps;
  }

  struct rte_mbuf* mark =
      rte_pktmbuf_copy(pad, mt_sys_tx_mempool(impl, port), 0, UINT32_MAX);
  if (!mark) return -ENOMEM;
  rte_mbuf_refcnt_update(mark, 1); /* the PMD's */
  if (!dev_flush_tx_send(impl, queue, &mark, 1, stall_ns, deadline)) {
    rte_mbuf_refcnt_update(mark, -1);
    rte_pktmbuf_free(mark);
    return -EBUSY;
  }
  while (pads_left) {
    uint16_t n = RTE_MIN(pads_left, (uint16_t)RTE_DIM(pads));
    for (uint16_t i = 0; i < n; i++) pads[i] = pad;
    rte_mbuf_refcnt_update(pad, (int16_t)n);
    uint16_t sent = dev_flush_tx_send(impl, queue, pads, n, stall_ns, deadline);
    if (sent < n) {
      rte_mbuf_refcnt_update(pad, (int16_t)(sent - n));
      break;
    }
    pads_left -= n;
  }

  while (rte_mbuf_refcnt_read(mark) > 1) {
    uint64_t now = mt_get_tsc(impl);
    if (now >= deadline) break;
    if (now - last_poll < MT_DEV_TX_FLUSH_POLL_NS) {
      rte_pause();
      continue;
    }
    last_poll = now;
    mt_dpdk_tx_burst(queue, NULL, 0);
  }
  uint16_t mark_ref = rte_mbuf_refcnt_read(mark);
  int ret = mark_ref > 1 ? -EBUSY : 0;
  rte_pktmbuf_free(mark);
  if (ret < 0)
    warn("%s(%d), q %u did not drain in time (bps %" PRIu64 ", deadline %" PRIu64
         " us, mark refcnt %u)\n",
         __func__, port, queue->queue_id, bps, (deadline - start) / NS_PER_US, mark_ref);
  return ret;
}

int mt_dpdk_flush_tx_queue(struct mtl_main_impl* impl, struct mt_tx_queue* queue,
                           struct rte_mbuf* pad, bool lazy_fallback) {
  enum mtl_port port = queue->port;
  uint16_t queue_id = queue->queue_id;

  if (mt_dev_link_down(impl, port)) {
    warn("%s(%d), queue %u link down, skip flush\n", __func__, port, queue_id);
    return -EBUSY;
  }

  if (mt_if_tx_reclaim_rs_thresh(impl, port)) {
    int ret = dev_flush_tx_eager(impl, queue, pad);
    if (ret != -ENOMEM || !lazy_fallback) return ret;
  }

  /* use double to make sure all the fifo are burst out to clean all mbufs in the pool */
  int burst_pkts = mt_if_nb_tx_burst(impl, port) * 2;
  struct rte_mbuf* pads[1];
  pads[0] = pad;
  int sent_total = 0;
  uint64_t stall_start = 0;

  info("%s(%d), queue %u burst_pkts %d\n", __func__, port, queue_id, burst_pkts);
  for (int i = 0; i < burst_pkts; i++) {
    rte_mbuf_refcnt_update(pad, 1);
    if (mt_dpdk_tx_burst_busy(impl, queue, &pads[0], 1, 1)) {
      sent_total++;
      stall_start = 0;
      continue;
    }
    rte_mbuf_refcnt_update(pad, -1);
    if (mt_dev_link_down(impl, port) ||
        mt_dev_tx_flush_stalled(mt_get_tsc(impl), &stall_start))
      return -EBUSY;
  }
  dbg("%s, end\n", __func__);
  return sent_total < burst_pkts / 2 ? -EBUSY : 0;
}

int mt_dev_tx_done_cleanup(struct mtl_main_impl* impl, struct mt_tx_queue* queue) {
  enum mtl_port port = queue->port;

  if (!mt_if_tx_deep(impl, port))
    return rte_eth_tx_done_cleanup(queue->port_id, queue->queue_id, 0);
  /* its done cleanup frees the batches the xmit cleanup freed again: push them out */
  struct rte_mbuf* pad = mt_get_pad(impl, port);
  if (!mt_if_tx_reclaim_rs_thresh(impl, port) || !pad) return -ENOTSUP;
  return dev_flush_tx_eager(impl, queue, pad);
}

int mt_dev_put_tx_queue(struct mtl_main_impl* impl, struct mt_tx_queue* queue) {
  enum mtl_port port = queue->port;
  struct mt_interface* inf = mt_if(impl, port);
  struct mt_tx_queue* tx_queue;
  uint16_t queue_id = queue->queue_id;

  if (queue_id >= inf->nb_tx_q) {
    err("%s(%d), invalid queue %d\n", __func__, port, queue_id);
    return -EIO;
  }

  mt_pthread_mutex_lock(&inf->tx_queues_mutex);
  tx_queue = &inf->tx_queues[queue_id];
  if (!tx_queue->active) {
    mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
    err("%s(%d), queue %d is not allocated\n", __func__, port, queue_id);
    return -EIO;
  }
  if (queue != tx_queue) {
    mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
    err("%s(%d), queue %d ctx mismatch\n", __func__, port, queue_id);
    return -EIO;
  }

  /* the next user of the queue may take it with no rate; iavf takes rates at a commit */
  if (tx_queue->rl_node && tx_queue->bps && inf->drv_info.drv_type != MT_DRV_IAVF)
    dev_tx_queue_update_rl_shaper(inf, queue_id, 0);
  tx_queue->active = false;
  mt_pthread_mutex_unlock(&inf->tx_queues_mutex);

  info("%s(%d), q %d\n", __func__, port, queue_id);
  return 0;
}

int mt_dev_tx_queue_fatal_error(struct mtl_main_impl* impl, struct mt_tx_queue* queue) {
  enum mtl_port port = queue->port;
  struct mt_interface* inf = mt_if(impl, port);
  struct mt_tx_queue* tx_queue;
  uint16_t queue_id = queue->queue_id;

  if (queue_id >= inf->nb_tx_q) {
    err("%s(%d), invalid queue %d\n", __func__, port, queue_id);
    return -EIO;
  }

  mt_pthread_mutex_lock(&inf->tx_queues_mutex);
  tx_queue = &inf->tx_queues[queue_id];
  if (!tx_queue->active) {
    mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
    err("%s(%d), queue %d is not allocated\n", __func__, port, queue_id);
    return -EIO;
  }
  if (queue != tx_queue) {
    mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
    err("%s(%d), queue %d ctx mismatch\n", __func__, port, queue_id);
    return -EIO;
  }

  tx_queue->fatal_error = true;
  mt_pthread_mutex_unlock(&inf->tx_queues_mutex);

  err("%s(%d), q %d masked as fatal error\n", __func__, port, queue_id);
  return 0;
}

void mt_dev_link_poll(struct mtl_main_impl* impl) {
  struct rte_eth_link link;

  for (int i = 0; i < mt_num_ports(impl); i++) {
    enum mtl_port port = i;
    struct mt_interface* inf = mt_if(impl, port);

    if (!mt_pmd_is_dpdk_user(impl, port)) continue;
    memset(&link, 0, sizeof(link));
    if (rte_eth_link_get_nowait(inf->port_id, &link) < 0) continue;
    int down = link.link_status == RTE_ETH_LINK_DOWN;
    if (down == rte_atomic32_read(&inf->link_down)) continue;
    rte_atomic32_set(&inf->link_down, down);
    if (down)
      warn("%s(%d), link down\n", __func__, port);
    else
      notice("%s(%d), link up\n", __func__, port);
  }
}

int mt_dev_set_tx_bps(struct mtl_main_impl* impl, struct mt_tx_queue* queue,
                      uint64_t bytes_per_sec) {
  enum mtl_port port = queue->port;
  struct mt_interface* inf = mt_if(impl, port);
  uint16_t queue_id = queue->queue_id;
  int ret;

  if (queue_id >= inf->nb_tx_q) {
    err("%s(%d), invalid queue %d\n", __func__, port, queue_id);
    return -EIO;
  }
#ifndef MT_DEV_HAS_IAVF_TM_QOS_CHECK
  /* without patch 0010 iavf sends a queue without a shaper as queue 0 */
  if (!bytes_per_sec && inf->drv_info.drv_type == MT_DRV_IAVF) return -ENOTSUP;
#endif

  mt_pthread_mutex_lock(&inf->tx_queues_mutex);
  if (inf->tx_pacing_way != ST21_TX_PACING_WAY_RL) {
    mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
    err("%s(%d,%u), pacing %d is not rl\n", __func__, port, queue_id, inf->tx_pacing_way);
    return -ENOTSUP;
  }
  ret = dev_tx_queue_set_rl_rate(inf, queue_id, bytes_per_sec);
  mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
  return ret;
}

int mt_dev_put_rx_queue(struct mtl_main_impl* impl, struct mt_rx_queue* queue) {
  enum mtl_port port = queue->port;
  struct mt_interface* inf = mt_if(impl, port);
  uint16_t queue_id = queue->queue_id;
  int ret;
  struct mt_rx_queue* rx_queue;

  if (queue_id >= inf->nb_rx_q) {
    err("%s(%d), invalid queue %d\n", __func__, port, queue_id);
    return -EIO;
  }

  rx_queue = &inf->rx_queues[queue_id];
  if (!rx_queue->active) {
    err("%s(%d), queue %d is not allocated\n", __func__, port, queue_id);
    return -EIO;
  }

  if (rx_queue->flow_rsp) {
    mt_rx_flow_free(impl, port, rx_queue->flow_rsp);
    rx_queue->flow_rsp = NULL;
  }

  if (inf->feature & MT_IF_FEATURE_RUNTIME_RX_QUEUE) {
    ret = rte_eth_dev_rx_queue_stop(inf->port_id, queue_id);
    if (ret < 0)
      err("%s(%d), stop runtime rx queue %d fail %d\n", __func__, port, queue_id, ret);
  }

  /* the session frees its slots after this put, a queue that keeps them stays taken */
  if (rx_queue->hdr_split) {
    mt_pthread_mutex_lock(&inf->rx_queues_mutex);
    ret = dev_hdr_split_rebind(inf, queue_id, NULL);
    mt_pthread_mutex_unlock(&inf->rx_queues_mutex);
    if (rx_queue->hdr_split->slots) {
      err("%s(%d), q %d keeps the hdr split slots, unbind fail %d\n", __func__, port,
          queue_id, ret);
      return ret;
    }
  }

  rx_queue->active = false;
  info("%s(%d), q %d\n", __func__, port, queue_id);
  return 0;
}

static int dev_sch_init(struct mtl_main_impl* impl) {
  int ret;
  int data_quota_mbs_per_sch;

  /* init sch with one lcore scheduler */
  if (mt_user_quota_active(impl)) {
    data_quota_mbs_per_sch = mt_get_user_params(impl)->data_quota_mbs_per_sch;
  } else {
    /* default: max ST_QUOTA_TX1080P_PER_SCH sessions 1080p@60fps for tx */
    data_quota_mbs_per_sch =
        ST_QUOTA_TX1080P_PER_SCH * st20_1080p59_yuv422_10bit_bandwidth_mps();
  }
  ret = mt_sch_mrg_init(impl, data_quota_mbs_per_sch);
  if (ret < 0) {
    err("%s, sch mgr init fail %d\n", __func__, ret);
    return ret;
  }

  /* create system sch */
  enum mt_sch_type type =
      mt_user_dedicated_sys_lcore(impl) ? MT_SCH_TYPE_SYSTEM : MT_SCH_TYPE_DEFAULT;
  impl->main_sch = mt_sch_get(impl, 0, type, MT_SCH_MASK_ALL);
  if (!impl->main_sch) {
    err("%s, get sch fail\n", __func__);
    mt_sch_mrg_uinit(impl);
    return -EIO;
  }

  return 0;
}

static int dev_all_ports_down_check(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl);
  struct mt_interface* inf;

  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);
    if (!(inf->status & MT_IF_STAT_PORT_DOWN)) {
      return 0;
    }
  }

  err("%s, all ports are down\n", __func__);
  return -EIO;
}

int mt_dev_create(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl);
  int ret;
  struct mt_interface* inf;
  bool allow_port_down;

  /* a port cabled to another port of this host gets no link while that port is stopped */
  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);

    if (dev_timesync_wanted(inf) && dev_timesync_before_start(inf))
      dev_enable_timesync(inf);

    ret = dev_start_port(inf);
    if (ret < 0) {
      err("%s(%d), dev_start_port fail %d\n", __func__, i, ret);
      goto err_exit;
    }
    if (inf->drv_info.drv_type == MT_DRV_IAVF) mt_flow_reset_cb_register(impl, i);
  }

  /* an RL commit restarts an ice PF port: commit each port before the link waits */
  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);

    /*
     * Post-start timesync enable for PFs that do not enable before start (and
     * fallback if a pre-start enable failed). It must stay before the link
     * check: a port that may stay down and has no link skips every step after
     * that check, so it would never get timesync. On ixgbe the enable waits up
     * to 9 s for the link (ixgbe_start_timecounters()).
     */
    if (dev_timesync_wanted(inf) && !(inf->feature & MT_IF_FEATURE_TIMESYNC))
      dev_enable_timesync(inf);

    ret = dev_if_init_pacing(inf);
    if (ret < 0) {
      err("%s(%d), init pacing fail\n", __func__, i);
      goto err_exit;
    }
  }

  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);
    allow_port_down = mt_if_allow_port_down(impl, i);

    for (int j = 0; j < MT_DEV_LINK_RETRY_COUNT; j++) {
      ret = dev_detect_link(
          inf, allow_port_down); /* some port can only detect link after start */
      if (ret < 0 && allow_port_down) {
        break;
      } else if (ret < 0) {
        err("%s(%d), dev_detect_link fail %d\n", __func__, i, ret);
        goto err_exit;
      }
    }

    /* there is no recovery method for this port as of yet TODO add recovery */
    if (ret < 0 && allow_port_down) {
      warn("%s(%d), dev_detect_link fail %d, but allow port down\n", __func__, i, ret);
      inf->status |= MT_IF_STAT_PORT_DOWN;
      /* register the stats anyway */
      mt_stat_register(impl, dev_inf_stat, inf, "dev_inf");
      continue;
    }

    if (inf->drv_info.flags & MT_DRV_F_NO_STATUS_RESET) {
      inf->dev_stats_not_reset =
          mt_rte_zmalloc_socket(sizeof(*inf->dev_stats_not_reset), inf->socket_id);
      if (!inf->dev_stats_not_reset) {
        err("%s(%d), malloc dev_stats_not_reset fail\n", __func__, i);
        ret = -ENOMEM;
        goto err_exit;
      }
    }

    if (inf->drv_info.flags & MT_DRV_F_NOT_DPDK_PMD) {
      inf->dev_stats_sw =
          mt_rte_zmalloc_socket(sizeof(*inf->dev_stats_sw), inf->socket_id);
      if (!inf->dev_stats_sw) {
        err("%s(%d), malloc devstats_sw fail\n", __func__, i);
        ret = -ENOMEM;
        goto err_exit;
      }
    }
    mt_stat_register(impl, dev_inf_stat, inf, "dev_inf");

    info("%s(%d), feature 0x%x, tx pacing %s\n", __func__, i, inf->feature,
         st_tx_pacing_way_name(inf->tx_pacing_way));
  }

  /* TODO remove when reinitilization is enabled
   * check if any port is up fail if thats the case */
  ret = dev_all_ports_down_check(impl);
  if (ret < 0) goto err_exit;

  ret = dev_sch_init(impl);
  if (ret < 0) {
    err("%s, dev_sch_init fail %d\n", __func__, ret);
    goto err_exit;
  }

  return 0;

err_exit:
  if (impl->main_sch) mt_sch_put(impl->main_sch, 0);
  for (int i = num_ports - 1; i >= 0; i--) {
    inf = mt_if(impl, i);
    dev_stop_port(inf);
  }
  return ret;
}

int mt_dev_free(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl);
  struct mt_interface* inf;

  mt_sch_mrg_uinit(impl);

  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);

    mt_stat_unregister(impl, dev_inf_stat, inf);
    if (inf->dev_stats_not_reset) {
      mt_rte_free(inf->dev_stats_not_reset);
      inf->dev_stats_not_reset = NULL;
    }
    if (inf->dev_stats_sw) {
      mt_rte_free(inf->dev_stats_sw);
      inf->dev_stats_sw = NULL;
    }
    mt_flow_reset_cb_unregister(impl, i);
    dev_stop_port(inf);
  }

  info("%s, succ\n", __func__);
  return 0;
}

int mt_dev_start(struct mtl_main_impl* impl) {
  int ret = 0;

  /* start active sch */
  ret = mt_sch_start_all(impl);
  if (ret < 0) {
    err("%s, start all sch fail %d\n", __func__, ret);
    return ret;
  }

  info("%s, succ\n", __func__);
  return 0;
}

int mt_dev_stop(struct mtl_main_impl* impl) {
  mt_sch_stop_all(impl);
  return 0;
}

int mt_dev_get_socket_id(const char* port) {
  uint16_t port_id = 0;
  int ret = rte_eth_dev_get_port_by_name(port, &port_id);
  if (ret < 0) {
    err("%s, failed to get port for %s\n", __func__, port);
    err("%s, please make sure the driver of %s is configured rightly\n", __func__, port);
    return ret;
  }
  int soc_id;
  soc_id = rte_eth_dev_socket_id(port_id);
  if (SOCKET_ID_ANY == soc_id) {
    soc_id = 0;
    info("%s, direct soc_id from SOCKET_ID_ANY to 0 for %s\n", __func__, port);
  }
  return soc_id;
}

int mt_dev_init(struct mtl_init_params* p, struct mt_kport_info* kport_info) {
  int ret;

#if RTE_VERSION >= RTE_VERSION_NUM(23, 7, 0, 0) /* introduce from 23.07 */
  if (p->memzone_max) {
    rte_memzone_max_set(p->memzone_max);
    info("%s, user preferred memzone_max %u, now %" PRIu64 "\n", __func__, p->memzone_max,
         rte_memzone_max_get());
  }
#endif

  /* before rte_eal_init(), which fills the mempool ops table with the DPDK drivers */
  if (p->nb_rx_hdr_split_queues) {
    ret = mt_hdr_split_ops_register();
    if (ret < 0) {
      err("%s, hdr split mempool ops register fail %d\n", __func__, ret);
      return ret;
    }
  }

  ret = dev_eal_init(p, kport_info);
  if (ret < 0) {
    err("%s, dev_eal_init fail %d\n", __func__, ret);
    return ret;
  }
  if (p->nb_rx_hdr_split_queues) {
    ret = mt_hdr_split_ops_check();
    if (ret < 0) {
      rte_eal_cleanup();
      return ret;
    }
  }

  return 0;
}

int mt_dev_uinit(struct mtl_init_params* p) {
  MTL_MAY_UNUSED(p);

  rte_eal_cleanup();

  info("%s, succ\n", __func__);
  return 0;
}

/* a deep port's flushes send it from any thread: a ref of its own keeps
 * rte_mbuf_refcnt_update() atomic */
static struct rte_mbuf* dev_if_build_pad(struct mtl_main_impl* impl, enum mtl_port port) {
  struct rte_mbuf* pad =
      mt_build_pad(impl, mt_sys_tx_mempool(impl, port), port, RTE_ETHER_TYPE_IPV4, 1024);

  if (pad && mt_if(impl, port)->tx_deep) rte_mbuf_refcnt_update(pad, 1);
  return pad;
}

static void dev_if_free_pad(struct mt_interface* inf) {
  if (!inf->pad) return;
  if (inf->tx_deep) rte_pktmbuf_free(inf->pad); /* its own ref */
  rte_pktmbuf_free(inf->pad);
  inf->pad = NULL;
}

int mt_dev_if_uinit(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl), ret;
  struct mt_interface* inf;

  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);

    if (mt_pmd_is_native_af_xdp(impl, i)) {
      mt_dev_xdp_uinit(inf);
    }

    dev_if_free_pad(inf);

    dev_if_uinit_tx_queues(inf);
    dev_if_uinit_rx_queues(inf);

    if (inf->mcast_mac_lists) {
      warn("%s(%d), mcast_mac_lists still active\n", __func__, i);
      free(inf->mcast_mac_lists);
      inf->mcast_mac_lists = NULL;
    }

    if (inf->tx_mbuf_pool) {
      ret = mt_mempool_free(inf->tx_mbuf_pool);
      if (ret >= 0) inf->tx_mbuf_pool = NULL;
    }
    if (inf->rx_mbuf_pool) {
      ret = mt_mempool_free(inf->rx_mbuf_pool);
      if (ret >= 0) inf->rx_mbuf_pool = NULL;
    }

    mt_pthread_mutex_destroy(&inf->tx_queues_mutex);
    mt_pthread_mutex_destroy(&inf->rx_queues_mutex);
    mt_pthread_mutex_destroy(&inf->vf_cmd_mutex);

    dev_close_port(inf);
  }

  return 0;
}

/* the kernel dispatches af_packet RX, so an af_packet port shares the rx queues of all */
static void dev_force_shared_rxq(struct mtl_main_impl* impl) {
  for (int i = 0; i < mt_num_ports(impl); i++)
    if (mt_pmd_is_dpdk_af_packet(impl, i))
      mt_get_user_params(impl)->flags |= MTL_FLAG_SHARED_RX_QUEUE;
}

static int dev_probe_port_info(struct mtl_main_impl* impl, enum mtl_port i) {
  struct mtl_init_params* p = mt_get_user_params(impl);
  struct mt_interface* inf = mt_if(impl, i);
  struct rte_eth_dev_info* dev_info = &inf->dev_info;
  uint16_t port_id;
  char* port;
  int ret;

  inf->port = i;
  if (mt_pmd_is_kernel_socket(impl, i) || mt_pmd_is_native_af_xdp(impl, i)) {
    port = impl->kport_info.kernel_if[i];
    port_id = i;
  } else {
    port = mt_pmd_is_kernel_based(impl, i) ? impl->kport_info.dpdk_port[i] : p->port[i];
    ret = rte_eth_dev_get_port_by_name(port, &port_id);
    if (ret < 0) {
      err("%s, failed to get port for %s\n", __func__, port);
      return ret;
    }
    ret = rte_eth_dev_info_get(port_id, dev_info);
    if (ret < 0) {
      err("%s, failed to get dev info for %s\n", __func__, port);
      return ret;
    }
    dbg("%s(%d), reta_size %u\n", __func__, i, dev_info->reta_size);
  }
  inf->port_id = port_id;

  if (mt_pmd_is_kernel_socket(impl, i))
    ret = parse_driver_info("kernel_socket", &inf->drv_info);
  else if (mt_pmd_is_native_af_xdp(impl, i))
    ret = parse_driver_info("native_af_xdp", &inf->drv_info);
  else
    ret = parse_driver_info(dev_info->driver_name, &inf->drv_info);
  if (ret < 0) {
    err("%s, parse drv_info fail(%d) for %s\n", __func__, ret, port);
    return ret;
  }
  return 0;
}

int mt_dev_if_init(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl);
  struct mtl_init_params* p = mt_get_user_params(impl);
  struct rte_eth_dev_info* dev_info;
  struct mt_interface* inf;
  int ret;

  dev_force_shared_rxq(impl); /* before any port's dev_config_port() reads it */
  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);
    mt_pthread_mutex_init(&inf->tx_queues_mutex, NULL);
    mt_pthread_mutex_init(&inf->rx_queues_mutex, NULL);
    mt_pthread_mutex_init(&inf->vf_cmd_mutex, NULL);
    rte_spinlock_init(&inf->stats_lock);
  }
  /* read every port's dev_info before any port's dev_config_port() sums socket queues */
  for (int i = 0; i < num_ports; i++) {
    ret = dev_probe_port_info(impl, i);
    if (ret < 0) {
      mt_dev_if_uinit(impl);
      return ret;
    }
  }
  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);
    dev_info = &inf->dev_info;

    /* set before launch time is armed and dev_tx_deep() reads it */
    inf->tx_pacing_way = dev_if_pacing_way(impl, i);

    if (mt_user_ptp_tsc_source(impl)) {
      info("%s(%d), use tsc ptp source\n", __func__, i);
      inf->ptp_get_time_fn = ptp_from_tsc;
    } else if (mt_user_ptp_time_fn(impl)) {
      /* user provide the ptp source */
      info("%s(%d), use user ptp source\n", __func__, i);
      inf->ptp_get_time_fn = ptp_from_user;
    } else {
      info("%s(%d), use mt ptp source\n", __func__, i);
      inf->ptp_get_time_fn = ptp_from_real_time;
    }

    inf->net_proto = p->net_proto[i];
    inf->rss_mode = p->rss_mode;
    /* enable rss if no flow support */
    if (inf->drv_info.flow_type == MT_FLOW_NONE && inf->rss_mode == MTL_RSS_MODE_NONE) {
      inf->rss_mode = MTL_RSS_MODE_L3_L4; /* default l3_l4 */
    }

    info("%s(%d), user request queues tx %u rx %u\n", __func__, i, p->tx_queues_cnt[i],
         p->rx_queues_cnt[i]);
    uint16_t queue_pair_cnt = RTE_MAX(p->tx_queues_cnt[i], p->rx_queues_cnt[i]);
    if (!queue_pair_cnt) queue_pair_cnt = 1; /* at least 1 queue pair */
    /* set max tx/rx queues */
    if (mt_pmd_is_kernel_socket(impl, i)) {
      inf->nb_tx_q = p->tx_queues_cnt[i];
      inf->nb_rx_q = p->rx_queues_cnt[i];
      inf->system_rx_queues_end = 0;
    } else if (mt_pmd_is_dpdk_af_packet(impl, i)) {
      inf->nb_tx_q = p->tx_queues_cnt[i];
      inf->nb_tx_q++; /* arp, mcast, ptp use shared sys queue */
      /* force to shared since the packet is dispatched by kernel */
      inf->nb_rx_q = 1;
      inf->system_rx_queues_end = 0;
    } else if (mt_pmd_is_dpdk_af_xdp(impl, i)) {
      /* no system queues as no cni */
      inf->nb_tx_q = queue_pair_cnt;
      inf->nb_rx_q = queue_pair_cnt;
      inf->system_rx_queues_end = 0;
    } else if (mt_pmd_is_native_af_xdp(impl, i)) {
      /* todo: handle for rss */
      /* one more for the sys tx queue */
      queue_pair_cnt = RTE_MAX(p->tx_queues_cnt[i] + 1, p->rx_queues_cnt[i]);

      inf->nb_tx_q = queue_pair_cnt;
      inf->nb_rx_q = queue_pair_cnt;
      inf->system_rx_queues_end = 0;
    } else {
      info("%s(%d), deprecated sessions tx %u rx %u\n", __func__, i,
           p->tx_sessions_cnt_max, p->rx_sessions_cnt_max);
      inf->nb_tx_q =
          p->tx_sessions_cnt_max ? p->tx_sessions_cnt_max : p->tx_queues_cnt[i];
      inf->nb_tx_q++; /* arp, mcast, ptp use shared sys queue */
#ifdef MTL_HAS_TAP
      inf->nb_tx_q++; /* tap tx queue */
#endif

      inf->nb_rx_q =
          p->rx_sessions_cnt_max ? p->rx_sessions_cnt_max : p->rx_queues_cnt[i];
      inf->system_rx_queues_end = dev_sys_rx_queues(impl);
      inf->nb_rx_q += inf->system_rx_queues_end;
      inf->hdr_split_rx_queues_end =
          inf->system_rx_queues_end + p->nb_rx_hdr_split_queues;
    }
    dbg("%s(%d), tx_queues %u dev max tx queues %u\n", __func__, i, inf->nb_tx_q,
        dev_info->max_tx_queues);
    if (!(inf->drv_info.flags & MT_DRV_F_NOT_DPDK_PMD)) {
      /* max tx/rx queues don't exceed dev limit */
      if (inf->nb_tx_q > dev_info->max_tx_queues ||
          inf->nb_rx_q > dev_info->max_rx_queues) {
        warn(
            "%s(%d), queues tx %u rx %u (system queues included) cut to the device max "
            "tx %u rx %u\n",
            __func__, i, inf->nb_tx_q, inf->nb_rx_q, dev_info->max_tx_queues,
            dev_info->max_rx_queues);
      }
      inf->nb_tx_q = RTE_MIN(inf->nb_tx_q, dev_info->max_tx_queues);
      inf->nb_rx_q = RTE_MIN(inf->nb_rx_q, dev_info->max_rx_queues);
    }
    /* when using IAVF, num_queue_pairs will be set as the max of tx/rx */
    if (inf->drv_info.drv_type == MT_DRV_IAVF) {
      inf->nb_tx_q = RTE_MAX(inf->nb_tx_q, inf->nb_rx_q);
      inf->nb_rx_q = inf->nb_tx_q;
    }
    dbg("%s(%d), tx_queues %u rx queues %u\n", __func__, i, inf->nb_tx_q, inf->nb_rx_q);

    /* feature detect */
    if (dev_info->dev_capa & RTE_ETH_DEV_CAPA_RUNTIME_RX_QUEUE_SETUP)
      inf->feature |= MT_IF_FEATURE_RUNTIME_RX_QUEUE;

#if RTE_VERSION >= RTE_VERSION_NUM(22, 3, 0, 0)
    if (dev_info->tx_offload_capa & RTE_ETH_TX_OFFLOAD_MULTI_SEGS)
      inf->feature |= MT_IF_FEATURE_TX_MULTI_SEGS;
#else
    if (dev_info->tx_offload_capa & DEV_TX_OFFLOAD_MULTI_SEGS)
      inf->feature |= MT_IF_FEATURE_TX_MULTI_SEGS;
#endif

#if RTE_VERSION >= RTE_VERSION_NUM(22, 3, 0, 0)
    if (dev_info->tx_offload_capa & RTE_ETH_TX_OFFLOAD_IPV4_CKSUM)
      inf->feature |= MT_IF_FEATURE_TX_OFFLOAD_IPV4_CKSUM;
#else
    if (dev_info->tx_offload_capa & DEV_TX_OFFLOAD_IPV4_CKSUM)
      inf->feature |= MT_IF_FEATURE_TX_OFFLOAD_IPV4_CKSUM;
#endif

#if RTE_VERSION >= RTE_VERSION_NUM(23, 3, 0, 0)
    /* Detect LaunchTime capability */
    if (dev_info->tx_offload_capa & RTE_ETH_TX_OFFLOAD_SEND_ON_TIMESTAMP &&
        ST21_TX_PACING_WAY_TSN == inf->tx_pacing_way) {
      inf->feature |= MT_IF_FEATURE_TX_OFFLOAD_SEND_ON_TIMESTAMP;

      ret = rte_mbuf_dynflag_lookup(RTE_MBUF_DYNFLAG_TX_TIMESTAMP_NAME, NULL);
      if (ret < 0) {
        struct rte_mbuf_dynflag dynflag_desc = {0};
        snprintf(dynflag_desc.name, sizeof(dynflag_desc.name), "%s",
                 RTE_MBUF_DYNFLAG_TX_TIMESTAMP_NAME);
        ret = rte_mbuf_dynflag_register(&dynflag_desc);
        if (ret < 0) {
          err("%s, rte_mbuf_dynflag_register for tx timestamp fail\n", __func__);
          return ret;
        }
      }
      inf->tx_launch_time_flag = 1ULL << ret;

      struct rte_mbuf_dynfield dynfield_desc = {0};
      snprintf(dynfield_desc.name, sizeof(dynfield_desc.name), "%s",
               RTE_MBUF_DYNFIELD_TIMESTAMP_NAME);
      dynfield_desc.size = sizeof(rte_mbuf_timestamp_t);
      dynfield_desc.align = __alignof__(rte_mbuf_timestamp_t);
      ret = rte_mbuf_dynfield_register(&dynfield_desc);
      if (ret < 0) {
        err("%s, rte_mbuf_dynfield_register for tx timestamp fail\n", __func__);
        return ret;
      }
      inf->tx_dynfield_offset = ret;
    }
#endif

    ret = dev_if_init_rx_timestamp(inf);
    if (ret < 0) return ret;

#ifdef RTE_ETH_RX_OFFLOAD_BUFFER_SPLIT
    if (dev_info->rx_queue_offload_capa & RTE_ETH_RX_OFFLOAD_BUFFER_SPLIT) {
      inf->feature |= MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
      dbg("%s(%d), has rxq hdr split\n", __func__, i);
    }
#endif
    /* hdr split queues only on a port that can split, a session asking for one fails */
    if (!mt_if_has_hdr_split(impl, i) &&
        (inf->hdr_split_rx_queues_end > inf->system_rx_queues_end)) {
      warn("%s(%d), no hdr split feature, no hdr split queues\n", __func__, i);
      inf->hdr_split_rx_queues_end = inf->system_rx_queues_end;
    }

    if (mt_has_virtio_user(impl, i)) {
      ret = dev_if_init_virtio_user(inf);
      if (ret < 0) {
        err("%s(%d), init virtio_user fail\n", __func__, i);
        if (ret == -EPERM)
          err("%s(%d), you need additional capability: sudo setcap 'cap_net_admin+ep' "
              "<app>\n",
              __func__, i);
        return ret;
      }
    }

    ret = dev_config_port(inf);
    if (ret < 0) {
      err("%s(%d), dev_config_port fail %d\n", __func__, i, ret);
      mt_dev_if_uinit(impl);
      return -EIO;
    }

    ret = dev_hdr_split_check(impl, inf);
    if (ret < 0) {
      mt_dev_if_uinit(impl);
      return ret;
    }

    unsigned int mbuf_elements = 1024;
    char pool_name[ST_MAX_NAME_LEN];
    struct rte_mempool* mbuf_pool;
    /* Create mempool in memory to hold the system rx mbufs if mono */
    if (mt_user_rx_mono_pool(impl)) {
      mbuf_elements = 1024;
      /* append as rx queues */
      mbuf_elements += inf->nb_rx_q * inf->nb_rx_desc;
      snprintf(pool_name, ST_MAX_NAME_LEN, "%sP%d_SYS", MT_RX_MEMPOOL_PREFIX, i);
      mbuf_pool = mt_mempool_create_common(impl, i, pool_name, mbuf_elements);
      if (!mbuf_pool) {
        mt_dev_if_uinit(impl);
        return -ENOMEM;
      }
      inf->rx_mbuf_pool = mbuf_pool;
    }

    /* Create default mempool in memory to hold the system tx mbufs */
    mbuf_elements = dev_tx_sys_pool_elements(impl, inf);
    snprintf(pool_name, ST_MAX_NAME_LEN, "%sP%d_SYS", MT_TX_MEMPOOL_PREFIX, i);
    mbuf_pool = mt_mempool_create_common(impl, i, pool_name, mbuf_elements);
    if (!mbuf_pool) {
      mt_dev_if_uinit(impl);
      return -ENOMEM;
    }
    inf->tx_mbuf_pool = mbuf_pool;

    ret = dev_if_init_tx_queues(inf);
    if (ret < 0) {
      mt_dev_if_uinit(impl);
      return -ENOMEM;
    }
    ret = dev_if_init_rx_queues(impl, inf);
    if (ret < 0) {
      mt_dev_if_uinit(impl);
      return -ENOMEM;
    }

    inf->pad = dev_if_build_pad(impl, i);
    if (!inf->pad) {
      err("%s(%d), pad alloc fail\n", __func__, i);
      mt_dev_if_uinit(impl);
      return -ENOMEM;
    }

    if (inf->drv_info.flags & MT_DRV_F_NOT_DPDK_PMD) {
      /* get mac */
      mt_socket_get_if_mac(mt_kernel_if_name(impl, i), &inf->k_mac_addr);
    }

    if (mt_pmd_is_native_af_xdp(impl, i)) {
      ret = mt_dev_xdp_init(inf);
      if (ret < 0) {
        err("%s(%d), native xdp dev init fail %d\n", __func__, i, ret);
        mt_dev_if_uinit(impl);
        return -ENOMEM;
      }
    }

    info("%s(%d), port_id %d port_type %d drv_type %d\n", __func__, i, inf->port_id,
         inf->drv_info.port_type, inf->drv_info.drv_type);
    info("%s(%d), dev_capa 0x%" PRIx64 ", offload 0x%" PRIx64 ":0x%" PRIx64
         " queue offload 0x%" PRIx64 ":0x%" PRIx64 ", rss : 0x%" PRIx64 "\n",
         __func__, i, dev_info->dev_capa, dev_info->tx_offload_capa,
         dev_info->rx_offload_capa, dev_info->tx_queue_offload_capa,
         dev_info->rx_queue_offload_capa, dev_info->flow_type_rss_offloads);
    info("%s(%d), system_rx_queues_end %d hdr_split_rx_queues_end %d\n", __func__, i,
         inf->system_rx_queues_end, inf->hdr_split_rx_queues_end);
    uint8_t* ip = p->sip_addr[i];
    info("%s(%d), sip: %u.%u.%u.%u\n", __func__, i, ip[0], ip[1], ip[2], ip[3]);
    uint8_t* nm = p->netmask[i];
    info("%s(%d), netmask: %u.%u.%u.%u\n", __func__, i, nm[0], nm[1], nm[2], nm[3]);
    uint8_t* gw = p->gateway[i];
    info("%s(%d), gateway: %u.%u.%u.%u\n", __func__, i, gw[0], gw[1], gw[2], gw[3]);
    struct rte_ether_addr mac;
    mt_macaddr_get(impl, i, &mac);
    info("%s(%d), mac: %02x:%02x:%02x:%02x:%02x:%02x\n", __func__, i, mac.addr_bytes[0],
         mac.addr_bytes[1], mac.addr_bytes[2], mac.addr_bytes[3], mac.addr_bytes[4],
         mac.addr_bytes[5]);
  }

  return 0;
}

int mt_dev_if_pre_uinit(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl);
  struct mt_interface* inf;

  if (impl->main_sch) {
    mt_sch_put(impl->main_sch, 0);
    impl->main_sch = NULL;
  }

  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);

    if (mt_has_virtio_user(impl, i)) {
      inf->virtio_port_active = false;
      int ret = rte_eth_dev_stop(inf->virtio_port_id);
      if (ret < 0) warn("%s(%d), stop virtio port fail %d\n", __func__, i, ret);
      ret = rte_eth_dev_close(inf->virtio_port_id);
      if (ret < 0) warn("%s(%d), close virtio port fail %d\n", __func__, i, ret);
    }
  }

  return 0;
}

/* map with dev_config_rss_reta */
uint16_t mt_dev_rss_hash_queue(struct mtl_main_impl* impl, enum mtl_port port,
                               uint32_t hash) {
  struct mt_interface* inf = mt_if(impl, port);
  return (hash % inf->dev_info.reta_size) % inf->nb_rx_q;
}

int mt_dev_tsc_done_action(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl);
  struct mt_interface* inf;

  for (int i = 0; i < num_ports; i++) {
    inf = mt_if(impl, i);

    /* tsc stable now */
    inf->real_time_base = mt_get_real_time();
    inf->tsc_time_base = mt_get_tsc(impl);
  }

  return 0;
}

int mt_update_admin_port_stats(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl);

  for (int port = 0; port < num_ports; port++) {
    struct mt_interface* inf = mt_if(impl, port);
    dev_inf_get_stat(inf);
  }
  return 0;
}

int mt_reset_admin_port_stats(struct mtl_main_impl* impl) {
  int num_ports = mt_num_ports(impl);

  for (int port = 0; port < num_ports; port++) {
    struct mt_interface* inf = mt_if(impl, port);
    memset(&inf->stats_admin, 0, sizeof(inf->stats_admin));
  }
  return 0;
}

int mt_read_admin_port_stats(struct mtl_main_impl* impl, enum mtl_port port,
                             struct mtl_port_status* stats) {
  if (port >= (enum mtl_port)mt_num_ports(impl)) {
    err("%s, invalid port %d\n", __func__, port);
    return -EIO;
  }

  struct mt_interface* inf = mt_if(impl, port);
  memcpy(stats, &inf->stats_admin, sizeof(*stats));
  return 0;
}

int mtl_get_port_stats(mtl_handle mt, enum mtl_port port, struct mtl_port_status* stats) {
  struct mtl_main_impl* impl = mt;

  if (impl->type != MT_HANDLE_MAIN) {
    err("%s, invalid type %d\n", __func__, impl->type);
    return -EIO;
  }
  if (port >= (enum mtl_port)mt_num_ports(impl)) {
    err("%s, invalid port %d\n", __func__, port);
    return -EIO;
  }

  struct mt_interface* inf = mt_if(impl, port);
  dev_inf_get_stat(inf);
  rte_spinlock_lock(&inf->stats_lock);
  memcpy(stats, &inf->user_stats_port, sizeof(*stats));
  rte_spinlock_unlock(&inf->stats_lock);

  return 0;
}

int mtl_reset_port_stats(mtl_handle mt, enum mtl_port port) {
  struct mtl_main_impl* impl = mt;

  if (impl->type != MT_HANDLE_MAIN) {
    err("%s, invalid type %d\n", __func__, impl->type);
    return -EIO;
  }
  if (port >= (enum mtl_port)mt_num_ports(impl)) {
    err("%s, invalid port %d\n", __func__, port);
    return -EIO;
  }

  struct mt_interface* inf = mt_if(impl, port);
  rte_spinlock_lock(&inf->stats_lock);
  memset(&inf->user_stats_port, 0, sizeof(inf->user_stats_port));
  rte_spinlock_unlock(&inf->stats_lock);

  return 0;
}
