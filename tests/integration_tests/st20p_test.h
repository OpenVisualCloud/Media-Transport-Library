/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

/* The st20p TX to RX SHA digest test, shared with the IPMX st20p cases in ipmx/. */

#pragma once

#include <vector>

#include "tests.hpp"

struct St20pStreamSpec {
  enum st_fps fps = ST_FPS_P59_94;
  int width = 1920;
  int height = 1080;
  enum st_frame_fmt tx_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  enum st20_fmt t_fmt = ST20_FMT_YUV_422_10BIT;
  enum st_frame_fmt rx_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
};

inline St20pStreamSpec make_stream(enum st_fps fps, int width, int height,
                                   enum st_frame_fmt fmt,
                                   enum st20_fmt t_fmt = ST20_FMT_YUV_422_10BIT,
                                   enum st_frame_fmt rx_fmt = ST_FRAME_FMT_MAX) {
  return {fps, width, height, fmt, t_fmt, (rx_fmt == ST_FRAME_FMT_MAX) ? fmt : rx_fmt};
}

struct St20pDigestScenario {
  std::vector<St20pStreamSpec> streams;
  enum st_plugin_device device = ST_PLUGIN_DEVICE_TEST;
  int fail_interval = 0;
  int timeout_interval = 0;
  int timeout_ms = 0;
  bool tx_ext = false;
  bool rx_ext = false;
  bool rx_dedicated_ext = false;
  bool check_fps = true;
  bool user_timestamp = false;
  bool vsync = true;
  bool pkt_convert = false;
  size_t line_padding_size = 0;
  bool interlace = false;
  bool user_meta = false;
  bool rtcp = false;
  enum st20_packing packing = ST20_PACKING_BPM;
  enum st21_pacing pacing = ST21_PACING_NARROW;
  uint32_t ssrc = 0;
  bool block_get = false;
  bool rx_timing_parser = false;
  bool rx_auto_detect = false;
  bool zero_payload_type = false;
  /* tx builds each frame from yuv422p10le blocks of this many lines through
   * st20p_tx_convert_block(), tx_fmt must be the transport format, rx_fmt yuv422p10le */
  uint32_t convert_block_lines = 0;
  bool disable_nt_convert = false;
  bool ipmx = false;
  /* the IPMX flag on RX only: a plain ST 2110 sender into an IPMX receiver */
  bool ipmx_rx_only = false;
  /* TX on ports P and R, RX on ports 2 and 3, all multicast; needs 4 ports */
  bool redundant = false;
  /* streaming time after the rate window, 0 for none, or 5 s with mid_stream */
  int duration_s = 0;
  /* called on each TX session after st20p_tx_create(), before its first frame */
  void (*tx_created)(st20p_tx_handle handle) = nullptr;
  /* called after the rate window with every TX and RX session */
  void (*mid_stream)(st20p_tx_handle* tx, st20p_rx_handle* rx, int sessions) = nullptr;
  /* called on each TX session after mtl_stop(), before st20p_tx_free() */
  void (*tx_check)(st20p_tx_handle handle) = nullptr;
  /* called on each RX session after mtl_stop(), before st20p_rx_free() */
  void (*rx_check)(st20p_rx_handle handle) = nullptr;
};

void st20p_rx_digest_test(const St20pDigestScenario& sc);
