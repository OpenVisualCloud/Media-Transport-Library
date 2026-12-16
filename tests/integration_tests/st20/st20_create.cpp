/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

#include <algorithm>

#include "st20_common.h"

namespace {

using ScopedSt20Tx = mtl_test::ScopedHandle<st20_tx_handle, st20_tx_free>;
using ScopedSt20Rx = mtl_test::ScopedHandle<st20_rx_handle, st20_rx_free>;

}  // namespace

MTL_MARK(St20_tx, create_free_mix, "st20_tx", "ST20_CREATE_FREE",
         "lifecycle,api_contract",
         "Creates and frees mixed batches of 2, 3, and 4 ST 20 TX sessions and verifies "
         "session count tracking.");
TEST(St20_tx, create_free_mix) {
  mtl_test::verify_create_free<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                               st20_tx_free>(st20_tx_ops_init, st20_tx_assert_cnt, 2, 3,
                                             4);
}
MTL_MARK(St20_tx, create_free_max, "st20_tx", "ST20_CREATE_FREE",
         "lifecycle,api_contract",
         "Creates and frees ST 20 TX sessions up to TEST_CREATE_FREE_MAX and verifies "
         "active session counts.");
TEST(St20_tx, create_free_max) {
  mtl_test::verify_create_free_max<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                   st20_tx_free>(st20_tx_ops_init, st20_tx_assert_cnt,
                                                 TEST_CREATE_FREE_MAX);
}
MTL_MARK(
    St20_tx, create_expect_fail, "st20_tx", "ST20_CREATE_FREE", "api_contract,negative",
    "Rejects st20_tx_create calls configured with invalid port counts or port names.");
TEST(St20_tx, create_expect_fail) {
  mtl_test::verify_invalid_ports<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                 st20_tx_free>(st20_tx_ops_init);
}
MTL_MARK(
    St20_tx, create_expect_fail_fb_cnt, "st20_tx", "ST20_CREATE_FREE",
    "api_contract,negative",
    "Rejects st20_tx_create calls with framebuffer count 1 or above ST20_FB_MAX_COUNT.");
TEST(St20_tx, create_expect_fail_fb_cnt) {
  mtl_test::verify_invalid_fb_cnt<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                  st20_tx_free>(st20_tx_ops_init, 1);
  mtl_test::verify_invalid_fb_cnt<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                  st20_tx_free>(st20_tx_ops_init, ST20_FB_MAX_COUNT + 1);
}
MTL_MARK(
    St20_tx, create_expect_fail_ring_sz, "st20_tx", "ST20_CREATE_FREE,RTP_LEVEL",
    "api_contract,negative",
    "Accepts RTP-level ST 20 TX ring size 128 and rejects invalid ring sizes 0 and 129.");
TEST(St20_tx, create_expect_fail_ring_sz) {
  auto rtp_ops_init = [](tests_context* c, struct st20_tx_ops* ops) {
    st20_tx_ops_init(c, ops);
    ops->type = ST20_TYPE_RTP_LEVEL;
    ops->rtp_frame_total_pkts = 1024;
    ops->rtp_pkt_size = 1260;
  };
  {
    auto* ctx = st_test_ctx();
    auto test_ctx = mtl_test::make_context(ctx, 0, 0);
    struct st20_tx_ops ops;
    rtp_ops_init(test_ctx.get(), &ops);
    ops.num_port = 1;
    ops.rtp_ring_size = 128;
    ScopedSt20Tx valid(st20_tx_create(ctx->handle, &ops));
    ASSERT_TRUE(static_cast<bool>(valid));
  }
  mtl_test::verify_rtp_ring_invalid<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                    st20_tx_free>(rtp_ops_init, ST20_TYPE_RTP_LEVEL, 0);
  mtl_test::verify_rtp_ring_invalid<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                    st20_tx_free>(rtp_ops_init, ST20_TYPE_RTP_LEVEL,
                                                  128 + 1);
}
MTL_MARK(St20_tx, get_framebuffer, "st20_tx", "ST20_BASE", "api_contract",
         "Verifies st20_tx_get_framebuffer returns non-null distinct buffers for counts "
         "3 and ST20_FB_MAX_COUNT.");
