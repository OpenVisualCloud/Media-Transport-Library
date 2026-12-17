/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>

#include "core/test_fixture.hpp"

namespace {

constexpr int kFrames = 4;
constexpr uint16_t kFbCnt = 2;
/* 2 s of a 30 fps stream of 4 or 5 packets is 240 or 300 packets. */
constexpr uint64_t kMinTxPackets = 100;

/* Written from the scheduler thread, read by the test thread. */
struct TinyFrameState {
  std::atomic<int> taken{0};
  std::atomic<int> done{0};
};

int tinyNextFrame(void* priv, uint16_t* next_frame_idx,
                  struct st20_tx_frame_meta* /*meta*/) {
  auto* st = static_cast<TinyFrameState*>(priv);
  const int frame = st->taken.load(std::memory_order_relaxed);
  if (frame - st->done.load(std::memory_order_acquire) >= kFbCnt) return -EBUSY;
  *next_frame_idx = frame % kFbCnt;
  st->taken.store(frame + 1, std::memory_order_relaxed);
  return 0;
}

int tinyFrameDone(void* priv, uint16_t /*frame_idx*/,
                  struct st20_tx_frame_meta* /*meta*/) {
  static_cast<TinyFrameState*>(priv)->done.fetch_add(1, std::memory_order_release);
  return 0;
}

struct St20TxFree {
  void operator()(st20_tx_handle handle) const {
    st20_tx_free(handle);
  }
};
using St20TxPtr = std::unique_ptr<st_tx_video_session_handle_impl, St20TxFree>;

/* A 64x32, BPM, 30 fps frame-level TX session on TEST_PORT_1. */
St20TxPtr createTinyTx(st_tests_context* ctx, TinyFrameState* st, enum st20_fmt fmt,
                       uint32_t flags) {
  struct st20_tx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.name = "st20_tx_tiny";
  ops.priv = st;
  ops.num_port = 1;
  memcpy(ops.dip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
         MTL_IP_ADDR_LEN);
  (void)snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
                 ctx->para.port[MTL_PORT_P]);
  ops.udp_port[MTL_SESSION_PORT_P] = 20010;
  ops.pacing = ST21_PACING_NARROW;
  ops.type = ST20_TYPE_FRAME_LEVEL;
  ops.packing = ST20_PACKING_BPM;
  ops.width = 64;
  ops.height = 32;
  ops.fps = ST_FPS_P30;
  ops.fmt = fmt;
  ops.payload_type = 112;
  ops.flags = flags;
  ops.framebuff_cnt = kFbCnt;
  ops.get_next_frame = tinyNextFrame;
  ops.notify_frame_done = tinyFrameDone;
  return St20TxPtr(st20_tx_create(ctx->handle, &ops));
}

