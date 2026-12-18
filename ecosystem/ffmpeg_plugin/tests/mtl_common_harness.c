/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "mtl_common_harness.h"

#include <limits.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>

static int ut_ffmpeg_lifecycle_mutex_lock(pthread_mutex_t* mutex);

#define MTL_FFMPEG_UNIT_TEST
#define pthread_mutex_lock ut_ffmpeg_lifecycle_mutex_lock
#define clock_gettime ut_ffmpeg_clock_gettime
#include "../mtl_common.c"
#undef clock_gettime
#undef pthread_mutex_lock

/* The layouts of the test's FfmpegOptionContext and FfmpegRxOptionContext */
struct FfmpegOptionContext {
  StDevArgs devArgs;
  StTxSessionPortArgs portArgs;
};

struct FfmpegRxOptionContext {
  StDevArgs devArgs;
  StRxSessionPortArgs portArgs;
};

/* As in the plugin, each table sees only its own direction flag */
#define OFFSET(field) offsetof(struct FfmpegOptionContext, field)
#define ENC UT_FFMPEG_ENC_FLAG
const AVOption ut_ffmpeg_tx_options[] = {MTL_TX_DEV_ARGS, MTL_TX_PORT_ARGS};
const size_t ut_ffmpeg_tx_options_cnt = MTL_ARRAY_SIZE(ut_ffmpeg_tx_options);
#undef ENC
#undef OFFSET
#define OFFSET(field) offsetof(struct FfmpegRxOptionContext, field)
#define DEC UT_FFMPEG_DEC_FLAG
const AVOption ut_ffmpeg_rx_options[] = {MTL_RX_DEV_ARGS, MTL_RX_PORT_ARGS};
const size_t ut_ffmpeg_rx_options_cnt = MTL_ARRAY_SIZE(ut_ffmpeg_rx_options);
#undef DEC
#undef OFFSET

static struct mtl_init_params ut_init_params;
static int ut_init_calls;
static int ut_uninit_calls;
static int ut_lifecycle_lock_calls;
static mtl_handle ut_handle = (mtl_handle)(uintptr_t)1;
static pthread_mutex_t ut_init_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ut_init_cond;
static bool ut_block_init;
static bool ut_release_init;
static pthread_mutex_t ut_rx_mutex = PTHREAD_MUTEX_INITIALIZER;
static int ut_rx_put_calls;
static int ut_rx_free_calls;
static int ut_rx_puts_before_free;
static st20p_rx_handle ut_rx_freed;
static uint64_t ut_media_clk_tai;
static int ut_media_clk_calls;
static uint64_t ut_media_clk_anchor;
static uint32_t ut_media_clk_ts;
static uint32_t ut_media_clk_rate;

/* Once, before any harness thread: re-initializing a live condvar is undefined.
 * The timed waits below take their deadline from CLOCK_MONOTONIC. */
__attribute__((constructor)) static void ut_ffmpeg_cond_init(void) {
  pthread_condattr_t attr;

  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  pthread_cond_init(&ut_init_cond, &attr);
  pthread_condattr_destroy(&attr);
}

static int ut_ffmpeg_lifecycle_mutex_lock(pthread_mutex_t* mutex) {
  pthread_mutex_lock(&ut_init_mutex);
  ut_lifecycle_lock_calls++;
  pthread_cond_broadcast(&ut_init_cond);
  pthread_mutex_unlock(&ut_init_mutex);
  return pthread_mutex_lock(mutex);
}

void av_log(void* avcl, int level, const char* fmt, ...) {
  (void)avcl;
  (void)level;
  (void)fmt;
}

mtl_handle mtl_init(struct mtl_init_params* p) {
  pthread_mutex_lock(&ut_init_mutex);
  ut_init_params = *p;
  ut_init_calls++;
  pthread_cond_broadcast(&ut_init_cond);
  while (ut_block_init && !ut_release_init && (ut_init_calls == 1))
    pthread_cond_wait(&ut_init_cond, &ut_init_mutex);
  pthread_mutex_unlock(&ut_init_mutex);
  return ut_handle;
}

int mtl_uninit(mtl_handle handle) {
  pthread_mutex_lock(&ut_init_mutex);
  if (handle == ut_handle) ut_uninit_calls++;
  pthread_mutex_unlock(&ut_init_mutex);
  return 0;
}

enum mtl_pmd_type mtl_pmd_by_port_name(const char* port) {
  (void)port;
  return MTL_PMD_DPDK_USER;
}

enum st_fps st_frame_rate_to_st_fps(double framerate) {
  if ((framerate > 29.96) && (framerate < 29.98)) return ST_FPS_P29_97;
  if ((framerate > 59.93) && (framerate < 59.95)) return ST_FPS_P59_94;
  return ST_FPS_MAX;
}