TEST(St20_tx, get_framebuffer) {
  mtl_test::verify_get_framebuffer<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                   st20_tx_free>(st20_tx_ops_init,
                                                 st20_tx_get_framebuffer, 3);
  mtl_test::verify_get_framebuffer<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                   st20_tx_free>(
      st20_tx_ops_init, st20_tx_get_framebuffer, ST20_FB_MAX_COUNT);
}
MTL_MARK(St20_tx, get_framebuffer_expect_fail, "st20_tx", "ST20_BASE",
         "api_contract,negative",
         "Verifies st20_tx_get_framebuffer returns NULL for out-of-bounds indices with "
         "counts 3 and ST20_FB_MAX_COUNT.");
TEST(St20_tx, get_framebuffer_expect_fail) {
  mtl_test::verify_get_framebuffer_oob<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                       st20_tx_free>(st20_tx_ops_init,
                                                     st20_tx_get_framebuffer, 3);
  mtl_test::verify_get_framebuffer_oob<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                       st20_tx_free>(
      st20_tx_ops_init, st20_tx_get_framebuffer, ST20_FB_MAX_COUNT);
}
/* RTP-level create takes rtp_pkt_size in [1:1452], so a 1396-byte ST 2022-6 pkt fits */
MTL_MARK(St20_tx, rtp_pkt_size, "st20_tx", "ST20_CREATE_FREE,RTP_LEVEL",
         "api_contract,negative",
         "Accepts RTP-level ST 20 TX rtp_pkt_size 1452 and rejects boundary sizes 0 and "
         "1453.");
TEST(St20_tx, rtp_pkt_size) {
  mtl_test::verify_rtp_pkt_size<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                st20_tx_free>(st20_tx_ops_init, ST20_TYPE_RTP_LEVEL, 0,
                                              false, /*set_total_pkts=*/true);
  /* the video TX limit: the 1494-byte TX frame minus the 42-byte Ethernet/IPv4/UDP hdr */
  mtl_test::verify_rtp_pkt_size<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                st20_tx_free>(st20_tx_ops_init, ST20_TYPE_RTP_LEVEL, 1452,
                                              true, /*set_total_pkts=*/true);
  mtl_test::verify_rtp_pkt_size<struct st20_tx_ops, st20_tx_handle, st20_tx_create,
                                st20_tx_free>(st20_tx_ops_init, ST20_TYPE_RTP_LEVEL,
                                              1452 + 1, false, /*set_total_pkts=*/true);
}

MTL_MARK(St20_tx, query_params, "st20_tx", "QUERY_PARAMS", "api_contract,pacing,negative",
         "Queries 1080p59.94 BPM TX scheduler index, framebuffer size/count, ST 2110-21 "
         "pacing parameters, and null-handle error.");
TEST(St20_tx, query_params) {
  auto ctx = st_test_ctx();
  const uint16_t fb_cnt = 3;
  auto test_ctx = mtl_test::make_context(ctx, 0, fb_cnt);

  struct st20_tx_ops ops;
  st20_tx_ops_init(test_ctx.get(), &ops);
  ops.num_port = 1;
  ScopedSt20Tx handle(st20_tx_create(ctx->handle, &ops));
  ASSERT_TRUE(static_cast<bool>(handle));

  const int sch_idx = st20_tx_get_sch_idx(handle.get());
  EXPECT_GE(sch_idx, 0);
  EXPECT_LT(sch_idx, st_test_sch_cnt(ctx));
  EXPECT_EQ(st20_tx_get_framebuffer_size(handle.get()),
            st20_frame_size(ops.fmt, ops.width, ops.height));
  EXPECT_EQ(st20_tx_get_framebuffer_count(handle.get()), fb_cnt);

  double tr_offset_ns = 0.0;
  double trs_ns = 0.0;
  uint32_t vrx_pkts = 0;
  EXPECT_EQ(st20_tx_get_pacing_params(handle.get(), &tr_offset_ns, &trs_ns, &vrx_pkts),
            0);
  /* ST 2110-21:2022 §6.3.2 (p7): 1080p59.94 BPM T_FRAME = 1001/60000 s,
   * R_ACTIVE = 1080/1125, N_PACKETS = ceil(5184000/1260) = 4115,
   * T_R_OFFSET = (43/1125) * T_FRAME = 637674.07 ns,
   * T_RS = T_FRAME * R_ACTIVE / 4115 = 3892.10 ns.
   * ST 2110-21:2022 §7.1.2 (p12): VRX_FULL = MAX(8, INT(4115 / (27000 * T_FRAME))) = 9.
   */
  const double frame_ns = static_cast<double>(NS_PER_S) * 1001.0 / 60000.0;
  const double expect_tr_offset_ns = frame_ns * (43.0 / 1125.0);
  const double expect_trs_ns = frame_ns * (1080.0 / 1125.0) / 4115.0;
  EXPECT_NEAR(tr_offset_ns, expect_tr_offset_ns, 1.0);
  EXPECT_NEAR(trs_ns, expect_trs_ns, 1.0);
  EXPECT_GE(vrx_pkts, 4u);
  EXPECT_LE(vrx_pkts, 9u);
  const double expected_tr_offset_ns = tr_offset_ns;
  tr_offset_ns = -1.0;
  EXPECT_EQ(st20_tx_get_pacing_params(handle.get(), &tr_offset_ns, nullptr, nullptr), 0);
  EXPECT_DOUBLE_EQ(tr_offset_ns, expected_tr_offset_ns);
  EXPECT_LT(st20_tx_get_pacing_params(nullptr, &tr_offset_ns, &trs_ns, &vrx_pkts), 0);
}

