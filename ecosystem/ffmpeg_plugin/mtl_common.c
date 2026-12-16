/*
 * MTL common struct and functions
 * Copyright (c) 2024 Intel
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "mtl_common.h"

#include <pthread.h>
#include <time.h>

static mtl_handle g_mtl_shared_handle = NULL;
static int g_mtl_ref_cnt;
static struct mtl_init_params g_mtl_shared_params;
static pthread_mutex_t g_mtl_lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;

#define MTL_FFMPEG_PTP_FLAGS                                           \
  (MTL_FLAG_PTP_ENABLE | MTL_FLAG_PTP_PI | MTL_FLAG_PTP_UNICAST_ADDR | \
   MTL_FLAG_PHC2SYS_ENABLE)

enum st_fps framerate_to_st_fps(AVRational framerate) {
  double fps = (double)framerate.num / (double)framerate.den;

  return st_frame_rate_to_st_fps(fps);
}

static uint64_t mtl_get_tai_time(void* priv) {
  struct timespec ts;

  (void)priv;
  if (clock_gettime(CLOCK_TAI, &ts) < 0) return 0;
  return (uint64_t)ts.tv_sec * NS_PER_S + ts.tv_nsec;
}

static int mtl_parse_pacing_way(AVFormatContext* ctx, const char* value,
                                enum st21_tx_pacing_way* pacing) {
  static const struct {
    const char* name;
    enum st21_tx_pacing_way pacing;
  } pacing_ways[] = {
      {"auto", ST21_TX_PACING_WAY_AUTO},
      {"rl", ST21_TX_PACING_WAY_RL},
      {"tsn", ST21_TX_PACING_WAY_TSN},
      {"tsc", ST21_TX_PACING_WAY_TSC},
      {"tsc_narrow", ST21_TX_PACING_WAY_TSC_NARROW},
      {"ptp", ST21_TX_PACING_WAY_PTP},
      {"be", ST21_TX_PACING_WAY_BE},
  };

  if (!value) return 0;

  for (size_t i = 0; i < sizeof(pacing_ways) / sizeof(pacing_ways[0]); i++) {
    if (!strcmp(value, pacing_ways[i].name)) {
      *pacing = pacing_ways[i].pacing;
      return 0;
    }
  }

  err(ctx, "%s, invalid pacing way: %s\n", __func__, value);
  return AVERROR(EINVAL);
}

static int mtl_dev_build_params(AVFormatContext* ctx, const struct StDevArgs* args,
                                struct mtl_init_params* p) {
  memset(p, 0, sizeof(*p));

  if (!args->ptp_enable && (args->ptp_pi || args->ptp_unicast || args->phc2sys_enable)) {
    err(ctx, "%s, ptp_pi, ptp_unicast and phc2sys_enable require ptp_enable\n", __func__);
    return AVERROR(EINVAL);
  }

  if (mtl_parse_pacing_way(ctx, args->pacing_way, &p->pacing) < 0) return AVERROR(EINVAL);

  for (int i = 0; i < MTL_PORT_MAX; i++) {
    if (!args->port[i]) continue;
    int port = p->num_ports;
    if (strlen(args->port[i]) >= sizeof(p->port[port])) {
      err(ctx, "%s, port name on %d is too long\n", __func__, i);
      return AVERROR(EINVAL);
    }
    if ((args->tx_queues_cnt[i] < 0) || (args->tx_queues_cnt[i] > UINT16_MAX) ||
        (args->rx_queues_cnt[i] < 0) || (args->rx_queues_cnt[i] > UINT16_MAX)) {
      err(ctx, "%s, invalid queue count on port %d\n", __func__, i);
      return AVERROR(EINVAL);
    }
    snprintf(p->port[port], sizeof(p->port[port]), "%s", args->port[i]);
    p->pmd[port] = mtl_pmd_by_port_name(p->port[port]);
    if (args->sip[i]) {
      int ret = inet_pton(AF_INET, args->sip[i], p->sip_addr[port]);
      if (ret != 1) {
        err(ctx, "%s, %d sip %s is not valid ip address\n", __func__, i, args->sip[i]);
        return AVERROR(EINVAL);
      }
    }
    p->tx_queues_cnt[port] = args->tx_queues_cnt[i];
    p->rx_queues_cnt[port] = args->rx_queues_cnt[i];
    p->num_ports++;
  }

  p->flags |= MTL_FLAG_TX_VIDEO_MIGRATE;
  p->flags |= MTL_FLAG_RX_VIDEO_MIGRATE;
  p->flags |= MTL_FLAG_RX_SEPARATE_VIDEO_LCORE;
  p->flags |= MTL_FLAG_BIND_NUMA;
  p->log_level = MTL_LOG_LEVEL_INFO;

  if (args->ptp_enable) {
    p->flags |= MTL_FLAG_PTP_ENABLE;
    if (args->ptp_pi) p->flags |= MTL_FLAG_PTP_PI;
    if (args->ptp_unicast) p->flags |= MTL_FLAG_PTP_UNICAST_ADDR;
    if (args->phc2sys_enable) p->flags |= MTL_FLAG_PHC2SYS_ENABLE;
    info(ctx, "%s, PTP enabled (pi=%d unicast=%d phc2sys=%d)\n", __func__, args->ptp_pi,
         args->ptp_unicast, args->phc2sys_enable);
  } else {
    p->ptp_get_time_fn = mtl_get_tai_time;
  }

  if (args->dma_auto) p->flags |= MTL_FLAG_DMA_AUTO;

  if (args->dma_dev) {
    char devs[128] = {0};
    char* next_dev;
    char* saveptr = NULL;
    size_t devs_len = strlen(args->dma_dev);

    if (devs_len >= sizeof(devs)) {
      err(ctx, "%s, dma device list is too long\n", __func__);
      return AVERROR(EINVAL);
    }
    snprintf(devs, sizeof(devs), "%s", args->dma_dev);
    if (!devs_len || (devs[0] == ',') || (devs[devs_len - 1] == ',') ||
        strstr(devs, ",,")) {
      err(ctx, "%s, dma device list contains an empty entry\n", __func__);
      return AVERROR(EINVAL);
    }

    next_dev = strtok_r(devs, ",", &saveptr);
    while (next_dev) {
      if (p->num_dma_dev_port >= MTL_DMA_DEV_MAX) {
        err(ctx, "%s, too many dma devices\n", __func__);
        return AVERROR(EINVAL);
      }
      if (strlen(next_dev) >= sizeof(p->dma_dev_port[p->num_dma_dev_port])) {
        err(ctx, "%s, dma device name is too long\n", __func__);
        return AVERROR(EINVAL);
      }
      info(ctx, "%s, append dma dev: %s\n", __func__, next_dev);
      snprintf(p->dma_dev_port[p->num_dma_dev_port],
               sizeof(p->dma_dev_port[p->num_dma_dev_port]), "%s", next_dev);
      p->num_dma_dev_port++;
      next_dev = strtok_r(NULL, ",", &saveptr);
    }
  }

  return 0;
}

static bool mtl_dev_ports_loaded(const struct mtl_init_params* requested,
                                 const struct mtl_init_params* active) {
  for (int i = 0; i < requested->num_ports; i++) {
    int j;
    for (j = 0; j < active->num_ports; j++) {
      if (!strncmp(requested->port[i], active->port[j], MTL_PORT_MAX_LEN)) break;
    }
    if (j == active->num_ports) return false;
    if (memcmp(requested->sip_addr[i], active->sip_addr[j], MTL_IP_ADDR_LEN) ||
        (requested->pmd[i] != active->pmd[j]) ||
        (requested->tx_queues_cnt[i] != active->tx_queues_cnt[j]) ||
        (requested->rx_queues_cnt[i] != active->rx_queues_cnt[j]))
      return false;
  }
  return true;
}

static bool mtl_dev_params_compatible(const struct mtl_init_params* requested,
                                      const struct mtl_init_params* active) {
  struct mtl_init_params requested_resources = *requested;
  struct mtl_init_params active_resources = *active;
  uint64_t requested_ptp = requested->flags & MTL_FFMPEG_PTP_FLAGS;
  uint64_t active_ptp = active->flags & MTL_FFMPEG_PTP_FLAGS;

  if ((requested_ptp & MTL_FLAG_PTP_ENABLE) && (requested_ptp != active_ptp))
    return false;

  /* A later session may load only a subset of the active ports, e.g. its one NIC. */
  if (!mtl_dev_ports_loaded(requested, active)) return false;
  requested_resources.num_ports = active->num_ports;
  memcpy(requested_resources.port, active->port, sizeof(active->port));
  memcpy(requested_resources.pmd, active->pmd, sizeof(active->pmd));
  memcpy(requested_resources.sip_addr, active->sip_addr, sizeof(active->sip_addr));
  memcpy(requested_resources.tx_queues_cnt, active->tx_queues_cnt,
         sizeof(active->tx_queues_cnt));
  memcpy(requested_resources.rx_queues_cnt, active->rx_queues_cnt,
         sizeof(active->rx_queues_cnt));

  requested_resources.flags &= ~MTL_FFMPEG_PTP_FLAGS;
  active_resources.flags &= ~MTL_FFMPEG_PTP_FLAGS;
  requested_resources.ptp_get_time_fn = NULL;
  active_resources.ptp_get_time_fn = NULL;
  return !memcmp(&requested_resources, &active_resources, sizeof(requested_resources));
}

