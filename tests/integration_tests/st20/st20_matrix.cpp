/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "st20_common.h"

namespace {

void st20_format_loopback(const St20StreamSpec& stream, uint16_t rtp_pkt_size = 0,
                          bool disable_bulk = true) {
  auto* ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);
  MTL_TEST_REQUIRE_LINK_BPS(st20_streams_bps({stream}));

  std::vector<tests_context*> tx_ctx(1), rx_ctx(1);
  std::vector<st20_tx_handle> tx_handle(1);
  std::vector<st20_rx_handle> rx_handle(1);
  std::vector<std::thread> tx_threads(1), rx_threads(1);
  St20DeinitGuard guard(ctx->handle, tx_ctx, rx_ctx, tx_handle, rx_handle, &tx_threads,
                        &rx_threads);
  tx_ctx[0] = init_test_ctx(ctx, 0, 3);
  tx_ctx[0]->ready.store(false, std::memory_order_relaxed);
  struct st20_tx_ops tx_ops;
  st20_fill_loopback_tx_ops(tx_ops, tx_ctx[0], stream, "st20_format_matrix",
                            udp_port_for_idx(0), rtp_pkt_size);
  if (disable_bulk) tx_ops.flags |= ST20_TX_FLAG_DISABLE_BULK;
  tx_handle[0] = st20_tx_create(ctx->handle, &tx_ops);
  ASSERT_NE(tx_handle[0], nullptr);

  rx_ctx[0] = init_test_ctx(ctx, 0, 3);
  struct st20_rx_ops rx_ops;
  st20_fill_loopback_rx_ops(rx_ops, rx_ctx[0], stream, "st20_format_matrix",
                            udp_port_for_idx(0));
  rx_ops.notify_frame_ready = st20_digest_rx_frame_ready;
  rx_handle[0] = st20_rx_create(ctx->handle, &rx_ops);
  ASSERT_NE(rx_handle[0], nullptr);
  st20_set_handle(rx_ctx[0], rx_handle[0]);

  tx_ctx[0]->fb_size = st20_tx_get_framebuffer_size(tx_handle[0]);
  st20_init_tx_digest_frames(ctx->handle, tx_ctx[0], tx_handle[0], stream);
  st20_bind_rx_digest_ctx(rx_ctx[0], tx_ctx[0], rx_handle[0], stream);
  st20_publish_tx_sessions(tx_ctx, tx_handle, {stream}, &tx_threads);
  std::vector<std::thread> digest_threads;
  digest_threads.emplace_back(st20_digest_rx_frame_check, rx_ctx[0]);
  guard.add_thread_group(digest_threads);

  ASSERT_GE(mtl_start(ctx->handle), 0);
  guard.set_started(true);
  auto result = st20_wait_rx_window(rx_ctx, false, true, 4);
  EXPECT_TRUE(result.complete);
  st20_stop_tx_ready(tx_ctx);

  EXPECT_GE(tx_ctx[0]->fb_send, 4);
  EXPECT_GE(rx_ctx[0]->fb_rec, 4);
  struct st20_rx_user_stats stats = {};
  ASSERT_EQ(st20_rx_get_session_stats(rx_handle[0], &stats), 0);
  EXPECT_EQ(stats.common.stat_lost_packets, 0u);
  EXPECT_EQ(stats.common.stat_pkts_unrecovered, 0u);
  EXPECT_EQ(stats.stat_frames_incomplete, 0u);
  guard.release_sessions();
}

void st20_format_lifecycle(const St20StreamSpec& stream) {
  auto* ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);
  auto* tx_ctx = init_test_ctx(ctx, 0, 2);
  auto* rx_ctx = init_test_ctx(ctx, 0, 2);

  struct st20_tx_ops tx_ops;
  st20_fill_loopback_tx_ops(tx_ops, tx_ctx, stream, "st20_lifecycle", 19000);
  st20_tx_handle tx = st20_tx_create(ctx->handle, &tx_ops);
  ASSERT_NE(tx, nullptr);
  EXPECT_EQ(st20_tx_get_framebuffer_count(tx), 2u);
  EXPECT_EQ(st20_tx_get_framebuffer_size(tx),
            st20_frame_size(stream.fmt, stream.width, stream.height));

  struct st20_rx_ops rx_ops;
  st20_fill_loopback_rx_ops(rx_ops, rx_ctx, stream, "st20_lifecycle", 19000);
  st20_rx_handle rx = st20_rx_create(ctx->handle, &rx_ops);
  ASSERT_NE(rx, nullptr);
  EXPECT_EQ(st20_rx_get_framebuffer_count(rx), 2u);
  EXPECT_EQ(st20_rx_get_framebuffer_size(rx),
            st20_frame_size(stream.fmt, stream.width, stream.height));

  EXPECT_EQ(st20_rx_free(rx), 0);
  EXPECT_EQ(st20_tx_free(tx), 0);
  tests_context_unit(rx_ctx);
  delete rx_ctx;
  tests_context_unit(tx_ctx);
  delete tx_ctx;
}

}  // namespace

