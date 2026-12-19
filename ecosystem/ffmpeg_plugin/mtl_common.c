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

#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

static mtl_handle g_mtl_shared_handle = NULL;
static int g_mtl_ref_cnt;
static struct mtl_init_params g_mtl_shared_params;
static char g_mtl_shared_lcores[256];
static pthread_mutex_t g_mtl_lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;

#define MTL_FFMPEG_PTP_FLAGS                                           \
  (MTL_FLAG_PTP_ENABLE | MTL_FLAG_PTP_PI | MTL_FLAG_PTP_UNICAST_ADDR | \
   MTL_FLAG_PHC2SYS_ENABLE)

enum st_fps framerate_to_st_fps(AVRational framerate) {
  double fps = (double)framerate.num / (double)framerate.den;

  return st_frame_rate_to_st_fps(fps);
}

static bool mtl_rate_is_set(AVRational rate) {
  return (rate.num > 0) && (rate.den > 0);
}

AVRational mtl_stream_framerate(AVRational avg, AVRational codec, AVRational real,
                                AVRational time_base) {
  AVRational frame = {time_base.den, time_base.num};

  if (mtl_rate_is_set(avg)) return avg;
  if (mtl_rate_is_set(codec)) return codec;
  if (mtl_rate_is_set(real)) return real;
  if (mtl_rate_is_set(frame) && (framerate_to_st_fps(frame) != ST_FPS_MAX)) return frame;
  return (AVRational){0, 1};
}

struct MtlSt20pRxRef {
  atomic_int refs;
  mtl_handle dev;
  st20p_rx_handle rx;
};

MtlSt20pRxRef* mtl_st20p_rx_ref_new(mtl_handle dev, st20p_rx_handle rx) {
  MtlSt20pRxRef* ref = calloc(1, sizeof(*ref));

  if (!ref) return NULL;
  atomic_init(&ref->refs, 1);
  ref->dev = dev;
  ref->rx = rx;
  return ref;
}

static void mtl_st20p_rx_ref_put(MtlSt20pRxRef* ref) {
  if (atomic_fetch_sub_explicit(&ref->refs, 1, memory_order_acq_rel) != 1) return;
  st20p_rx_free(ref->rx);
  mtl_instance_put(NULL, ref->dev);
  free(ref);
}

void mtl_st20p_rx_ref_hold(MtlSt20pRxRef* ref, struct st_frame* frame) {
  atomic_fetch_add_explicit(&ref->refs, 1, memory_order_relaxed);
  frame->opaque = ref;
}

/* NOLINTNEXTLINE(readability-non-const-parameter): av_buffer_create() type */
void mtl_st20p_rx_frame_free(void* opaque, uint8_t* data) {
  struct st_frame* frame = opaque;
  MtlSt20pRxRef* ref = frame->opaque;

  (void)data;
  st20p_rx_put_frame(ref->rx, frame);
  mtl_st20p_rx_ref_put(ref);
}

void mtl_st20p_rx_ref_close(MtlSt20pRxRef* ref) {
  mtl_st20p_rx_ref_put(ref);
}

int mtl_st_frame_planes(const struct st_frame* frame, uint8_t* data[4], int linesize[4]) {
  int planes = st_frame_fmt_planes(frame->fmt);

  for (int i = 0; i < 4; i++) {
    data[i] = NULL;
    linesize[i] = 0;
    if ((i >= planes) || (i >= ST_MAX_PLANES)) continue;
    if (frame->linesize[i] > INT_MAX) return AVERROR(EINVAL);
    data[i] = frame->addr[i];
    linesize[i] = (int)frame->linesize[i];
  }
  return 0;
}

int mtl_st_frame_copy_avframe(struct st_frame* frame, const uint8_t* const src_data[4],
                              const int src_linesize[4], enum AVPixelFormat pix_fmt,
                              int width, int height) {
  uint8_t* data[4];
  int linesize[4];
  int ret;

  /* one MTL plane for planar pixels: the planes one after the other, as in a packet */
  if (st_frame_fmt_planes(frame->fmt) < av_pix_fmt_count_planes(pix_fmt)) {
    if (frame->data_size > INT_MAX) return AVERROR(EINVAL);
    ret = av_image_copy_to_buffer(frame->addr[0], (int)frame->data_size, src_data,
                                  src_linesize, pix_fmt, width, height, 1);
    return ret < 0 ? ret : 0;
  }
  if (mtl_st_frame_planes(frame, data, linesize) < 0) return AVERROR(EINVAL);
  av_image_copy(data, linesize, (const uint8_t**)src_data, src_linesize, pix_fmt, width,
                height);
  return 0;
}