MTL_MARK(St20_tx, set_ext_frame_expect_fail, "st20_tx", "EXT_FRAME",
         "api_contract,negative",
         "Rejects st20_tx_set_ext_frame for undersized length, out-of-bounds index, "
         "MTL_BAD_IOVA, null buf_addr, and null struct.");
TEST(St20_tx, set_ext_frame_expect_fail) {
  auto* ctx = st_test_ctx();
  const uint16_t fb_cnt = 3;
  auto test_ctx = mtl_test::make_context(ctx, 0, fb_cnt);
  struct st20_tx_ops ops;
  st20_tx_ops_init(test_ctx.get(), &ops);
  ops.num_port = 1;
  ops.flags |= ST20_TX_FLAG_EXT_FRAME;
  ScopedSt20Tx handle(st20_tx_create(ctx->handle, &ops));
  ASSERT_TRUE(static_cast<bool>(handle));

  const size_t fb_sz = st20_tx_get_framebuffer_size(handle.get());
  uint8_t dummy = 0;
  struct st20_ext_frame ext = {};
  ext.buf_addr = &dummy;
  ext.buf_iova = 0x1000;
  ext.buf_len = fb_sz - 1;
  EXPECT_LT(st20_tx_set_ext_frame(handle.get(), 0, &ext), 0);

  ext.buf_len = fb_sz;
  EXPECT_LT(st20_tx_set_ext_frame(handle.get(), fb_cnt, &ext), 0);
  ext.buf_iova = MTL_BAD_IOVA;
  EXPECT_LT(st20_tx_set_ext_frame(handle.get(), 0, &ext), 0);
  ext.buf_iova = 0x1000;
  ext.buf_addr = nullptr;
  EXPECT_LT(st20_tx_set_ext_frame(handle.get(), 0, &ext), 0);
  EXPECT_LT(st20_tx_set_ext_frame(handle.get(), 0, nullptr), 0);
}

MTL_MARK(St20_rx, create_free_mix, "st20_rx", "ST20_CREATE_FREE",
         "lifecycle,api_contract",
         "Creates and frees mixed batches of 2, 3, and 4 ST 20 RX sessions and verifies "
         "session count tracking.");
TEST(St20_rx, create_free_mix) {
  mtl_test::verify_create_free<struct st20_rx_ops, st20_rx_handle, st20_rx_create,
                               st20_rx_free>(st20_rx_ops_init, st20_rx_assert_cnt, 2, 3,
                                             4);
}
MTL_MARK(St20_rx, create_free_max, "st20_rx", "ST20_CREATE_FREE",
         "lifecycle,api_contract",
         "Creates and frees ST 20 RX sessions up to TEST_CREATE_FREE_MAX and verifies "
         "active session counts.");
TEST(St20_rx, create_free_max) {
  mtl_test::verify_create_free_max<struct st20_rx_ops, st20_rx_handle, st20_rx_create,
                                   st20_rx_free>(st20_rx_ops_init, st20_rx_assert_cnt,
                                                 TEST_CREATE_FREE_MAX);
}
MTL_MARK(
    St20_rx, create_expect_fail, "st20_rx", "ST20_CREATE_FREE", "api_contract,negative",
    "Rejects st20_rx_create calls configured with invalid port counts or port names.");