/* Starts the instance, then waits up to 2 s for kFrames frames done. */
void runTinyTx(st_tests_context* ctx, TinyFrameState& st) {
  ASSERT_EQ(mtl_start(ctx->handle), 0);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (st.done.load() < kFrames && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

/* Auto pacing (RL on a VF), DISABLE_BULK: 2 s of the stream must leave the port. */
void tinyRlFallbackCase(st_tests_context* ctx, enum st20_fmt fmt) {
  TinyFrameState st;
  St20TxPtr tx = createTinyTx(ctx, &st, fmt, ST20_TX_FLAG_DISABLE_BULK);
  ASSERT_NE(tx, nullptr);
  ASSERT_EQ(mtl_reset_port_stats(ctx->handle, MTL_PORT_P), 0);
  runTinyTx(ctx, st);
  if (::testing::Test::HasFatalFailure()) return;
  std::this_thread::sleep_for(std::chrono::seconds(2));
  struct mtl_port_status stats = {};
  ASSERT_EQ(mtl_get_port_stats(ctx->handle, MTL_PORT_P, &stats), 0);
  EXPECT_GE(stats.tx_packets, kMinTxPackets) << "frames done: " << st.done.load();
}

}  // namespace

/* st20_tx_tiny_frame_default_bulk
 * Config:    TSC pacing, initDefaultContext(). One st20 frame-level TX session on
 *            TEST_PORT_1: 64x32 YUV 4:2:2 10-bit, BPM, 30 fps, the default bulk, so
 *            each frame has 5 packets.
 * Expect:    kFrames frames done within 2 s.
 * Bug:       SDBQ-4507: the TX ring of a frame of fewer than 8 packets holds 3 packets,
 *            and a bulk of 4 packets never fits in it. A NoCtx case, so that its
 *            stalled session runs in a process of its own: in a shared process, the
 *            sessions after it got no frames.
 */
MTL_MARK(NoCtxTest, st20_tx_tiny_frame_default_bulk, "mtl_init,st20_tx",
         "ST20_BASE,FRAME_LEVEL", "api_contract,lifecycle",
         "Send 5-packet frames with the default bulk and expect each frame done.");
MTL_KNOWN_BUG(NoCtxTest, st20_tx_tiny_frame_default_bulk,
              "SDBQ-4507: a 4-packet bulk does not fit the ring of a tiny frame");
TEST_F(NoCtxTest, st20_tx_tiny_frame_default_bulk) {
  ctx->para.pacing = ST21_TX_PACING_WAY_TSC;
  initDefaultContext();

  TinyFrameState st;
  St20TxPtr tx = createTinyTx(ctx, &st, ST20_FMT_YUV_422_10BIT, 0);
  ASSERT_NE(tx, nullptr);
  runTinyTx(ctx, st);
  if (HasFatalFailure()) return;
  EXPECT_GE(st.done.load(), kFrames) << "frames taken: " << st.taken.load();
}

/* st20_tx_tiny_frame_rl_fallback_8bit, st20_tx_tiny_frame_rl_fallback_10bit
 * Config:    initDefaultContext() (auto pacing: RL on a VF). One st20 frame-level TX
 *            session on TEST_PORT_1: 64x32 YUV 4:2:2 8-bit (4 packets each frame) or
 *            10-bit (5 packets), BPM, 30 fps, DISABLE_BULK (no SDBQ-4507).
 * Expect:    the port sends kMinTxPackets in 2 s after the frames start.
 * Bug:       SDBQ-4508: RL training fails for such a frame, and the TSC fallback sends
 *            no frame. NoCtx cases, so that the queue state of the fallback stays in
 *            their own process: in a shared process, the 1080p sessions after it got
 *            no frames.
 */
MTL_MARK(NoCtxTest, st20_tx_tiny_frame_rl_fallback_8bit, "mtl_init,st20_tx",
         "ST20_BASE,FRAME_LEVEL,FORMAT", "api_contract,pacing",
         "Send 4-packet YUV 4:2:2 8-bit frames with auto pacing and expect the port to "
         "send them.");
MTL_KNOWN_BUG(NoCtxTest, st20_tx_tiny_frame_rl_fallback_8bit,
              "SDBQ-4508: RL training fails on a tiny frame, and TSC sends no frame");
TEST_F(NoCtxTest, st20_tx_tiny_frame_rl_fallback_8bit) {
  initDefaultContext();
  tinyRlFallbackCase(ctx, ST20_FMT_YUV_422_8BIT);
}

MTL_MARK(NoCtxTest, st20_tx_tiny_frame_rl_fallback_10bit, "mtl_init,st20_tx",
         "ST20_BASE,FRAME_LEVEL,FORMAT", "api_contract,pacing",
         "Send 5-packet YUV 4:2:2 10-bit frames with auto pacing and expect the port to "
         "send them.");
MTL_KNOWN_BUG(NoCtxTest, st20_tx_tiny_frame_rl_fallback_10bit,
              "SDBQ-4508: RL training fails on a tiny frame, and TSC sends no frame");
TEST_F(NoCtxTest, st20_tx_tiny_frame_rl_fallback_10bit) {
  initDefaultContext();
  tinyRlFallbackCase(ctx, ST20_FMT_YUV_422_10BIT);
}