void mtl_session_numa_socket(int numa_socket, uint32_t force_numa_flag, uint32_t* flags,
                             int* socket_id) {
  if (numa_socket < 0) return;
  *flags |= force_numa_flag;
  *socket_id = numa_socket;
}

AVRational mtl_st_fps_rational(enum st_fps fps) {
  switch (fps) {
    case ST_FPS_P59_94:
      return (AVRational){60000, 1001};
    case ST_FPS_P50:
      return (AVRational){50, 1};
    case ST_FPS_P29_97:
      return (AVRational){30000, 1001};
    case ST_FPS_P25:
      return (AVRational){25, 1};
    case ST_FPS_P119_88:
      return (AVRational){120000, 1001};
    case ST_FPS_P120:
      return (AVRational){120, 1};
    case ST_FPS_P100:
      return (AVRational){100, 1};
    case ST_FPS_P60:
      return (AVRational){60, 1};
    case ST_FPS_P30:
      return (AVRational){30, 1};
    case ST_FPS_P24:
      return (AVRational){24, 1};
    case ST_FPS_P23_98:
      return (AVRational){24000, 1001};
    default:
      return (AVRational){0, 1};
  }
}

uint64_t mtl_frame_epoch_ns(const struct st_frame* frame, uint64_t now_ns) {
  if (!frame->timestamp) return 0;
  if (frame->tfmt == ST10_TIMESTAMP_FMT_TAI) return frame->timestamp;
  return st10_media_clk_to_tai(now_ns, (uint32_t)frame->timestamp,
                               ST10_VIDEO_SAMPLING_RATE_90K);
}

int mtl_rx_no_frame(const AVIOInterruptCB* interrupt) {
  if (interrupt && interrupt->callback && interrupt->callback(interrupt->opaque))
    return AVERROR_EXIT;
  return AVERROR(EIO);
}

int64_t mtl_rx_pts(MtlRxPts* state, uint64_t epoch_ns, AVRational fps) {
  int64_t pts = state->last + 1;

  if (epoch_ns && (fps.num > 0) && (fps.den > 0)) {
    /* round(epoch_ns * num / (den * 1e9)), split at the second so it cannot overflow */
    uint64_t sec_frames = epoch_ns / NS_PER_S * (uint64_t)fps.num;
    uint64_t div = (uint64_t)fps.den * NS_PER_S;
    uint64_t rest = sec_frames % fps.den * NS_PER_S + epoch_ns % NS_PER_S * fps.num;
    int64_t epoch = (int64_t)(sec_frames / fps.den + (rest + div / 2) / div);
    int64_t one_second = (fps.num + fps.den - 1) / fps.den;
    /* a longer gap is an outage: the CLI would send a frame for each pts of it */
    if (state->last >= 0 && epoch - state->offset - state->last > one_second)
      state->offset = epoch - state->last - 1;
    if (epoch - state->offset > state->last) pts = epoch - state->offset;
  }
  state->last = pts;
  return pts;
}

#ifdef CLOCK_TAI
#define MTL_FFMPEG_TAI_CLOCK CLOCK_TAI
#else
/* Windows has no TAI clock: take UTC */
#define MTL_FFMPEG_TAI_CLOCK CLOCK_REALTIME
#endif

