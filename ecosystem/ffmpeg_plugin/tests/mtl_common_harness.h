/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef ECOSYSTEM_FFMPEG_PLUGIN_TESTS_MTL_COMMON_HARNESS_H
#define ECOSYSTEM_FFMPEG_PLUGIN_TESTS_MTL_COMMON_HARNESS_H

#include <errno.h>
#include <mtl/mtl_api.h>
#include <mtl/st_pipeline_api.h>
#include <stdint.h>
#include <time.h>

typedef struct AVFormatContext AVFormatContext;
typedef struct AVRational {
  int num;
  int den;
} AVRational;

typedef union AVOptionDefaultVal {
  int64_t i64;
  const char* str;
} AVOptionDefaultVal;

typedef struct AVOption {
  const char* name;
  const char* help;
  int offset;
  int type;
  AVOptionDefaultVal default_val;
  double min;
  double max;
  int flags;
} AVOption;

#define AV_LOG_DEBUG 48
#define AV_LOG_INFO 32
#define AV_LOG_WARNING 24
#define AV_LOG_ERROR 16
#define AVERROR(e) (-(e))
#define AVERROR_EXIT (-0x54495845) /* FFERRTAG('E','X','I','T') */
typedef struct AVIOInterruptCB {
  int (*callback)(void*);
  void* opaque;
} AVIOInterruptCB;
/* The bandwidth of a 1080p59.94 YUV 4:2:2 10-bit stream in the stub of MTL */
#define UT_FFMPEG_1080P59_MBPS 2589
#define AV_OPT_TYPE_STRING 5
#define AV_OPT_TYPE_INT 1
#define AV_OPT_TYPE_BOOL 18

void av_log(void* avcl, int level, const char* fmt, ...);

enum AVPixelFormat { AV_PIX_FMT_YUV420P = 0, AV_PIX_FMT_YUV422P10LE = 64 };

#ifdef __cplusplus
extern "C" {
#endif

struct StDevArgs;
struct StRxSessionPortArgs;
struct StTxSessionPortArgs;
struct st_rx_port;
struct st_tx_port;

int ut_ffmpeg_clock_gettime(clockid_t clock_id, struct timespec* ts);
void ut_ffmpeg_reset(void);
mtl_handle ut_ffmpeg_get(const struct StDevArgs* args, int* idx);
int ut_ffmpeg_put(mtl_handle handle);
int ut_ffmpeg_parse_rx_port(const struct StDevArgs* dev_args,
                            const struct StRxSessionPortArgs* args,
                            struct st_rx_port* port);
int ut_ffmpeg_parse_tx_port(const struct StDevArgs* dev_args,
                            const struct StTxSessionPortArgs* args,
                            struct st_tx_port* port);
int ut_ffmpeg_parse_st22_quality(const char* value, enum st22_quality_mode* quality);
void ut_ffmpeg_block_first_init(void);
bool ut_ffmpeg_wait_for_init_calls(int count);
bool ut_ffmpeg_wait_for_lifecycle_lock_calls(int count);
void ut_ffmpeg_release_init(void);
const struct mtl_init_params* ut_ffmpeg_last_init_params(void);
int ut_ffmpeg_init_calls(void);
int ut_ffmpeg_uninit_calls(void);
void ut_ffmpeg_set_media_clk_tai(uint64_t tai_ns);
int ut_ffmpeg_rx_put_frame_calls(void);
int ut_ffmpeg_rx_free_calls(void);
/* The put_frame calls before the first st20p_rx_free, -1 with no free */
int ut_ffmpeg_rx_puts_before_free(void);
st20p_rx_handle ut_ffmpeg_rx_freed_handle(void);
int ut_ffmpeg_media_clk_to_tai_calls(void);
uint64_t ut_ffmpeg_media_clk_anchor(void);
uint32_t ut_ffmpeg_media_clk_ts(void);
uint32_t ut_ffmpeg_media_clk_rate(void);

/* libavutil image copies, recorded: 3 planes for each format */
int av_pix_fmt_count_planes(enum AVPixelFormat pix_fmt);
void av_image_copy(uint8_t* const dst_data[4], const int dst_linesizes[4],
                   const uint8_t* const src_data[4], const int src_linesizes[4],
                   enum AVPixelFormat pix_fmt, int width, int height);
int av_image_copy_to_buffer(uint8_t* dst, int dst_size, const uint8_t* const src_data[4],
                            const int src_linesize[4], enum AVPixelFormat pix_fmt,
                            int width, int height, int align);
typedef struct UtFfmpegImageCopy {
  int calls;
  uint8_t* dst_data[4];
  int dst_linesize[4];
  int dst_size;
  int align;
  enum AVPixelFormat pix_fmt;
  int width;
  int height;
} UtFfmpegImageCopy;
const UtFfmpegImageCopy* ut_ffmpeg_image_copy(void);
const UtFfmpegImageCopy* ut_ffmpeg_image_copy_to_buffer(void);

/* The plugin's option tables, built in C as the plugin builds them: C++ does not allow
 * their mix of positional and designated initializers */
#define UT_FFMPEG_ENC_FLAG 1
#define UT_FFMPEG_DEC_FLAG 2
extern const AVOption ut_ffmpeg_tx_options[];
extern const size_t ut_ffmpeg_tx_options_cnt;
extern const AVOption ut_ffmpeg_rx_options[];
extern const size_t ut_ffmpeg_rx_options_cnt;

#ifdef __cplusplus
}
#endif

#endif