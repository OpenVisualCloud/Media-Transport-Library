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

#include <arpa/inet.h>
#include <mtl/st30_api.h>
#include <mtl/st_pipeline_api.h>

#ifndef MTL_FFMPEG_UNIT_TEST
// clang-format off
/* MTL FFMPEG version */
#include "libavdevice/version.h"
#if LIBAVDEVICE_VERSION_MAJOR <= 58
#define MTL_FFMPEG_4_4
#elif LIBAVDEVICE_VERSION_MAJOR <= 60
#define MTL_FFMPEG_6_1
#else
#define MTL_FFMPEG_7_0
#endif
// clang-format on

#include "libavcodec/codec_desc.h"
#include "libavformat/avformat.h"
#include "libavformat/internal.h"
#if (defined(MTL_FFMPEG_6_1) || defined(MTL_FFMPEG_7_0))
#include "libavformat/mux.h"
#endif
#ifdef MTL_FFMPEG_7_0
#include "libavformat/demux.h"
#endif
#include "libavutil/common.h"
#include "libavutil/imgutils.h"
#include "libavutil/log.h"
#include "libavutil/opt.h"
#include "libavutil/pixdesc.h"
#include "libavutil/rational.h"
#endif

/* log define */
#ifdef DEBUG
#define dbg(ctx, ...)                       \
  do {                                      \
    av_log(ctx, AV_LOG_DEBUG, __VA_ARGS__); \
  } while (0)
#else
#define dbg(ctx, ...) \
  do {                \
  } while (0)
#endif
#define info(ctx, ...)                     \
  do {                                     \
    av_log(ctx, AV_LOG_INFO, __VA_ARGS__); \
  } while (0)
#define warn(ctx, ...)                        \
  do {                                        \
    av_log(ctx, AV_LOG_WARNING, __VA_ARGS__); \
  } while (0)
#define err(ctx, ...)                       \
  do {                                      \
    av_log(ctx, AV_LOG_ERROR, __VA_ARGS__); \
  } while (0)

#ifndef NS_PER_MS
#define NS_PER_MS (1000 * 1000)
#endif

#ifndef NS_PER_S
#define NS_PER_S (1000 * NS_PER_MS)
#endif

#define MTL_RX_DEV_ARGS                                                                    \
  {"p_port",           "mtl p port",  OFFSET(devArgs.port[MTL_PORT_P]),                    \
   AV_OPT_TYPE_STRING, {.str = NULL}, .flags = DEC},                                       \
      {"r_port",           "mtl r port",  OFFSET(devArgs.port[MTL_PORT_R]),                \
       AV_OPT_TYPE_STRING, {.str = NULL}, .flags = DEC},                                   \
      {"p_sip",       "mtl local ip", OFFSET(devArgs.sip[MTL_PORT_P]), AV_OPT_TYPE_STRING, \
       {.str = NULL}, .flags = DEC},                                                       \
      {"r_sip",                                                                            \
       "mtl local r ip",                                                                   \
       OFFSET(devArgs.sip[MTL_PORT_R]),                                                    \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = DEC},                                                                      \
      {"dma_dev",          "mtl dma dev", OFFSET(devArgs.dma_dev),                         \
       AV_OPT_TYPE_STRING, {.str = NULL}, .flags = DEC},                                   \
      {"dma_auto",                                                                         \
       "probe the DMA devices on the NUMA node of the ports",                              \
       OFFSET(devArgs.dma_auto),                                                           \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       DEC},                                                                               \
      {"r_rx_queues",                                                                      \
       "mtl r_port device amount of rx queues",                                            \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_R]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       DEC},                                                                               \
      {"r_tx_queues",                                                                      \
       "mtl r_port device amount of tx queues",                                            \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_R]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       DEC},                                                                               \
      {"rx_queues",                                                                        \
       "mtl device amount of rx queues",                                                   \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_P]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       DEC},                                                                               \
      {"tx_queues",                                                                        \
       "mtl device amount of tx queues",                                                   \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_P]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       DEC},                                                                               \
  {                                                                                        \
    "pacing_way", "set packet pacing way", OFFSET(devArgs.pacing_way),                     \
        AV_OPT_TYPE_STRING, {.str = NULL}, .flags = DEC                                    \
  }

#define MTL_RX_PORT_ARGS                                                            \
  {"p_rx_ip",          "p rx ip",     OFFSET(portArgs.sip[MTL_SESSION_PORT_P]),     \
   AV_OPT_TYPE_STRING, {.str = NULL}, .flags = DEC},                                \
      {"r_rx_ip",          "r rx ip",     OFFSET(portArgs.sip[MTL_SESSION_PORT_R]), \
       AV_OPT_TYPE_STRING, {.str = NULL}, .flags = DEC},                            \
      {"udp_port",                                                                  \
       "UDP port",                                                                  \
       OFFSET(portArgs.udp_port),                                                   \
       AV_OPT_TYPE_INT,                                                             \
       {.i64 = 20000},                                                              \
       -1,                                                                          \
       INT_MAX,                                                                     \
       DEC},                                                                        \
  {                                                                                 \
    "payload_type", "payload type", OFFSET(portArgs.payload_type), AV_OPT_TYPE_INT, \
        {.i64 = 112}, -1, INT_MAX, DEC                                              \
  }