static uint64_t mtl_get_tai_time(void* priv) {
  struct timespec ts;

  (void)priv;
  if (clock_gettime(MTL_FFMPEG_TAI_CLOCK, &ts) < 0) return 0;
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

static int mtl_hex_digit(char c) {
  if (isdigit((unsigned char)c)) return c - '0';
  if (isxdigit((unsigned char)c)) return tolower((unsigned char)c) - 'a' + 10;
  return -1;
}

/* six octets of two hex digits, with a colon between each two */
static int mtl_parse_mac(const char* text, uint8_t mac[MTL_MAC_ADDR_LEN]) {
  if (strlen(text) != MTL_MAC_ADDR_LEN * 3 - 1) return AVERROR(EINVAL);
  for (int i = 0; i < MTL_MAC_ADDR_LEN; i++) {
    const char* octet = &text[(size_t)i * 3];
    int hi = mtl_hex_digit(octet[0]);
    int lo = mtl_hex_digit(octet[1]);
    if ((hi < 0) || (lo < 0)) return AVERROR(EINVAL);
    if ((i < MTL_MAC_ADDR_LEN - 1) && (octet[2] != ':')) return AVERROR(EINVAL);
    mac[i] = (uint8_t)(hi << 4 | lo);
  }
  return 0;
}

static int mtl_dev_build_params(AVFormatContext* ctx, const struct StDevArgs* args,
                                struct mtl_init_params* p) {
  memset(p, 0, sizeof(*p));

  if (args->ptp_enable && args->ptp_shared_memory) {
    err(ctx,
        "%s, ptp_shared_memory takes the PTP time of the host, not with ptp_enable\n",
        __func__);
    return AVERROR(EINVAL);
  }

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
    int burst = args->rl_burst_size[i];
    if (burst &&
        (burst < MTL_FFMPEG_RL_BURST_SIZE_MIN || burst > MTL_FFMPEG_RL_BURST_SIZE_MAX)) {
      err(ctx, "%s, rl_burst_size %d on port %d is not 0 or %d to %d\n", __func__, burst,
          i, MTL_FFMPEG_RL_BURST_SIZE_MIN, MTL_FFMPEG_RL_BURST_SIZE_MAX);
      return AVERROR(EINVAL);
    }
    p->tx_queues_cnt[port] = args->tx_queues_cnt[i];
    p->rx_queues_cnt[port] = args->rx_queues_cnt[i];
    p->port_params[port].rl_burst_size = (uint32_t)burst;
    if (args->mac[i] && mtl_parse_mac(args->mac[i], p->port_params[port].mac_addr) < 0) {
      err(ctx, "%s, mac %s on port %d is not aa:bb:cc:dd:ee:ff\n", __func__, args->mac[i],
          i);
      return AVERROR(EINVAL);
    }
    p->num_ports++;
  }

  if (args->video_migrate)
    p->flags |= MTL_FLAG_TX_VIDEO_MIGRATE | MTL_FLAG_RX_VIDEO_MIGRATE;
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
  } else if (args->ptp_shared_memory) {
    p->flags |= MTL_FLAG_PTP_SHARED_MEMORY;
  } else {
    p->ptp_get_time_fn = mtl_get_tai_time;
  }

  if (args->lcores) {
    if (strlen(args->lcores) >= sizeof(g_mtl_shared_lcores)) {
      err(ctx, "%s, lcores list is too long\n", __func__);
      return AVERROR(EINVAL);
    }
    p->lcores = args->lcores;
  }
  if (args->dma_auto) p->flags |= MTL_FLAG_DMA_AUTO;
  if (args->dedicated_sys_lcore) p->flags |= MTL_FLAG_DEDICATED_SYS_LCORE;
  if (args->rxtx_simd_512) p->flags |= MTL_FLAG_RXTX_SIMD_512;
  if (args->sch_session_quota)
    p->data_quota_mbs_per_sch =
        args->sch_session_quota * st20_1080p59_yuv422_10bit_bandwidth_mps();
  p->nb_tx_desc = args->nb_tx_desc;
  p->nb_rx_desc = args->nb_rx_desc;
  p->dump_period_s = args->stat_period;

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

#define MTL_FFMPEG_STAT_PERIOD_S_DEFAULT (10)

static void mtl_latency_sample(int64_t ns, uint64_t frames, int64_t* sum, int64_t* min,
                               int64_t* max) {
  *sum += ns;
  if (!frames || ns < *min) *min = ns;
  if (!frames || ns > *max) *max = ns;
}

void mtl_latency_stat_add(MtlLatencyStat* stat, const struct st_frame* frame,
                          uint64_t now_ns) {
  uint64_t epoch_ns;

  if (!stat->period_start_ns) stat->period_start_ns = now_ns;
  if (!frame->receive_timestamp) return;
  epoch_ns = mtl_frame_epoch_ns(frame, now_ns);
  if (!epoch_ns) return;

  mtl_latency_sample((int64_t)(frame->receive_timestamp - epoch_ns), stat->frames,
                     &stat->first_pkt_sum_ns, &stat->first_pkt_min_ns,
                     &stat->first_pkt_max_ns);
  mtl_latency_sample((int64_t)(now_ns - epoch_ns), stat->frames, &stat->app_sum_ns,
                     &stat->app_min_ns, &stat->app_max_ns);
  stat->frames++;
}