mtl_handle mtl_dev_get(AVFormatContext* ctx, const struct StDevArgs* args, int* idx) {
  struct mtl_init_params p;
  mtl_handle handle;

  if (mtl_dev_build_params(ctx, args, &p) < 0) return NULL;

  pthread_mutex_lock(&g_mtl_lifecycle_mutex);
  if (g_mtl_shared_handle) {
    if (!mtl_dev_params_compatible(&p, &g_mtl_shared_params)) {
      err(ctx, "%s, shared handle configuration mismatch\n", __func__);
      pthread_mutex_unlock(&g_mtl_lifecycle_mutex);
      return NULL;
    }
    *idx = g_mtl_ref_cnt;
    g_mtl_ref_cnt++;
    handle = g_mtl_shared_handle;
    info(ctx, "%s, shared handle %p ref cnt %d\n", __func__, handle, g_mtl_ref_cnt);
    pthread_mutex_unlock(&g_mtl_lifecycle_mutex);
    return handle;
  }

  handle = mtl_init(&p);
  if (!handle) {
    err(ctx, "%s, mtl_init fail\n", __func__);
    pthread_mutex_unlock(&g_mtl_lifecycle_mutex);
    return NULL;
  }

  g_mtl_shared_handle = handle;
  g_mtl_shared_params = p;
  *idx = 0;
  g_mtl_ref_cnt = 1;
  info(ctx, "%s, handle %p ref cnt %d\n", __func__, handle, g_mtl_ref_cnt);
  pthread_mutex_unlock(&g_mtl_lifecycle_mutex);
  return handle;
}

