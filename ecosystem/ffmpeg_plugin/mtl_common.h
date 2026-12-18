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

#ifdef _WIN32
#include <ws2tcpip.h> /* inet_pton */
#else
#include <arpa/inet.h>
#endif
#include <inttypes.h>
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
#include "libavcodec/version.h"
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
#define NS_PER_S (1000000000ULL)
#endif

/* the range of ice_cfg_rl_burst_size(): ICE_MIN_BURST_SIZE_ALLOWED to 2047 KiB */
#define MTL_FFMPEG_RL_BURST_SIZE_MIN (64)
#define MTL_FFMPEG_RL_BURST_SIZE_MAX (2047 * 1024)

#define MTL_RX_DEV_ARGS                                                                    \
  {"p_port",           "mtl p port",  OFFSET(devArgs.port[MTL_PORT_P]),                    \
   AV_OPT_TYPE_STRING, {.str = NULL}, .flags = DEC},                                       \
      {"lcores",                                                                           \
       "mtl scheduler CPUs, for example 8-11",                                             \
       OFFSET(devArgs.lcores),                                                             \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = DEC},                                                                      \
      {"sch_session_quota",                                                                \
       "1080p59.94 streams per mtl scheduler, 0 for the lib default",                      \
       OFFSET(devArgs.sch_session_quota),                                                  \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       99,                                                                                 \
       DEC},                                                                               \
      {"dedicated_sys_lcore",                                                              \
       "run the mtl system tasks on a CPU of their own",                                   \
       OFFSET(devArgs.dedicated_sys_lcore),                                                \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       DEC},                                                                               \
      {"rxtx_simd_512",                                                                    \
       "let DPDK use 512-bit SIMD for the NIC bursts",                                     \
       OFFSET(devArgs.rxtx_simd_512),                                                      \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       DEC},                                                                               \
      {"nb_tx_desc",                                                                       \
       "descriptors of each NIC tx queue, 0 for the lib default",                          \
       OFFSET(devArgs.nb_tx_desc),                                                         \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       DEC},                                                                               \
      {"nb_rx_desc",                                                                       \
       "descriptors of each NIC rx queue, 0 for the lib default",                          \
       OFFSET(devArgs.nb_rx_desc),                                                         \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       DEC},                                                                               \
      {"stat_period",                                                                      \
       "seconds between two stat dumps, 0 for the lib default",                            \
       OFFSET(devArgs.stat_period),                                                        \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       DEC},                                                                               \
      {"video_migrate",                                                                    \
       "let mtl move a video session to another scheduler",                                \
       OFFSET(devArgs.video_migrate),                                                      \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 1},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       DEC},                                                                               \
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
      {"rl_burst_size",                                                                    \
       "RL burst size in bytes of an ice PF p_port, 0 for the NIC default",                \
       OFFSET(devArgs.rl_burst_size[MTL_PORT_P]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       MTL_FFMPEG_RL_BURST_SIZE_MAX,                                                       \
       DEC},                                                                               \
      {"r_rl_burst_size",                                                                  \
       "RL burst size in bytes of an ice PF r_port, 0 for the NIC default",                \
       OFFSET(devArgs.rl_burst_size[MTL_PORT_R]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       MTL_FFMPEG_RL_BURST_SIZE_MAX,                                                       \
       DEC},                                                                               \
      {"ptp_shared_memory",                                                                \
       "PTP time of the host PF from the ivshmem page, MTL_FLAG_PTP_SHARED_MEMORY",        \
       OFFSET(devArgs.ptp_shared_memory),                                                  \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       DEC},                                                                               \
      {"mac",                                                                              \
       "MAC address of p_port in place of the NIC address, aa:bb:cc:dd:ee:ff",             \
       OFFSET(devArgs.mac[MTL_PORT_P]),                                                    \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = DEC},                                                                      \
      {"r_mac",                                                                            \
       "MAC address of r_port in place of the NIC address, aa:bb:cc:dd:ee:ff",             \
       OFFSET(devArgs.mac[MTL_PORT_R]),                                                    \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = DEC},                                                                      \
      {"ptp_enable",                                                                       \
       "enable built-in MTL PTP client",                                                   \
       OFFSET(devArgs.ptp_enable),                                                         \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       DEC},                                                                               \
      {"ptp_pi",                                                                           \
       "use PI controller for built-in PTP (PF only)",                                     \
       OFFSET(devArgs.ptp_pi),                                                             \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       DEC},                                                                               \
      {"ptp_unicast",                                                                      \
       "use unicast address for PTP_DELAY_REQ message",                                    \
       OFFSET(devArgs.ptp_unicast),                                                        \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       DEC},                                                                               \
      {"phc2sys_enable",                                                                   \
       "steer the system clock to the built-in PTP time (needs ptp_enable)",               \
       OFFSET(devArgs.phc2sys_enable),                                                     \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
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
      {"p_rx_port",                                                                 \
       "device (BDF) of the session p port, one of the loaded ports",               \
       OFFSET(portArgs.port[MTL_SESSION_PORT_P]),                                   \
       AV_OPT_TYPE_STRING,                                                          \
       {.str = NULL},                                                               \
       .flags = DEC},                                                               \
      {"r_rx_port",                                                                 \
       "device (BDF) of the session r port, one of the loaded ports",               \
       OFFSET(portArgs.port[MTL_SESSION_PORT_R]),                                   \
       AV_OPT_TYPE_STRING,                                                          \
       {.str = NULL},                                                               \
       .flags = DEC},                                                               \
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
      {"rl_burst_size",                                                                    \
       "RL burst size in bytes of an ice PF p_port, 0 for the NIC default",                \
       OFFSET(devArgs.rl_burst_size[MTL_PORT_P]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       MTL_FFMPEG_RL_BURST_SIZE_MAX,                                                       \
       ENC},                                                                               \
      {"r_rl_burst_size",                                                                  \
       "RL burst size in bytes of an ice PF r_port, 0 for the NIC default",                \
       OFFSET(devArgs.rl_burst_size[MTL_PORT_R]),                                          \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       MTL_FFMPEG_RL_BURST_SIZE_MAX,                                                       \
       ENC},                                                                               \
      {"ptp_shared_memory",                                                                \
       "PTP time of the host PF from the ivshmem page, MTL_FLAG_PTP_SHARED_MEMORY",        \
       OFFSET(devArgs.ptp_shared_memory),                                                  \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       ENC},                                                                               \
      {"mac",                                                                              \
       "MAC address of p_port in place of the NIC address, aa:bb:cc:dd:ee:ff",             \
       OFFSET(devArgs.mac[MTL_PORT_P]),                                                    \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"r_mac",                                                                            \
       "MAC address of r_port in place of the NIC address, aa:bb:cc:dd:ee:ff",             \
       OFFSET(devArgs.mac[MTL_PORT_R]),                                                    \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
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
      {"lcores",                                                                           \
       "mtl scheduler CPUs, for example 8-11",                                             \
       OFFSET(devArgs.lcores),                                                             \
       AV_OPT_TYPE_STRING,                                                                 \
       {.str = NULL},                                                                      \
       .flags = ENC},                                                                      \
      {"sch_session_quota",                                                                \
       "1080p59.94 streams per mtl scheduler, 0 for the lib default",                      \
       OFFSET(devArgs.sch_session_quota),                                                  \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       99,                                                                                 \
       ENC},                                                                               \
      {"dedicated_sys_lcore",                                                              \
       "run the mtl system tasks on a CPU of their own",                                   \
       OFFSET(devArgs.dedicated_sys_lcore),                                                \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       ENC},                                                                               \
      {"rxtx_simd_512",                                                                    \
       "let DPDK use 512-bit SIMD for the NIC bursts",                                     \
       OFFSET(devArgs.rxtx_simd_512),                                                      \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       ENC},                                                                               \
      {"nb_tx_desc",                                                                       \
       "descriptors of each NIC tx queue, 0 for the lib default",                          \
       OFFSET(devArgs.nb_tx_desc),                                                         \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"nb_rx_desc",                                                                       \
       "descriptors of each NIC rx queue, 0 for the lib default",                          \
       OFFSET(devArgs.nb_rx_desc),                                                         \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"stat_period",                                                                      \
       "seconds between two stat dumps, 0 for the lib default",                            \
       OFFSET(devArgs.stat_period),                                                        \
       AV_OPT_TYPE_INT,                                                                    \
       {.i64 = 0},                                                                         \
       0,                                                                                  \
       UINT16_MAX,                                                                         \
       ENC},                                                                               \
      {"video_migrate",                                                                    \
       "let mtl move a video session to another scheduler",                                \
       OFFSET(devArgs.video_migrate),                                                      \
       AV_OPT_TYPE_BOOL,                                                                   \
       {.i64 = 1},                                                                         \
       0,                                                                                  \
       1,                                                                                  \
       ENC},                                                                               \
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
  /* the CPUs of the MTL scheduler threads, for example 8-11 */
  char* lcores;
  int ptp_enable;
  int phc2sys_enable;
  char* pacing_way;
  int ptp_pi;
  int ptp_unicast;
  /* in 1080p59.94 streams, as the RxTxApp option of this name */
  int sch_session_quota;
  int dedicated_sys_lcore;
  int rxtx_simd_512;
  int nb_tx_desc;
  int nb_rx_desc;
  int stat_period;
  int video_migrate;
  /* only for an ice PF: the iavf PMD of a VF rejects the devarg */
  int rl_burst_size[MTL_PORT_MAX];
  int ptp_shared_memory;
  char* mac[MTL_PORT_MAX];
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

typedef struct MtlLatencyStat {
  uint64_t period_start_ns;
  uint64_t frames;
  int64_t first_pkt_sum_ns;
  int64_t first_pkt_min_ns;
  int64_t first_pkt_max_ns;
  int64_t app_sum_ns;
  int64_t app_min_ns;
  int64_t app_max_ns;
} MtlLatencyStat;

enum st_fps framerate_to_st_fps(AVRational framerate);

/* The st20p RX session and its device, freed when the input and each frame out let go */
typedef struct MtlSt20pRxRef MtlSt20pRxRef;
MtlSt20pRxRef* mtl_st20p_rx_ref_new(mtl_handle dev, st20p_rx_handle rx);
/* A frame out holds the session until mtl_st20p_rx_frame_free() */
void mtl_st20p_rx_ref_hold(MtlSt20pRxRef* ref, struct st_frame* frame);
/* The free callback of av_buffer_create(); opaque is the held frame */
void mtl_st20p_rx_frame_free(void* opaque, uint8_t* data);
void mtl_st20p_rx_ref_close(MtlSt20pRxRef* ref);
AVRational mtl_st_fps_rational(enum st_fps fps);
/* The epoch of frame in TAI ns, its media clock unwrapped at now_ns; 0 if none */
uint64_t mtl_frame_epoch_ns(const struct st_frame* frame, uint64_t now_ns);
typedef struct MtlRxPts {
  int64_t last; /* -1 before the first frame */
  int64_t offset;
} MtlRxPts;
#define MTL_RX_PTS_INIT {-1, 0}
/* The pts of a frame in 1/fps: its epoch index, else last + 1; always > last */
int64_t mtl_rx_pts(MtlRxPts* state, uint64_t epoch_ns, AVRational fps);
/* The read_packet return of an input that got no frame in its block timeout: EIO, the
 * end of the input, or AVERROR_EXIT once FFmpeg wants to stop. */
int mtl_rx_no_frame(const AVIOInterruptCB* interrupt);
int mtl_st_frame_planes(const struct st_frame* frame, uint8_t* data[4], int linesize[4]);
/* Copy the planes of a decoded frame into the MTL frame; a one-plane MTL frame, as
 * YUV420CUSTOM8, gets them one after the other with no line padding */
int mtl_st_frame_copy_avframe(struct st_frame* frame, const uint8_t* const src_data[4],
                              const int src_linesize[4], enum AVPixelFormat pix_fmt,
                              int width, int height);
/* -numa_socket N of a session: force_numa_flag and socket N; -1 keeps the NIC socket */
void mtl_session_numa_socket(int numa_socket, uint32_t force_numa_flag, uint32_t* flags,
                             int* socket_id);
/* The first set rate of avg, codec and real, else 1/time_base if MTL supports it */
AVRational mtl_stream_framerate(AVRational avg, AVRational codec, AVRational real,
                                AVRational time_base);
#ifndef MTL_FFMPEG_UNIT_TEST
static inline AVRational mtl_tx_stream_framerate(const AVStream* st) {
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 11, 100)
  AVRational codec = st->codecpar->framerate;
#else
  AVRational codec = {0, 0};
#endif
  return mtl_stream_framerate(st->avg_frame_rate, codec, st->r_frame_rate, st->time_base);
}
#endif

void mtl_latency_stat_add(MtlLatencyStat* stat, const struct st_frame* frame,
                          uint64_t now_ns);
/* period_s 0 means the MTL default stat period */
bool mtl_latency_stat_due(const MtlLatencyStat* stat, uint64_t now_ns, int period_s);
void mtl_latency_stat_reset(MtlLatencyStat* stat, uint64_t now_ns);
int mtl_latency_stat_format(const MtlLatencyStat* stat, char* buf, size_t size);

mtl_handle mtl_dev_get(AVFormatContext* ctx, const struct StDevArgs* args, int* idx);
int mtl_instance_put(AVFormatContext* ctx, mtl_handle handle);

int mtl_parse_rx_port(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                      const StRxSessionPortArgs* args, struct st_rx_port* port);
int mtl_parse_tx_port(AVFormatContext* ctx, const struct StDevArgs* devArgs,
                      const StTxSessionPortArgs* args, struct st_tx_port* port);
int mtl_parse_st30_sample_rate(enum st30_sampling* sample_rate, int value);
int mtl_parse_st22_quality(AVFormatContext* ctx, const char* value,
                           enum st22_quality_mode* quality);