MTL_MARK(St20_rx, matrix_yuv422_8bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 8-bit YUV422 and check no drops.");
TEST(St20_rx, matrix_yuv422_8bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_422_8BIT},
                       512);
}

MTL_MARK(St20_rx, matrix_yuv422_10bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 10-bit YUV422 and check no drops.");
TEST(St20_rx, matrix_yuv422_10bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_422_10BIT},
                       512);
}

MTL_MARK(St20_rx, matrix_yuv422_12bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 12-bit YUV422 and check no drops.");
TEST(St20_rx, matrix_yuv422_12bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_422_12BIT},
                       512);
}

MTL_MARK(St20_rx, matrix_yuv422_16bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 16-bit YUV422 and check no drops.");
TEST(St20_rx, matrix_yuv422_16bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_GPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_422_16BIT});
}

MTL_MARK(St20_rx, matrix_yuv420_8bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 8-bit YUV420 and check no drops.");
TEST(St20_rx, matrix_yuv420_8bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_420_8BIT});
}

MTL_MARK(St20_rx, matrix_yuv420_10bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 10-bit YUV420 and check no drops.");
TEST(St20_rx, matrix_yuv420_10bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_420_10BIT});
}

MTL_MARK(St20_rx, matrix_yuv420_12bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 12-bit YUV420 and check no drops.");
TEST(St20_rx, matrix_yuv420_12bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_420_12BIT});
}

MTL_MARK(St20_rx, matrix_yuv420_16bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 16-bit YUV420 and check no drops.");
TEST(St20_rx, matrix_yuv420_16bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_420_16BIT});
}

MTL_MARK(St20_rx, matrix_rgb_8bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 8-bit RGB and check no drops.");
TEST(St20_rx, matrix_rgb_8bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_RGB_8BIT});
}

MTL_MARK(St20_rx, matrix_rgb_10bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 10-bit RGB and check no drops.");
TEST(St20_rx, matrix_rgb_10bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_RGB_10BIT});
}

MTL_MARK(St20_rx, matrix_rgb_12bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 12-bit RGB and check no drops.");
TEST(St20_rx, matrix_rgb_12bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_RGB_12BIT});
}

MTL_MARK(St20_rx, matrix_rgb_16bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 16-bit RGB and check no drops.");
TEST(St20_rx, matrix_rgb_16bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_RGB_16BIT});
}

MTL_MARK(St20_rx, matrix_yuv444_8bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 8-bit YUV444 and check no drops.");
TEST(St20_rx, matrix_yuv444_8bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_444_8BIT});
}

MTL_MARK(St20_rx, matrix_yuv444_10bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 10-bit YUV444 and check no drops.");
TEST(St20_rx, matrix_yuv444_10bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_444_10BIT});
}

MTL_MARK(St20_rx, matrix_yuv444_12bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 12-bit YUV444 and check no drops.");
TEST(St20_rx, matrix_yuv444_12bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_444_12BIT});
}

MTL_MARK(St20_rx, matrix_yuv444_16bit_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster 16-bit YUV444 and check no drops.");
TEST(St20_rx, matrix_yuv444_16bit_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_444_16BIT});
}

MTL_MARK(St20_rx, matrix_v210_min, "st20_tx,st20_rx", "ST20_BASE,FORMAT",
         "integrity,stats", "Loop back minimum-raster V210 and check no drops.");
TEST(St20_rx, matrix_v210_min) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_GPM,
                        ST_FPS_P30, 66, 32, false, ST20_FMT_V210});
}

MTL_MARK(St20_rx, tiny_frame_bulk_stalls, "st20_tx,st20_rx", "ST20_BASE,FRAME_LEVEL",
         "integrity,api_contract",
         "Stream a 5-packet frame with the default bulk and expect complete delivery.");
MTL_KNOWN_BUG(St20_rx, tiny_frame_bulk_stalls,
              "SDBQ-4507: a 4-packet bulk does not fit the ring of a tiny frame");
TEST(St20_rx, tiny_frame_bulk_stalls) {
  st20_format_loopback({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                        ST_FPS_P30, 64, 32, false, ST20_FMT_YUV_422_10BIT},
                       0, false);
}

MTL_MARK(St20_rx, lifecycle_4k_10bit, "st20_tx,st20_rx", "ST20_BASE,RESOLUTION",
         "lifecycle,api_contract", "Create and free 3840x2160 YUV422 sessions.");
TEST(St20_rx, lifecycle_4k_10bit) {
  st20_format_lifecycle({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                         ST_FPS_P30, 3840, 2160, false, ST20_FMT_YUV_422_10BIT});
}

MTL_MARK(St20_rx, lifecycle_8k_10bit, "st20_tx,st20_rx", "ST20_BASE,RESOLUTION",
         "lifecycle,api_contract", "Create and free 7680x4320 YUV422 sessions.");
TEST(St20_rx, lifecycle_8k_10bit) {
  st20_format_lifecycle({ST20_TYPE_FRAME_LEVEL, ST20_TYPE_FRAME_LEVEL, ST20_PACKING_BPM,
                         ST_FPS_P30, 7680, 4320, false, ST20_FMT_YUV_422_10BIT});
}