bool mtl_latency_stat_due(const MtlLatencyStat* stat, uint64_t now_ns, int period_s) {
  uint64_t period_ns =
      (uint64_t)(period_s ? period_s : MTL_FFMPEG_STAT_PERIOD_S_DEFAULT) * NS_PER_S;

  return now_ns - stat->period_start_ns >= period_ns;
}

void mtl_latency_stat_reset(MtlLatencyStat* stat, uint64_t now_ns) {
  memset(stat, 0, sizeof(*stat));
  stat->period_start_ns = now_ns;
}

int mtl_latency_stat_format(const MtlLatencyStat* stat, char* buf, size_t size) {
  int64_t frames = stat->frames ? (int64_t)stat->frames : 1;

  return snprintf(
      buf, size,
      "latency frames %" PRIu64 " first_pkt avg %" PRId64 " min %" PRId64 " max %" PRId64
      " us, app avg %" PRId64 " min %" PRId64 " max %" PRId64 " us",
      stat->frames, stat->first_pkt_sum_ns / frames / 1000, stat->first_pkt_min_ns / 1000,
      stat->first_pkt_max_ns / 1000, stat->app_sum_ns / frames / 1000,
      stat->app_min_ns / 1000, stat->app_max_ns / 1000);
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
        (requested->rx_queues_cnt[i] != active->rx_queues_cnt[j]) ||
        (requested->port_params[i].rl_burst_size !=
         active->port_params[j].rl_burst_size) ||
        memcmp(requested->port_params[i].mac_addr, active->port_params[j].mac_addr,
               MTL_MAC_ADDR_LEN))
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

  if (!requested->lcores != !active->lcores) return false;
  if (requested->lcores && strcmp(requested->lcores, active->lcores)) return false;
  requested_resources.lcores = NULL;
  active_resources.lcores = NULL;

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
  memcpy(requested_resources.port_params, active->port_params,
         sizeof(active->port_params));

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
  if (p.lcores) {
    snprintf(g_mtl_shared_lcores, sizeof(g_mtl_shared_lcores), "%s", p.lcores);
    g_mtl_shared_params.lcores = g_mtl_shared_lcores;
  }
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

static bool mtl_dev_args_have_port(const struct StDevArgs* devArgs, const char* port) {
  for (int i = 0; i < MTL_PORT_MAX; i++) {
    if (devArgs->port[i] && !strcmp(devArgs->port[i], port)) return true;
  }
  return false;
}

/* dir is "tx" or "rx", as in the option names p_tx_port and r_rx_ip */
static int mtl_check_session_ports(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                                   char* const ports[MTL_SESSION_PORT_MAX],
                                   const char* r_ip, const char* dir) {
  static const char* const port_options[MTL_SESSION_PORT_MAX] = {"p", "r"};

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    if (ports[i] && !mtl_dev_args_have_port(devArgs, ports[i])) {
      err(ctx, "%s, %s_%s_port %s is not a loaded device port\n", __func__,
          port_options[i], dir, ports[i]);
      return AVERROR(EINVAL);
    }
  }
  if (ports[MTL_SESSION_PORT_P] && r_ip && !ports[MTL_SESSION_PORT_R]) {
    err(ctx, "%s, p_%s_port with r_%s_ip needs r_%s_port\n", __func__, dir, dir, dir);
    return AVERROR(EINVAL);
  }
  if (ports[MTL_SESSION_PORT_R] && !r_ip) {
    err(ctx, "%s, r_%s_port needs r_%s_ip\n", __func__, dir, dir);
    return AVERROR(EINVAL);
  }
  return 0;
}

int mtl_parse_rx_port(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                      const StRxSessionPortArgs* args, struct st_rx_port* port) {
  int dev_port_idx = 0;
  int ret = mtl_check_session_ports(ctx, devArgs, args->port,
                                    args->sip[MTL_SESSION_PORT_R], "rx");

  if (ret < 0) return ret;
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
  if ((port->num_port > 1) &&
      !strcmp(port->port[MTL_SESSION_PORT_P], port->port[MTL_SESSION_PORT_R])) {
    err(ctx, "%s, p and r session port are both %s\n", __func__,
        port->port[MTL_SESSION_PORT_P]);
    return AVERROR(EINVAL);
  }

  return 0;
}

int mtl_parse_tx_port(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                      const StTxSessionPortArgs* args, struct st_tx_port* port) {
  int dev_port_idx = 0;
  int ret = mtl_check_session_ports(ctx, devArgs, args->port,
                                    args->dip[MTL_SESSION_PORT_R], "tx");

  if (ret < 0) return ret;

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