#define MTL_TX_DEV_ARGS                                                                    \
  {"p_port",           "mtl p port",  OFFSET(devArgs.port[MTL_PORT_P]),                    \
   AV_OPT_TYPE_STRING, {.str = NULL}, .flags = ENC},                                       \
      {"r_port",           "mtl r port",  OFFSET(devArgs.port[MTL_PORT_R]),                \
       AV_OPT_TYPE_STRING, {.str = NULL}, .flags = ENC},                                   \
      {"p_sip",       "mtl local ip", OFFSET(devArgs.sip[MTL_PORT_P]), AV_OPT_TYPE_STRING, \
       {.str = NULL}, .flags = ENC},                                                       \
      {"r_sip",                                                                            \
       "mtl local r ip",                                                                   \
       OFFSET(devArgs.sip[MTL_PORT_R]),                                                    \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"p2_port",                                                                          \
       "mtl port 2 (additional NIC)",                                                      \
       OFFSET(devArgs.port[MTL_PORT_2]),                                                   \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"p2_sip",           "mtl port 2 local ip", OFFSET(devArgs.sip[MTL_PORT_2]),         \
       AV_OPT_TYPE_STRING, {.str = NULL},         .flags = ENC},                           \
      {"p3_port",                                                                          \
       "mtl port 3 (additional NIC)",                                                      \
       OFFSET(devArgs.port[MTL_PORT_3]),                                                   \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"p3_sip",           "mtl port 3 local ip", OFFSET(devArgs.sip[MTL_PORT_3]),         \
       AV_OPT_TYPE_STRING, {.str = NULL},         .flags = ENC},                           \
      {"p4_port",                                                                          \
       "mtl port 4 (additional NIC)",                                                      \
       OFFSET(devArgs.port[MTL_PORT_4]),                                                   \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"p4_sip",           "mtl port 4 local ip", OFFSET(devArgs.sip[MTL_PORT_4]),         \
       AV_OPT_TYPE_STRING, {.str = NULL},         .flags = ENC},                           \
      {"p5_port",                                                                          \
       "mtl port 5 (additional NIC)",                                                      \
       OFFSET(devArgs.port[MTL_PORT_5]),                                                   \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"p5_sip",           "mtl port 5 local ip", OFFSET(devArgs.sip[MTL_PORT_5]),         \
       AV_OPT_TYPE_STRING, {.str = NULL},         .flags = ENC},                           \
      {"p6_port",                                                                          \
       "mtl port 6 (additional NIC)",                                                      \
       OFFSET(devArgs.port[MTL_PORT_6]),                                                   \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"p6_sip",           "mtl port 6 local ip", OFFSET(devArgs.sip[MTL_PORT_6]),         \
       AV_OPT_TYPE_STRING, {.str = NULL},         .flags = ENC},                           \
      {"p7_port",                                                                          \
       "mtl port 7 (additional NIC)",                                                      \
       OFFSET(devArgs.port[MTL_PORT_7]),                                                   \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"p7_sip",           "mtl port 7 local ip", OFFSET(devArgs.sip[MTL_PORT_7]),         \
       AV_OPT_TYPE_STRING, {.str = NULL},         .flags = ENC},                           \
      {"p2_tx_queues",                                                                     \
       "mtl port 2 amount of tx queues",                                                   \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_2]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p2_rx_queues",                                                                     \
       "mtl port 2 amount of rx queues",                                                   \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_2]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p3_tx_queues",                                                                     \
       "mtl port 3 amount of tx queues",                                                   \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_3]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p3_rx_queues",                                                                     \
       "mtl port 3 amount of rx queues",                                                   \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_3]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p4_tx_queues",                                                                     \
       "mtl port 4 amount of tx queues",                                                   \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_4]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p4_rx_queues",                                                                     \
       "mtl port 4 amount of rx queues",                                                   \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_4]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p5_tx_queues",                                                                     \
       "mtl port 5 amount of tx queues",                                                   \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_5]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p5_rx_queues",                                                                     \
       "mtl port 5 amount of rx queues",                                                   \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_5]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p6_tx_queues",                                                                     \
       "mtl port 6 amount of tx queues",                                                   \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_6]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p6_rx_queues",                                                                     \
       "mtl port 6 amount of rx queues",                                                   \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_6]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p7_tx_queues",                                                                     \
       "mtl port 7 amount of tx queues",                                                   \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_7]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"p7_rx_queues",                                                                     \
       "mtl port 7 amount of rx queues",                                                   \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_7]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"dma_dev",          "mtl dma dev", OFFSET(devArgs.dma_dev),                         \
       AV_OPT_TYPE_STRING, {.str = NULL}, .flags = ENC},                                   \
      {"dma_auto",                                                                         \
       "probe the DMA devices on the NUMA node of the ports",                              \
       OFFSET(devArgs.dma_auto),                                                           \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       ENC},                                                                               \
      {"r_rx_queues",                                                                      \
       "mtl r_port device amount of rx queues",                                            \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_R]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"r_tx_queues",                                                                      \
       "mtl r_port device amount of tx queues",                                            \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_R]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"rx_queues",                                                                        \
       "mtl device amount of rx queues",                                                   \
       OFFSET(devArgs.rx_queues_cnt[MTL_PORT_P]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"tx_queues",                                                                        \
       "mtl device amount of tx queues",                                                   \
       OFFSET(devArgs.tx_queues_cnt[MTL_PORT_P]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 16},                                                                        \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"ptp_enable",                                                                       \
       "enable built-in MTL PTP client",                                                   \
       OFFSET(devArgs.ptp_enable),                                                         \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       ENC},                                                                               \
      {"phc2sys_enable",                                                                   \
       "steer the system clock to the built-in PTP time (needs ptp_enable)",               \
       OFFSET(devArgs.phc2sys_enable),                                                     \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       ENC},                                                                               \
      {"pacing_way",       "set packet pacing way", OFFSET(devArgs.pacing_way),            \
       AV_OPT_TYPE_STRING, {.str = NULL},           .flags = ENC},                         \
      {"ptp_pi",                                                                           \
       "use PI controller for built-in PTP (PF only)",                                     \
       OFFSET(devArgs.ptp_pi),                                                             \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       ENC},                                                                               \
  {                                                                                        \
    "ptp_unicast", "use unicast address for PTP_DELAY_REQ message",                        \
        OFFSET(devArgs.ptp_unicast), AV_OPT_TYPE_BOOL, {.i64 = 0}, 0, 1, ENC               \
  }