TEST(St20_rx, create_expect_fail) {
  mtl_test::verify_invalid_ports<struct st20_rx_ops, st20_rx_handle, st20_rx_create,
                                 st20_rx_free>(st20_rx_ops_init);
}
MTL_MARK(St20_rx, create_expect_fail_fb_cnt, "st20_rx", "ST20_CREATE_FREE",
         "api_contract,negative",
         "Rejects st20_rx_create calls with framebuffer count 0, 1, or above "
         "ST20_FB_MAX_COUNT.");
TEST(St20_rx, create_expect_fail_fb_cnt) {
  mtl_test::verify_invalid_fb_cnt<struct st20_rx_ops, st20_rx_handle, st20_rx_create,
                                  st20_rx_free>(st20_rx_ops_init, 0);
  mtl_test::verify_invalid_fb_cnt<struct st20_rx_ops, st20_rx_handle, st20_rx_create,
                                  st20_rx_free>(st20_rx_ops_init, 1);
  mtl_test::verify_invalid_fb_cnt<struct st20_rx_ops, st20_rx_handle, st20_rx_create,
                                  st20_rx_free>(st20_rx_ops_init, ST20_FB_MAX_COUNT + 1);
}
MTL_MARK(St20_rx, create_expect_fail_ring_sz, "st20_rx", "ST20_CREATE_FREE,RTP_LEVEL",
         "api_contract,negative",
         "Rejects RTP-level st20_rx_create calls with invalid ring sizes 0 and 129.");
TEST(St20_rx, create_expect_fail_ring_sz) {
  mtl_test::verify_rtp_ring_invalid<struct st20_rx_ops, st20_rx_handle, st20_rx_create,
                                    st20_rx_free>(st20_rx_ops_init, ST20_TYPE_RTP_LEVEL,
                                                  0);
  mtl_test::verify_rtp_ring_invalid<struct st20_rx_ops, st20_rx_handle, st20_rx_create,
                                    st20_rx_free>(st20_rx_ops_init, ST20_TYPE_RTP_LEVEL,
                                                  128 + 1);
}

MTL_MARK(St20_rx, query_params, "st20_rx", "QUERY_PARAMS", "api_contract,negative",
         "Queries 1080p59.94 RX scheduler index, framebuffer size/count, and rejects "
         "timing_parser_critical when disabled.");
TEST(St20_rx, query_params) {
  auto ctx = st_test_ctx();
  const uint16_t fb_cnt = 3;
  auto test_ctx = mtl_test::make_context(ctx, 0, fb_cnt);

  struct st20_rx_ops ops;
  st20_rx_ops_init(test_ctx.get(), &ops);
  ops.num_port = 1;
  ScopedSt20Rx handle(st20_rx_create(ctx->handle, &ops));
  ASSERT_TRUE(static_cast<bool>(handle));

  const int sch_idx = st20_rx_get_sch_idx(handle.get());
  EXPECT_GE(sch_idx, 0);
  EXPECT_LT(sch_idx, st_test_sch_cnt(ctx));
  EXPECT_EQ(st20_rx_get_framebuffer_size(handle.get()),
            st20_frame_size(ops.fmt, ops.width, ops.height));
  EXPECT_EQ(st20_rx_get_framebuffer_count(handle.get()), fb_cnt);

  struct st20_rx_tp_pass pass = {};
  EXPECT_LT(st20_rx_timing_parser_critical(handle.get(), &pass), 0);
}

MTL_MARK(St20_rx, session_stats_reset, "st20_tx,st20_rx", "ST20_BASE,QUERY_PARAMS",
         "stats,api_contract,negative",
         "Streams 720p59.94 BPM loopback, verifies non-zero TX/RX session stats, resets "
         "them to zero, and checks null-handle errors.");