int mtl_instance_put(AVFormatContext* ctx, mtl_handle handle) {
  pthread_mutex_lock(&g_mtl_lifecycle_mutex);
  if (handle != g_mtl_shared_handle) {
    err(ctx, "%s, error handle %p %p\n", __func__, handle, g_mtl_shared_handle);
    pthread_mutex_unlock(&g_mtl_lifecycle_mutex);
    return AVERROR(EIO);
  }

  g_mtl_ref_cnt--;
  info(ctx, "%s, handle %p ref cnt %d\n", __func__, handle, g_mtl_ref_cnt);
  if (g_mtl_ref_cnt <= 0) {
    info(ctx, "%s, ref cnt reach zero, uninit mtl device\n", __func__);
    mtl_uninit(handle);
    g_mtl_shared_handle = NULL;
    memset(&g_mtl_shared_params, 0, sizeof(g_mtl_shared_params));
  }

  pthread_mutex_unlock(&g_mtl_lifecycle_mutex);
  return 0;
}

static const char* mtl_next_dev_port(const struct StDevArgs* devArgs, int* index) {
  while (*index < MTL_PORT_MAX) {
    const char* port = devArgs->port[*index];
    (*index)++;
    if (port) return port;
  }

  return NULL;
}

int mtl_parse_rx_port(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                      const StRxSessionPortArgs* args, struct st_rx_port* port) {
  int dev_port_idx = 0;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    const char* dev_port = mtl_next_dev_port(devArgs, &dev_port_idx);
    const char* port_name = args->port[i] ? args->port[i] : dev_port;
    if (!port_name) break;
    /* Extra loaded devices are not a redundant path unless one was requested. */
    if ((i == MTL_SESSION_PORT_R) && !args->port[i] && !args->sip[i]) {
      info(ctx, "%s, %s not used as r port, no r_rx_ip\n", __func__, port_name);
      break;
    }
    dbg(ctx, "%s, port on %d\n", __func__, i);
    snprintf(port->port[i], sizeof(port->port[i]), "%s", port_name);
    if (args->sip[i]) {
      int ret = inet_pton(AF_INET, args->sip[i], port->ip_addr[i]);
      if (ret != 1) {
        err(ctx, "%s, %d sip %s is not valid ip address\n", __func__, i, args->sip[i]);
        return AVERROR(EINVAL);
      }
    }
    if ((args->udp_port < 0) || (args->udp_port > 0xFFFF)) {
      err(ctx, "%s, invalid UDP port: %d\n", __func__, args->udp_port);
      return AVERROR(EINVAL);
    }
    if ((args->payload_type < 0) || (args->payload_type > 0x7F)) {
      err(ctx, "%s, invalid payload_type: %d\n", __func__, args->payload_type);
      return AVERROR(EINVAL);
    }
    port->udp_port[i] = args->udp_port;
    port->payload_type = args->payload_type;
    port->num_port++;
  }

  return 0;
}