#define MTL_TX_PORT_ARGS                                                            \
  {"p_tx_ip",          "p tx ip",     OFFSET(portArgs.dip[MTL_SESSION_PORT_P]),     \
   AV_OPT_TYPE_STRING, {.str = NULL}, .flags = ENC},                                \
      {"r_tx_ip",          "r tx ip",     OFFSET(portArgs.dip[MTL_SESSION_PORT_R]), \
       AV_OPT_TYPE_STRING, {.str = NULL}, .flags = ENC},                            \
      {"p_tx_port",                                                                 \
       "device (BDF) of the session p port, one of the loaded ports",               \
       OFFSET(portArgs.port[MTL_SESSION_PORT_P]),                                   \
       AV_OPT_TYPE_STRING,                                                          \
       {.str = NULL},                                                               \
       .flags = ENC},                                                               \
      {"r_tx_port",                                                                 \
       "device (BDF) of the session r port, one of the loaded ports",               \
       OFFSET(portArgs.port[MTL_SESSION_PORT_R]),                                   \
       AV_OPT_TYPE_STRING,                                                          \
       {.str = NULL},                                                               \
       .flags = ENC},                                                               \
      {"udp_port",                                                                  \
       "UDP port",                                                                  \
       OFFSET(portArgs.udp_port),                                                   \
       AV_OPT_TYPE_INT,                                                             \
       {.i64 = 20000},                                                              \
       -1,                                                                          \
       INT_MAX,                                                                     \
       ENC},                                                                        \
  {                                                                                 \
    "payload_type", "payload type", OFFSET(portArgs.payload_type), AV_OPT_TYPE_INT, \
        {.i64 = 112}, -1, INT_MAX, ENC                                              \
  }

typedef struct StDevArgs {
  char* port[MTL_PORT_MAX];
  char* sip[MTL_PORT_MAX];
  int tx_queues_cnt[MTL_PORT_MAX];
  int rx_queues_cnt[MTL_PORT_MAX];
  char* dma_dev;
  int dma_auto;
  int ptp_enable;
  int phc2sys_enable;
  char* pacing_way;
  int ptp_pi;
  int ptp_unicast;
} StDevArgs;

typedef struct StTxSessionPortArgs {
  char* dip[MTL_SESSION_PORT_MAX];
  char* port[MTL_SESSION_PORT_MAX];
  int udp_port;
  int payload_type;
} StTxSessionPortArgs;

typedef struct StRxSessionPortArgs {
  char* sip[MTL_SESSION_PORT_MAX];
  char* port[MTL_SESSION_PORT_MAX];
  int udp_port;
  int payload_type;
} StRxSessionPortArgs;

typedef struct StFpsDecs {
  enum st_fps st_fps;
  unsigned int min;
  unsigned int max;
} StFpsDecs;

enum st_fps framerate_to_st_fps(AVRational framerate);

mtl_handle mtl_dev_get(AVFormatContext* ctx, const struct StDevArgs* args, int* idx);
int mtl_instance_put(AVFormatContext* ctx, mtl_handle handle);

int mtl_parse_rx_port(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                      const StRxSessionPortArgs* args, struct st_rx_port* port);
int mtl_parse_tx_port(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                      const StTxSessionPortArgs* args, struct st_tx_port* port);
int mtl_parse_st30_sample_rate(enum st30_sampling* sample_rate, int value);
int mtl_parse_st22_quality(AVFormatContext* ctx, const char* value,
                           enum st22_quality_mode* quality);