TEST(St20_rx, session_stats_reset) {
  auto ctx = st_test_ctx();
  auto m_handle = ctx->handle;
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  auto tx_ctx = mtl_test::make_context(ctx, 0, 3);
  auto rx_ctx = mtl_test::make_context(ctx, 0, 3);
  const St20StreamSpec st{ST20_TYPE_FRAME_LEVEL,
                          ST20_TYPE_FRAME_LEVEL,
                          ST20_PACKING_BPM,
                          ST_FPS_P59_94,
                          1280,
                          720};

  struct st20_tx_ops ops_tx;
  struct st20_rx_ops ops_rx;
  st20_fill_loopback_tx_ops(ops_tx, tx_ctx.get(), st, "st20_stats_tx",
                            udp_port_for_idx(20));
  st20_fill_loopback_rx_ops(ops_rx, rx_ctx.get(), st, "st20_stats_rx",
                            udp_port_for_idx(20));

  ScopedSt20Rx rx_handle(st20_rx_create(m_handle, &ops_rx));
  ScopedSt20Tx tx_handle(st20_tx_create(m_handle, &ops_tx));
  ASSERT_TRUE(static_cast<bool>(rx_handle));
  ASSERT_TRUE(static_cast<bool>(tx_handle));
  st20_set_handle(rx_ctx.get(), rx_handle.get());
  st20_set_handle(tx_ctx.get(), tx_handle.get());

  mtl_test::ScopedMtlStart mtl_run(m_handle);
  ASSERT_GE(mtl_run.start(), 0);
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() { return mtl_test::rx_frames(rx_ctx.get()) >= 5; }, kSt20WarmupTimeoutMs));
  tx_ctx->ready.store(false, std::memory_order_release);
  EXPECT_GE(mtl_run.stop(), 0);

  struct st20_tx_user_stats tx_stats = {};
  struct st20_rx_user_stats rx_stats = {};
  ASSERT_GE(st20_tx_get_session_stats(tx_handle.get(), &tx_stats), 0);
  EXPECT_GT(tx_stats.common.port[MTL_SESSION_PORT_P].frames, 0u);
  EXPECT_GT(tx_stats.common.port[MTL_SESSION_PORT_P].packets, 0u);
  /* DEV_AUTO_START_STOP: mtl_stop() stops nothing and the TX can still send, so a packet
   * can come after the reset; the counters start again below their old values. */
  const struct st20_tx_user_stats tx_before = tx_stats;
  EXPECT_GE(st20_tx_reset_session_stats(tx_handle.get()), 0);
  ASSERT_GE(st20_tx_get_session_stats(tx_handle.get(), &tx_stats), 0);
  EXPECT_LT(tx_stats.common.port[MTL_SESSION_PORT_P].frames,
            tx_before.common.port[MTL_SESSION_PORT_P].frames);
  EXPECT_LT(tx_stats.common.port[MTL_SESSION_PORT_P].packets,
            tx_before.common.port[MTL_SESSION_PORT_P].packets);

  /* Free TX before resetting RX stats so no packets arrive. */
  tx_handle.reset();
  st_usleep(20 * 1000);

  ASSERT_GE(st20_rx_get_session_stats(rx_handle.get(), &rx_stats), 0);
  EXPECT_GT(rx_stats.common.port[MTL_SESSION_PORT_P].bytes, 0u);
  EXPECT_GT(rx_stats.common.port[MTL_SESSION_PORT_P].packets, 0u);
  EXPECT_GT(rx_stats.common.stat_pkts_received, 0u);
  EXPECT_GT(rx_stats.stat_bytes_received, 0u);
  EXPECT_GE(st20_rx_reset_session_stats(rx_handle.get()), 0);
  ASSERT_GE(st20_rx_get_session_stats(rx_handle.get(), &rx_stats), 0);
  EXPECT_EQ(rx_stats.common.port[MTL_SESSION_PORT_P].bytes, 0u);
  EXPECT_EQ(rx_stats.common.port[MTL_SESSION_PORT_P].packets, 0u);
  EXPECT_EQ(rx_stats.common.stat_pkts_received, 0u);
  EXPECT_EQ(rx_stats.stat_bytes_received, 0u);

  EXPECT_LT(st20_tx_get_session_stats(nullptr, &tx_stats), 0);
  EXPECT_LT(st20_tx_reset_session_stats(nullptr), 0);
  EXPECT_LT(st20_rx_get_session_stats(nullptr, &rx_stats), 0);
  EXPECT_LT(st20_rx_reset_session_stats(nullptr), 0);
}

MTL_MARK(St20_rx, timing_parser_critical, "st20_tx,st20_rx", "ST20_BASE,QUERY_PARAMS",
         "timing,pacing,api_contract",
         "Streams 720p59.94 BPM loopback with timing parser enabled and verifies ST "
         "2110-21 critical thresholds.");