static bool mtl_dev_args_have_port(const struct StDevArgs* devArgs, const char* port) {
  for (int i = 0; i < MTL_PORT_MAX; i++) {
    if (devArgs->port[i] && !strcmp(devArgs->port[i], port)) return true;
  }
  return false;
}

int mtl_parse_tx_port(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                      const StTxSessionPortArgs* args, struct st_tx_port* port) {
  static const char* const port_options[MTL_SESSION_PORT_MAX] = {"p_tx_port",
                                                                 "r_tx_port"};
  int dev_port_idx = 0;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    if (args->port[i] && !mtl_dev_args_have_port(devArgs, args->port[i])) {
      err(ctx, "%s, %s %s is not a p_port, r_port or p2_port..p7_port\n", __func__,
          port_options[i], args->port[i]);
      return AVERROR(EINVAL);
    }
  }
  if (args->port[MTL_SESSION_PORT_P] && args->dip[MTL_SESSION_PORT_R] &&
      !args->port[MTL_SESSION_PORT_R]) {
    err(ctx, "%s, p_tx_port with r_tx_ip needs r_tx_port\n", __func__);
    return AVERROR(EINVAL);
  }
  if (args->port[MTL_SESSION_PORT_R] && !args->dip[MTL_SESSION_PORT_R]) {
    err(ctx, "%s, r_tx_port needs r_tx_ip\n", __func__);
    return AVERROR(EINVAL);
  }

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    const char* dev_port = mtl_next_dev_port(devArgs, &dev_port_idx);
    const char* port_name = args->port[i] ? args->port[i] : dev_port;
    if (!port_name) break;
    /* Extra loaded devices are not a redundant path unless one was requested. */
    if ((i == MTL_SESSION_PORT_R) && !args->port[i] && !args->dip[i]) {
      info(ctx, "%s, %s not used as r port, no r_tx_ip\n", __func__, port_name);
      break;
    }
    dbg(ctx, "%s, port on %d\n", __func__, i);
    snprintf(port->port[i], sizeof(port->port[i]), "%s", port_name);
    if (args->dip[i]) {
      int ret = inet_pton(AF_INET, args->dip[i], port->dip_addr[i]);
      if (ret != 1) {
        err(ctx, "%s, %d dip %s is not valid ip address\n", __func__, i, args->dip[i]);
        return AVERROR(EINVAL);
      }
    }
    if ((args->udp_port < 0) || (args->udp_port > 0xFFFF)) {
      err(ctx, "%s, invalid UDP port: %d\n", __func__, args->udp_port);
      return AVERROR(EINVAL);
    }
    if ((args->payload_type < 0) || (args->payload_type > 0x7F)) {
      err(ctx, "%s, invalid payload_type: %d\n", __func__, args->payload_type);
      return AVERROR(EINVAL);
    }
    port->udp_port[i] = args->udp_port;
    port->payload_type = args->payload_type;
    port->num_port++;
  }
  if ((port->num_port > 1) &&
      !strcmp(port->port[MTL_SESSION_PORT_P], port->port[MTL_SESSION_PORT_R])) {
    err(ctx, "%s, p and r session port are both %s\n", __func__,
        port->port[MTL_SESSION_PORT_P]);
    return AVERROR(EINVAL);
  }

  return 0;
}

int mtl_parse_st30_sample_rate(enum st30_sampling* sample_rate, int value) {
  switch (value) {
    case 48000:
      *sample_rate = ST30_SAMPLING_48K;
      return 0;
    case 96000:
      *sample_rate = ST30_SAMPLING_96K;
      return 0;
    case 44100:
      *sample_rate = ST31_SAMPLING_44K;
      return 0;
    default:
      return AVERROR(EINVAL);
  }
}

int mtl_parse_st22_quality(AVFormatContext* ctx, const char* value,
                           enum st22_quality_mode* quality) {
  static const struct {
    const char* name;
    enum st22_quality_mode quality;
  } quality_modes[] = {
      {"speed", ST22_QUALITY_MODE_SPEED},
      {"quality", ST22_QUALITY_MODE_QUALITY},
  };

  if (!value) return 0;

  for (size_t i = 0; i < sizeof(quality_modes) / sizeof(quality_modes[0]); i++) {
    if (!strcmp(value, quality_modes[i].name)) {
      *quality = quality_modes[i].quality;
      return 0;
    }
  }

  err(ctx, "%s, invalid st22 quality: %s\n", __func__, value);
  return AVERROR(EINVAL);
}
