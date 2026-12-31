/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/**
 * @file st_types.h
 *
 * The formats and the structs that the session API, experimental/mtl_session.h, and the
 * older st*_api.h have in common. Both include it.
 */

#ifndef _ST_TYPES_HEAD_H_
#define _ST_TYPES_HEAD_H_

#include "mtl_api.h"

#if defined(__cplusplus)
extern "C" {
#endif

/** Frame format */
enum st_frame_fmt {
  /** Start of yuv format list */
  ST_FRAME_FMT_YUV_START = 0,
  /** YUV 422 planar 10bit little endian */
  ST_FRAME_FMT_YUV422PLANAR10LE = 0,
  /** YUV 422 packed, 3 samples on a 32-bit word, 10 bits per sample */
  ST_FRAME_FMT_V210 = 1,
  /** YUV 422 packed, 16 bits per sample with least significant 6 paddings */
  ST_FRAME_FMT_Y210 = 2,
  /** YUV 422 planar 8bit */
  ST_FRAME_FMT_YUV422PLANAR8 = 3,
  /** YUV 422 packed 8bit(aka ST20_FMT_YUV_422_8BIT) */
  ST_FRAME_FMT_UYVY = 4,
  /**
   * RFC4175 in ST2110(ST20_FMT_YUV_422_10BIT),
   * two YUV 422 10 bit pixel groups on 5 bytes, big endian
   */
  ST_FRAME_FMT_YUV422RFC4175PG2BE10 = 5,
  /** YUV 422 planar 12bit little endian */
  ST_FRAME_FMT_YUV422PLANAR12LE = 6,
  /**
   * RFC4175 in ST2110(ST20_FMT_YUV_422_12BIT),
   * two YUV 422 12 bit pixel groups on 6 bytes, big endian
   */
  ST_FRAME_FMT_YUV422RFC4175PG2BE12 = 7,
  /** YUV 444 planar 10bit little endian */
  ST_FRAME_FMT_YUV444PLANAR10LE = 8,
  /**
   * RFC4175 in ST2110(ST20_FMT_YUV_444_10BIT),
   * four YUV 444 10 bit pixel groups on 15 bytes, big endian
   */
  ST_FRAME_FMT_YUV444RFC4175PG4BE10 = 9,
  /** YUV 444 planar 12bit little endian */
  ST_FRAME_FMT_YUV444PLANAR12LE = 10,
  /**
   * RFC4175 in ST2110(ST20_FMT_YUV_444_12BIT),
   * two YUV 444 12 bit pixel groups on 9 bytes, big endian
   */
  ST_FRAME_FMT_YUV444RFC4175PG2BE12 = 11,
  /** Customized YUV 420 8bit, set transport format as ST20_FMT_YUV_420_8BIT.
   * This is used when user wants to directly transport none-RFC4175 formats like
   * I420/NV12. When this input/output format is set, the frame is identical to
   * transport frame without conversion. The frame should not have lines padding.
   */
  ST_FRAME_FMT_YUV420CUSTOM8 = 12,
  /** Customized YUV 422 8bit, set transport format as ST20_FMT_YUV_422_8BIT.
   * This is used when user wants to directly transport none-RFC4175 formats like
   * YUY2. When this input/output format is set, the frame is identical to
   * transport frame without conversion. The frame should not have lines padding.
   */
  ST_FRAME_FMT_YUV422CUSTOM8 = 13,
  /** YUV 420 planar 8bit */
  ST_FRAME_FMT_YUV420PLANAR8 = 14,
  /** YUV 422 planar 10bit little endian, with 6-bit padding in least significant bits*/
  ST_FRAME_FMT_YUV422PLANAR16LE = 15,
  /** End of yuv format list, new yuv should be inserted before this */
  ST_FRAME_FMT_YUV_END,

  /** Start of rgb format list */
  ST_FRAME_FMT_RGB_START = 32,
  /** one ARGB pixel per 32 bit word, 8 bits per sample */
  ST_FRAME_FMT_ARGB = 32,
  /** one BGRA pixel per 32 bit word, 8 bits per sample */
  ST_FRAME_FMT_BGRA = 33,
  /** one RGB pixel per 24 bit word, 8 bits per sample(aka ST20_FMT_RGB_8BIT) */
  ST_FRAME_FMT_RGB8 = 34,
  /** GBR planar 10bit little endian */
  ST_FRAME_FMT_GBRPLANAR10LE = 35,
  /**
   * RFC4175 in ST2110(ST20_FMT_RGB_10BIT),
   * four RGB 10 bit pixel groups on 15 bytes, big endian
   */
  ST_FRAME_FMT_RGBRFC4175PG4BE10 = 36,
  /** GBR planar 12bit little endian */
  ST_FRAME_FMT_GBRPLANAR12LE = 37,
  /**
   * RFC4175 in ST2110(ST20_FMT_RGB_12BIT),
   * two RGB 12 bit pixel groups on 9 bytes, big endian
   */
  ST_FRAME_FMT_RGBRFC4175PG2BE12 = 38,
  /** End of rgb format list, new rgb should be inserted before this */
  ST_FRAME_FMT_RGB_END,

  /** Start of codestream format list */
  ST_FRAME_FMT_CODESTREAM_START = 56,
  /** ST22 jpegxs codestream */
  ST_FRAME_FMT_JPEGXS_CODESTREAM = 56,
  /** ST22 h264 cbr codestream */
  ST_FRAME_FMT_H264_CBR_CODESTREAM = 57,
  /** ST22 h264 codestream */
  ST_FRAME_FMT_H264_CODESTREAM = 58,
  /** ST22 h265 codestream */
  ST_FRAME_FMT_H265_CBR_CODESTREAM = 59,
  /** ST22 h265 codestream */
  ST_FRAME_FMT_H265_CODESTREAM = 60,
  /** End of codestream format list */
  ST_FRAME_FMT_CODESTREAM_END,
  /** max value(< sizeof(uint64_t)) of this enum */
  ST_FRAME_FMT_MAX,
};

/** Max planes number for one frame */
#define ST_MAX_PLANES (4)

/**
 * Format type of st2110-20(video) streaming
 */
enum st20_fmt {
  ST20_FMT_YUV_422_10BIT = 0, /**< 10-bit YUV 4:2:2 */
  ST20_FMT_YUV_422_8BIT,      /**< 8-bit YUV 4:2:2 */
  ST20_FMT_YUV_422_12BIT,     /**< 12-bit YUV 4:2:2 */
  ST20_FMT_YUV_422_16BIT,     /**< 16-bit YUV 4:2:2 */
  ST20_FMT_YUV_420_8BIT,      /**< 8-bit YUV 4:2:0 */
  ST20_FMT_YUV_420_10BIT,     /**< 10-bit YUV 4:2:0 */
  ST20_FMT_YUV_420_12BIT,     /**< 12-bit YUV 4:2:0 */
  ST20_FMT_YUV_420_16BIT,     /**< 16-bit YUV 4:2:0 */
  ST20_FMT_RGB_8BIT,          /**< 8-bit RGB */
  ST20_FMT_RGB_10BIT,         /**< 10-bit RGB */
  ST20_FMT_RGB_12BIT,         /**< 12-bit RGB */
  ST20_FMT_RGB_16BIT,         /**< 16-bit RGB */
  ST20_FMT_YUV_444_8BIT,      /**< 8-bit YUV 4:4:4 */
  ST20_FMT_YUV_444_10BIT,     /**< 10-bit YUV 4:4:4 */
  ST20_FMT_YUV_444_12BIT,     /**< 12-bit YUV 4:4:4 */
  ST20_FMT_YUV_444_16BIT,     /**< 16-bit YUV 4:4:4 */
  /*
   * Below are the formats which not compatible with st2110 rfc4175.
   * Ex, user want to transport ST_FRAME_FMT_YUV422PLANAR10LE directly with padding on the
   * network and no color convert required.
   */
  ST20_FMT_YUV_422_PLANAR10LE, /**< 10-bit YUV 4:2:2 planar little endian. Experimental
                                  now, how to support ext frame? */
  ST20_FMT_V210,               /**< 10-bit YUV 422 V210 */
  ST20_FMT_MAX,                /**< max value of this enum */
};

/**
 * Session packing mode of st2110-20(video) streaming
 */
enum st20_packing {
  ST20_PACKING_BPM = 0, /**< block packing mode */
  ST20_PACKING_GPM,     /**< general packing mode */
  ST20_PACKING_GPM_SL,  /**< general packing mode, single scan line */
  ST20_PACKING_MAX,     /**< max value of this enum */
};

/**
 * Pacing type of st2110-20(video) sender
 */
enum st21_pacing {
  ST21_PACING_NARROW = 0, /**< narrow gapped sender */
  ST21_PACING_WIDE,       /**< wide sender */
  ST21_PACING_LINEAR,     /**< narrow linear sender */
  ST21_PACING_MAX,        /**< max value of this enum */
};

/** Codec type of st22 */
enum st22_codec {
  /** jpegxs codec */
  ST22_CODEC_JPEGXS = 0,
  /** h264 cbr codec */
  ST22_CODEC_H264_CBR,
  /** h264 codec */
  ST22_CODEC_H264,
  /** h265 cbr codec */
  ST22_CODEC_H265_CBR,
  /** h265 codec */
  ST22_CODEC_H265,
  /** max value of this enum */
  ST22_CODEC_MAX,
};

/** Quality mode type of st22, speed or quality */
enum st22_quality_mode {
  /** speed mode */
  ST22_QUALITY_MODE_SPEED = 0,
  /** quality mode */
  ST22_QUALITY_MODE_QUALITY,
  /** max value of this enum */
  ST22_QUALITY_MODE_MAX,
};

/** ST RX timing parser compliant result */
enum st_rx_tp_compliant {
  /** Fail */
  ST_RX_TP_COMPLIANT_FAILED = 0,
  /** Wide */
  ST_RX_TP_COMPLIANT_WIDE,
  /** Narrow */
  ST_RX_TP_COMPLIANT_NARROW,
  /** max value of this enum */
  ST_RX_TP_COMPLIANT_MAX,
};

/**
 * st20 rx timing parser meta for each frame as defined in SMPTE ST2110-21.
 * Referenced from
 * `https://github.com/ebu/pi-list/blob/master/docs/video_timing_analysis.md`.
 *
 * cinst: Instantaneous value of the Retwork Compatibility model C.
 * vrx: Measured level of the Virtual Receive Buffer.
 * ipt: Inter-packet time, ns
 * fpt: First Packet Time measured between frame/field reference time and the first
 *      captured packet of a frame/field. Unit: ns
 * latency: TPA0(Actual measured arrival time of a packet) - RTP Timestamp. Unit: ns
 * rtp_offset: RTP OFFSET = RTP Timestamp - N x Tframe, unit: timestamp ticks
 * rtp_ts_delta: Delta between RTP timestamps of 2 consecutive frames/fields,
 *               unit: timestamp ticks.
 */
struct st20_rx_tp_meta {
  /** the max of cinst for current frame */
  int32_t cinst_max;
  /** the min of cinst for current frame */
  int32_t cinst_min;
  /** the average of cinst for current frame */
  float cinst_avg;
  /** the max of vrx for current frame */
  int32_t vrx_max;
  /** the min of vrx for current frame */
  int32_t vrx_min;
  /** the average of vrx for current frame */
  float vrx_avg;
  /** the max of ipt(Inter-packet time, ns) for current frame */
  int32_t ipt_max;
  /** the min of ipt(Inter-packet time, ns) for current frame */
  int32_t ipt_min;
  /** the average of ipt(Inter-packet time, ns) for current frame */
  float ipt_avg;

  /** fpt(ns) for current frame */
  int32_t fpt;
  /** latency(ns) for current frame */
  int32_t latency;
  /** rtp_offset(ticks) for current frame */
  int32_t rtp_offset;
  /** rtp_ts_delta(ticks) for current frame */
  int32_t rtp_ts_delta;
  /** RX timing parser compliant result */
  enum st_rx_tp_compliant compliant;
  /** the failed cause if compliant is not ST_RX_TP_COMPLIANT_NARROW */
  char failed_cause[64];
  /** TAI timestamp measured right after first packet of the frame was received */
  uint64_t receive_timestamp;

  /* packets count in current report meta */
  uint32_t pkts_cnt;
};

/**
 * Structure for ST2110-40(ancillary) meta
 */
struct st40_meta {
  /** the ANC data uses luma (Y) data channel */
  uint16_t c;
  /** line number corresponds to the location (vertical) of the ANC data packet */
  uint16_t line_number;
  /** the location of the ANC data packet in the SDI raster */
  uint16_t hori_offset;
  /** whether the data stream number of a multi-stream data mapping */
  uint16_t s;
  /** the source data stream number of the ANC data packet */
  uint16_t stream_num;
  /** Data Identification Word */
  uint16_t did;
  /** Secondary Data Identification Word */
  uint16_t sdid;
  /** Size of the User Data Words  */
  uint16_t udw_size;
  /** Offset of the User Data Words  */
  uint16_t udw_offset;
};

/**
 * Max number of meta in one ST2110-40(ancillary) frame
 */
#define ST40_MAX_META (20)

#if defined(__cplusplus)
}
#endif

#endif