TEST(St20_rx, timing_parser_critical) {
  auto ctx = st_test_ctx();
  auto m_handle = ctx->handle;
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  auto tx_ctx = mtl_test::make_context(ctx, 0, 3);
  auto rx_ctx = mtl_test::make_context(ctx, 0, 3);
  const St20StreamSpec st{ST20_TYPE_FRAME_LEVEL,
                          ST20_TYPE_FRAME_LEVEL,
                          ST20_PACKING_BPM,
                          ST_FPS_P59_94,
                          1280,
                          720};

  struct st20_tx_ops ops_tx;
  struct st20_rx_ops ops_rx;
  st20_fill_loopback_tx_ops(ops_tx, tx_ctx.get(), st, "st20_tp_tx", udp_port_for_idx(21));
  st20_fill_loopback_rx_ops(ops_rx, rx_ctx.get(), st, "st20_tp_rx", udp_port_for_idx(21));
  ops_rx.flags |= ST20_RX_FLAG_TIMING_PARSER_META;

  ScopedSt20Rx rx_handle(st20_rx_create(m_handle, &ops_rx));
  ScopedSt20Tx tx_handle(st20_tx_create(m_handle, &ops_tx));
  ASSERT_TRUE(static_cast<bool>(rx_handle));
  ASSERT_TRUE(static_cast<bool>(tx_handle));
  st20_set_handle(rx_ctx.get(), rx_handle.get());
  st20_set_handle(tx_ctx.get(), tx_handle.get());

  mtl_test::ScopedMtlStart mtl_run(m_handle);
  ASSERT_GE(mtl_run.start(), 0);
  /* Timing parser initializes after stream auto-detection on first received frames. */
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() { return mtl_test::rx_frames(rx_ctx.get()) >= 5; }, kSt20WarmupTimeoutMs));

  /* ST 2110-21:2022 §6.3.2 (p7), §7.1.2 (p12), §7.1.4 (p13) for 720p59.94 BPM. */
  struct st20_rx_tp_pass pass = {};
  EXPECT_EQ(st20_rx_timing_parser_critical(rx_handle.get(), &pass), 0);
  EXPECT_EQ(pass.cinst_max_narrow, 4);
  EXPECT_EQ(pass.cinst_max_wide, 16);
  EXPECT_EQ(pass.cinst_min, 0);
  EXPECT_EQ(pass.vrx_max_narrow, 8);
  EXPECT_EQ(pass.vrx_max_wide, 720);
  EXPECT_EQ(pass.vrx_min, 0);
  EXPECT_EQ(pass.tr_offset, 622844);
  EXPECT_EQ(pass.latency_max, 1000000);
  EXPECT_EQ(pass.latency_min, 0);
  EXPECT_EQ(pass.rtp_ts_delta_min, 1501);
  EXPECT_EQ(pass.rtp_ts_delta_max, 1502);
  EXPECT_EQ(pass.rtp_offset_max, 58);
  EXPECT_EQ(pass.rtp_offset_min, -1);

  tx_ctx->ready.store(false, std::memory_order_release);
  EXPECT_GE(mtl_run.stop(), 0);
}

/* At the default quota and with no DMA, one scheduler holds per_sch 1080p59 RX sessions
 * of type and the next takes another. The sessions alternate over the ports, all on port
 * P's NUMA node, so the RX queues of one port do not cap the count. */