uint64_t st10_media_clk_to_tai(uint64_t anchor_tai_ns, uint32_t media_ts,
                               uint32_t sampling_rate) {
  ut_media_clk_calls++;
  ut_media_clk_anchor = anchor_tai_ns;
  ut_media_clk_ts = media_ts;
  ut_media_clk_rate = sampling_rate;
  return ut_media_clk_tai;
}

int st20p_rx_put_frame(st20p_rx_handle handle, struct st_frame* frame) {
  (void)handle;
  (void)frame;
  pthread_mutex_lock(&ut_rx_mutex);
  ut_rx_put_calls++;
  pthread_mutex_unlock(&ut_rx_mutex);
  return 0;
}

int st20p_rx_free(st20p_rx_handle handle) {
  pthread_mutex_lock(&ut_rx_mutex);
  if (!ut_rx_free_calls) ut_rx_puts_before_free = ut_rx_put_calls;
  ut_rx_free_calls++;
  ut_rx_freed = handle;
  pthread_mutex_unlock(&ut_rx_mutex);
  return 0;
}

static UtFfmpegImageCopy ut_image_copy;
static UtFfmpegImageCopy ut_image_copy_to_buffer;

int av_pix_fmt_count_planes(enum AVPixelFormat pix_fmt) {
  (void)pix_fmt;
  return 3;
}

void av_image_copy(uint8_t* const dst_data[4], const int dst_linesizes[4],
                   const uint8_t* const src_data[4], const int src_linesizes[4],
                   enum AVPixelFormat pix_fmt, int width, int height) {
  (void)src_data;
  (void)src_linesizes;
  ut_image_copy.calls++;
  for (int i = 0; i < 4; i++) {
    ut_image_copy.dst_data[i] = dst_data[i];
    ut_image_copy.dst_linesize[i] = dst_linesizes[i];
  }
  ut_image_copy.pix_fmt = pix_fmt;
  ut_image_copy.width = width;
  ut_image_copy.height = height;
}

int av_image_copy_to_buffer(uint8_t* dst, int dst_size, const uint8_t* const src_data[4],
                            const int src_linesize[4], enum AVPixelFormat pix_fmt,
                            int width, int height, int align) {
  (void)src_data;
  (void)src_linesize;
  ut_image_copy_to_buffer.calls++;
  ut_image_copy_to_buffer.dst_data[0] = dst;
  ut_image_copy_to_buffer.dst_size = dst_size;
  ut_image_copy_to_buffer.pix_fmt = pix_fmt;
  ut_image_copy_to_buffer.width = width;
  ut_image_copy_to_buffer.height = height;
  ut_image_copy_to_buffer.align = align;
  return dst_size;
}

const UtFfmpegImageCopy* ut_ffmpeg_image_copy(void) {
  return &ut_image_copy;
}

const UtFfmpegImageCopy* ut_ffmpeg_image_copy_to_buffer(void) {
  return &ut_image_copy_to_buffer;
}

uint8_t st_frame_fmt_planes(enum st_frame_fmt fmt) {
  return (fmt == ST_FRAME_FMT_YUV422PLANAR10LE) ? 3 : 1;
}

int st20_get_bandwidth_bps(int width, int height, enum st20_fmt fmt, enum st_fps fps,
                           bool interlaced, uint64_t* bps) {
  if ((width != 1920) || (height != 1080) || (fmt != ST20_FMT_YUV_422_10BIT) ||
      (fps != ST_FPS_P59_94) || interlaced)
    return -EINVAL;
  *bps = (uint64_t)UT_FFMPEG_1080P59_MBPS * 1000 * 1000;
  return 0;
}

void ut_ffmpeg_reset(void) {
  g_mtl_shared_handle = NULL;
  g_mtl_ref_cnt = 0;
  memset(&g_mtl_shared_params, 0, sizeof(g_mtl_shared_params));
  pthread_mutex_lock(&ut_init_mutex);
  memset(&ut_init_params, 0, sizeof(ut_init_params));
  ut_init_calls = 0;
  ut_uninit_calls = 0;
  ut_rx_put_calls = 0;
  ut_rx_free_calls = 0;
  ut_rx_puts_before_free = -1;
  ut_rx_freed = NULL;
  ut_media_clk_tai = 0;
  ut_media_clk_calls = 0;
  ut_media_clk_anchor = 0;
  ut_media_clk_ts = 0;
  ut_media_clk_rate = 0;
  ut_lifecycle_lock_calls = 0;
  memset(&ut_image_copy, 0, sizeof(ut_image_copy));
  memset(&ut_image_copy_to_buffer, 0, sizeof(ut_image_copy_to_buffer));
  ut_block_init = false;
  ut_release_init = false;
  pthread_mutex_unlock(&ut_init_mutex);
}

