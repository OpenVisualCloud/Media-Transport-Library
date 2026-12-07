/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_LIB_FMT_HEAD_H_
#define _ST_LIB_FMT_HEAD_H_

#include <st_convert_api.h>
#include <st_pipeline_api.h>

struct st_fps_timing {
  enum st_fps fps;
  char* name;
  int sampling_clock_rate; /* 90k of sampling clock rate */
  int mul;                 /* 60000 for ST_FPS_P59_94 */
  int den;                 /* 1001 for ST_FPS_P59_94 */
  double framerate;
  double lower_limit;
  double upper_limit;
};

enum st_frame_sampling {
  ST_FRAME_SAMPLING_422 = 0,
  ST_FRAME_SAMPLING_444, /* YUV444/RGB */
  ST_FRAME_SAMPLING_420,
  ST_FRAME_SAMPLING_MAX,
};

struct st_frame_fmt_desc {
  enum st_frame_fmt fmt;
  char* name;
  uint8_t planes;
  enum st_frame_sampling sampling;
};

const char* st20_fmt_name(enum st20_fmt fmt);

const char* st_tx_pacing_way_name(enum st21_tx_pacing_way way);

int st_get_fps_timing(enum st_fps fps, struct st_fps_timing* fps_tm);

int st_frame_period_ns(enum st_fps fps, uint64_t* period_ns);

enum st_frame_sampling st_frame_fmt_get_sampling(enum st_frame_fmt fmt);

int st22_rtp_bandwidth_bps(uint32_t total_pkts, uint16_t pkt_size, enum st_fps fps,
                           uint64_t* bps);

int st22_frame_bandwidth_bps(size_t frame_size, enum st_fps fps, uint64_t* bps);

uint64_t st_tai_round_to_media_clk_ns(uint64_t tai_ns, uint32_t sampling_rate);
/* the first media clock tick at or after tai_ns, in ns; saturates at UINT64_MAX */
uint64_t st_tai_ceil_to_media_clk_ns(uint64_t tai_ns, uint32_t sampling_rate);

/* Rounds value*multiplier/divisor to the nearest integer; exact ties round down. */
uint64_t st_muldiv_u64_round_closest(uint64_t value, uint64_t multiplier,
                                     uint64_t divisor);

/* epoch k of a den/mul s period starts at floor(k * 1e9 * den / mul) ns TAI */
uint64_t st_epoch_to_tai(uint64_t epoch, uint32_t mul, uint32_t den);
/* the epoch tai_ns is in, the inverse of st_epoch_to_tai() */
uint64_t st_tai_to_epoch(uint64_t tai_ns, uint32_t mul, uint32_t den);
/* the epoch whose exact start is nearest tai_ns, ties to the later one */
uint64_t st_tai_to_nearest_epoch(uint64_t tai_ns, uint32_t mul, uint32_t den);

static inline void st20_unpack_pg2be_422le10(struct st20_rfc4175_422_10_pg2_be* pg,
                                             uint16_t* cb00, uint16_t* y00,
                                             uint16_t* cr00, uint16_t* y01) {
  uint16_t cb, y0, cr, y1;

  cb = (pg->Cb00 << 2) + pg->Cb00_;
  y0 = (pg->Y00 << 4) + pg->Y00_;
  cr = (pg->Cr00 << 6) + pg->Cr00_;
  y1 = (pg->Y01 << 8) + pg->Y01_;

  *cb00 = cb;
  *y00 = y0;
  *cr00 = cr;
  *y01 = y1;
}

static inline void st20_unpack_pg2be_422le12(struct st20_rfc4175_422_12_pg2_be* pg,
                                             uint16_t* cb00, uint16_t* y00,
                                             uint16_t* cr00, uint16_t* y01) {
  uint16_t cb, y0, cr, y1;

  cb = (pg->Cb00 << 4) + pg->Cb00_;
  y0 = (pg->Y00 << 8) + pg->Y00_;
  cr = (pg->Cr00 << 4) + pg->Cr00_;
  y1 = (pg->Y01 << 8) + pg->Y01_;

  *cb00 = cb;
  *y00 = y0;
  *cr00 = cr;
  *y01 = y1;
}

static inline void st20_unpack_pg2be_422le16(struct st20_rfc4175_422_10_pg2_be* pg,
                                             uint16_t* cb00, uint16_t* y00,
                                             uint16_t* cr00, uint16_t* y01) {
  uint16_t cb, y0, cr, y1;

  cb = (pg->Cb00 << 8) + (pg->Cb00_ << 6);
  y0 = (pg->Y00 << 10) + (pg->Y00_ << 6);
  cr = (pg->Cr00 << 12) + (pg->Cr00_ << 6);
  y1 = (pg->Y01 << 14) + (pg->Y01_ << 6);

  *cb00 = cb;
  *y00 = y0;
  *cr00 = cr;
  *y01 = y1;
}

void st_frame_init_plane_single_src(struct st_frame* frame, void* addr, mtl_iova_t iova);

enum st_frame_fmt st_codec_codestream_fmt(enum st22_codec codec);

struct mtl_main_impl;
struct st_tx_video_session_impl;
/* the pad interval of the measured table entry for the session's format, 0 if none */
uint16_t st20_pacing_static_profiling(struct mtl_main_impl* impl,
                                      struct st_tx_video_session_impl* s,
                                      enum mtl_session_port s_port);

#endif