static void st20_rx_no_dma_sch_pack_test(enum st20_type type, int per_sch) {
  auto ctx = st_test_ctx();
  auto m_handle = ctx->handle;
  int num_ports = ctx->same_dual_port ? 1 : ctx->para.num_ports;
  int rx_queues = 0;
  for (int i = 0; i < num_ports; i++) rx_queues += ctx->para.rx_queues_cnt[i];
  if (ctx->para.data_quota_mbs_per_sch) GTEST_SKIP() << "a user scheduler quota is set";
  if (ctx->para.num_dma_dev_port) GTEST_SKIP() << "the sessions may get a DMA dev";
  if (rx_queues <= per_sch)
    GTEST_SKIP() << rx_queues << " rx queues are fewer than " << per_sch + 1
                 << " sessions";
  int socket = mtl_get_numa_id(m_handle, MTL_PORT_P);
  ASSERT_GE(socket, 0);
  int sch_cnt = st_test_sch_cnt(ctx);

  auto test_ctx = new tests_context();
  ASSERT_TRUE(test_ctx != nullptr);
  test_ctx->ctx = ctx;
  test_ctx->fb_cnt = 2;
  struct st20_rx_ops ops;
  st20_rx_ops_init(test_ctx, &ops);
  ops.type = type;
  ops.num_port = 1;
  ops.flags |= ST20_RX_FLAG_FORCE_NUMA;
  ops.socket_id = socket;
  ops.notify_slice_ready = [](void*, void*, struct st20_rx_slice_meta*) { return 0; };
  /* slice mode refuses a session without it */
  if (type == ST20_TYPE_SLICE_LEVEL) ops.flags |= ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;

  std::vector<st20_rx_handle> handles;
  std::vector<int> schs;
  for (int i = 0; i <= per_sch; i++) {
    int port = i % num_ports;
    memcpy(ops.ip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[port], MTL_IP_ADDR_LEN);
    (void)snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
                   ctx->para.port[port]);
    ops.udp_port[MTL_SESSION_PORT_P] = udp_port_for_idx(i);
    st20_rx_handle handle = st20_rx_create(m_handle, &ops);
    if (!handle) break;
    handles.push_back(handle);
    schs.push_back(st20_rx_get_sch_idx(handle));
  }
  for (auto it = handles.rbegin(); it != handles.rend(); ++it)
    EXPECT_GE(st20_rx_free(*it), 0);
  delete test_ctx;

  if ((int)schs.size() == per_sch) GTEST_SKIP() << "no lcore for a second scheduler";
  ASSERT_EQ((int)schs.size(), per_sch + 1);
  EXPECT_EQ(std::count(schs.begin(), schs.end() - 1, schs[0]), per_sch);
  EXPECT_NE(schs[per_sch], schs[0]);
  EXPECT_EQ(sch_cnt, st_test_sch_cnt(ctx));
}
/* 11 with dedicated RX queues and cpus and a ring of 512 to 1024, else 8. The operator
 * makes sure of the rest: ice/iavf ports of a bare-metal host whose L3, as the lib counts
 * it for the ports' NUMA node, holds the mbufs of a 1024 ring on each of its RX queues,
 * about 2 MiB a queue; no HW RX timestamps, with which iavf moves a power-of-2 ring by
 * 32; and a --nb_rx_desc that is a multiple of 32, as ice/iavf round the ring up to one.
 * Runs only with --nb_rx_desc, which CI does not pass, so by hand. */
MTL_MARK(St20_rx, no_dma_frame_sessions_per_sch, "st20_rx",
         "ST20_CREATE_FREE,QUERY_PARAMS", "lifecycle,api_contract",
         "Verifies no-DMA 1080p59.94 frame-level RX sessions pack 11 or 8 per scheduler "
         "before spilling to a second scheduler.");
TEST(St20_rx, no_dma_frame_sessions_per_sch) {
  auto ctx = st_test_ctx();
  struct mtl_init_params* p = &ctx->para;
  if (!p->nb_rx_desc) GTEST_SKIP() << "the lib sizes the RX ring, pass --nb_rx_desc";
  for (int i = 0; i < p->num_ports; i++)
    if (p->pmd[i] != MTL_PMD_DPDK_USER)
      MTL_TEST_NA("dpdk_pmd", "port " + std::to_string(i) + " is no DPDK PMD");
  bool l3_fit = !(p->flags & (MTL_FLAG_TASKLET_THREAD | MTL_FLAG_SHARED_RX_QUEUE)) &&
                ctx->rss_mode == MTL_RSS_MODE_NONE;
  bool dense = l3_fit && p->nb_rx_desc >= 512 && p->nb_rx_desc <= 1024;
  st20_rx_no_dma_sch_pack_test(ST20_TYPE_FRAME_LEVEL, dense ? 11 : 8);
}
MTL_MARK(St20_rx, no_dma_slice_sessions_per_sch, "st20_rx",
         "ST20_CREATE_FREE,SLICE_LEVEL,QUERY_PARAMS", "lifecycle,api_contract",
         "Verifies no-DMA 1080p59.94 slice-level RX sessions pack 8 per scheduler before "
         "spilling to a second scheduler.");
TEST(St20_rx, no_dma_slice_sessions_per_sch) {
  st20_rx_no_dma_sch_pack_test(ST20_TYPE_SLICE_LEVEL, 8);
}
