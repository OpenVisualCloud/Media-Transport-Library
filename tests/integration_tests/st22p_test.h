/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* The st22p TX to RX SHA digest test, shared with the IPMX st22p cases in ipmx/. */

#pragma once

#include <vector>

#include "tests.hpp"

struct St22pStreamSpec {
  enum st_fps fps = ST_FPS_P59_94;
  int width = 1920;
  int height = 1080;
  enum st_frame_fmt fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  enum st22_codec codec = ST22_CODEC_JPEGXS;
  int compress_ratio = 10;
};

struct St22pDigestScenario {
  std::vector<St22pStreamSpec> streams;
  int fail_interval = 0;
  int timeout_interval = 0;
  int timeout_ms = 0;
  int rand_ratio = 0;
  bool check_fps = true;
  bool user_timestamp = false;
  bool vsync = true;
  bool rtcp = false;
  float rtcp_loss = 0.002f; /* simulated RX loss rate of a burst */
  uint16_t rtcp_burst = 1;  /* most packets in one burst */
  bool tx_ext = false;
  bool rx_ext = false;
  bool interlace = false;
  uint32_t ssrc = 0;
  bool block_get = false;
  bool codec_block_get = false;
  bool derive = false;
  bool ipmx = false;
  /* the IPMX flag on RX only: a plain ST 2110 sender into an IPMX receiver */
  bool ipmx_rx_only = false;
  bool redundant = false; /* ST 2022-7: TX on ports P and R, RX on ports 2 and 3 */
  enum st_plugin_device device = ST_PLUGIN_DEVICE_TEST;
  bool no_digest = false; /* a real, lossy codec: RX checks no SHA */
  /* streaming time after the rate window, 0 for none, or 5 s with mid_stream */
  int duration_s = 0;
  /* RX framebuffers, 0 is ST22_TEST_SHA_HIST_NUM; each widens the IPMX frame budget */
  int rx_fb_cnt = 0;
  /* fills each TX framebuffer instead of random data and its SHA; needs no_digest */
  void (*tx_fill)(uint8_t* fb, uint32_t width, uint32_t height) = nullptr;
  /* called on each RX frame before st22p_rx_put_frame() */
  void (*rx_frame)(struct st_frame* frame) = nullptr;
  /* called after the rate window with every TX and RX session */
  void (*mid_stream)(st22p_tx_handle* tx, st22p_rx_handle* rx, int sessions) = nullptr;
  /* called on each TX session after mtl_stop(), before st22p_tx_free() */
  void (*tx_check)(st22p_tx_handle handle) = nullptr;
  /* called on each RX session after mtl_stop(), before st22p_rx_free() */
  void (*rx_check)(st22p_rx_handle handle) = nullptr;
};

void st22p_rx_digest_test(const St22pDigestScenario& sc);