mtl_handle ut_ffmpeg_get(const struct StDevArgs* args, int* idx) {
  return mtl_dev_get(NULL, args, idx);
}

int ut_ffmpeg_put(mtl_handle handle) {
  return mtl_instance_put(NULL, handle);
}

int ut_ffmpeg_parse_rx_port(const struct StDevArgs* dev_args,
                            const struct StRxSessionPortArgs* args,
                            struct st_rx_port* port) {
  return mtl_parse_rx_port(NULL, dev_args, args, port);
}

int ut_ffmpeg_parse_tx_port(const struct StDevArgs* dev_args,
                            const struct StTxSessionPortArgs* args,
                            struct st_tx_port* port) {
  return mtl_parse_tx_port(NULL, dev_args, args, port);
}

int ut_ffmpeg_parse_st22_quality(const char* value, enum st22_quality_mode* quality) {
  return mtl_parse_st22_quality(NULL, value, quality);
}

void ut_ffmpeg_block_first_init(void) {
  pthread_mutex_lock(&ut_init_mutex);
  ut_block_init = true;
  pthread_mutex_unlock(&ut_init_mutex);
}

bool ut_ffmpeg_wait_for_init_calls(int count) {
  struct timespec timeout;
  bool reached;

  if (clock_gettime(CLOCK_MONOTONIC, &timeout) < 0) return false;
  timeout.tv_sec++;
  pthread_mutex_lock(&ut_init_mutex);
  while ((ut_init_calls < count) && !ut_release_init) {
    if (pthread_cond_timedwait(&ut_init_cond, &ut_init_mutex, &timeout) == ETIMEDOUT)
      break;
  }
  reached = ut_init_calls >= count;
  pthread_mutex_unlock(&ut_init_mutex);
  return reached;
}

bool ut_ffmpeg_wait_for_lifecycle_lock_calls(int count) {
  struct timespec timeout;
  bool reached;

  if (clock_gettime(CLOCK_MONOTONIC, &timeout) < 0) return false;
  timeout.tv_sec++;
  pthread_mutex_lock(&ut_init_mutex);
  while (ut_lifecycle_lock_calls < count) {
    if (pthread_cond_timedwait(&ut_init_cond, &ut_init_mutex, &timeout) == ETIMEDOUT)
      break;
  }
  reached = ut_lifecycle_lock_calls >= count;
  pthread_mutex_unlock(&ut_init_mutex);
  return reached;
}

void ut_ffmpeg_release_init(void) {
  pthread_mutex_lock(&ut_init_mutex);
  ut_release_init = true;
  pthread_cond_broadcast(&ut_init_cond);
  pthread_mutex_unlock(&ut_init_mutex);
}

const struct mtl_init_params* ut_ffmpeg_last_init_params(void) {
  return &ut_init_params;
}

int ut_ffmpeg_init_calls(void) {
  int calls;

  pthread_mutex_lock(&ut_init_mutex);
  calls = ut_init_calls;
  pthread_mutex_unlock(&ut_init_mutex);
  return calls;
}

int ut_ffmpeg_uninit_calls(void) {
  int calls;

  pthread_mutex_lock(&ut_init_mutex);
  calls = ut_uninit_calls;
  pthread_mutex_unlock(&ut_init_mutex);
  return calls;
}
void ut_ffmpeg_set_media_clk_tai(uint64_t tai_ns) {
  ut_media_clk_tai = tai_ns;
}

int ut_ffmpeg_media_clk_to_tai_calls(void) {
  return ut_media_clk_calls;
}

uint64_t ut_ffmpeg_media_clk_anchor(void) {
  return ut_media_clk_anchor;
}

uint32_t ut_ffmpeg_media_clk_ts(void) {
  return ut_media_clk_ts;
}

uint32_t ut_ffmpeg_media_clk_rate(void) {
  return ut_media_clk_rate;
}

int ut_ffmpeg_rx_put_frame_calls(void) {
  int calls;

  pthread_mutex_lock(&ut_rx_mutex);
  calls = ut_rx_put_calls;
  pthread_mutex_unlock(&ut_rx_mutex);
  return calls;
}

int ut_ffmpeg_rx_free_calls(void) {
  int calls;

  pthread_mutex_lock(&ut_rx_mutex);
  calls = ut_rx_free_calls;
  pthread_mutex_unlock(&ut_rx_mutex);
  return calls;
}

int ut_ffmpeg_rx_puts_before_free(void) {
  return ut_rx_puts_before_free;
}

st20p_rx_handle ut_ffmpeg_rx_freed_handle(void) {
  return ut_rx_freed;
}
