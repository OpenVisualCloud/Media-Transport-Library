/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <mtl/mtl_gpu_api.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

#include "core/test_fixture.hpp"
#include "st20/st20_common.h"
#include "test_harness.hpp"

/* A 1080p59.94 BPM loopback whose RX frames the NIC, the GPU or both write. */

namespace {

using ScopedSt20Tx = mtl_test::ScopedHandle<st20_tx_handle, st20_tx_free>;
using ScopedSt20Rx = mtl_test::ScopedHandle<st20_rx_handle, st20_rx_free>;
using ScopedGpu = std::unique_ptr<struct mtl_gpu, int (*)(mtl_gpu_handle)>;

constexpr uint16_t kUdpPort = 6970;
constexpr int kTimeoutMs = 20000;
/* one session has it at a time, so the next one binds the same queue again */
constexpr int kRxSessions = 2;
/* 1080p: 4115 packets a frame, and as many spare slots; more frames than the default */
constexpr uint16_t kFrames = 4;
constexpr uint32_t kSlots = 24000;

/* why MTL refused the split, from its log */
struct SplitLogTap {
  static inline std::atomic<bool> no_split{false};
  static inline std::atomic<bool> no_p2p{false};

  static void printer(enum mtl_log_level /*level*/, const char* format, ...) {
    char buf[512];
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    if (n < 0) return;
    /* no split on this port, or a DPDK that cannot split by length */
    if (strstr(buf, "no dedicated hdr split rx queue") != nullptr ||
        strstr(buf, "rte_eth_rx_queue_setup fail") != nullptr)
      no_split.store(true, std::memory_order_release);
    if (strstr(buf, "the NIC cannot reach the GPU memory") != nullptr)
      no_p2p.store(true, std::memory_order_release);
    (void)fputs(buf, stderr);
  }

  SplitLogTap() {
    no_split.store(false, std::memory_order_relaxed);
    no_p2p.store(false, std::memory_order_relaxed);
    mtl_set_log_printer(printer);
  }
  ~SplitLogTap() {
    mtl_set_log_printer(nullptr);
  }
  SplitLogTap(const SplitLogTap&) = delete;
  SplitLogTap& operator=(const SplitLogTap&) = delete;
};

enum class RxFrames {
  kSlotted,    /* MTL_HDR_SPLIT_UDP */
  kContiguous, /* MTL_HDR_SPLIT_ST2110 */
  kGpuSplit,   /* MTL_HDR_SPLIT_ST2110 to GPU memory */
  kGpuShared,  /* the CPU copies the pixels to memory that the GPU shares */
};

void RunRxSession(struct st_tests_context* ctx, tests_context* tx_ctx,
                  const St20StreamSpec& st, RxFrames frames, mtl_gpu_handle gpu) {
  auto rx_ctx = mtl_test::make_context(ctx, 0, kFrames, true);
  struct st20_rx_ops ops = {};

  st20_fill_loopback_rx_ops(ops, rx_ctx.get(), st, "hdr_split_rx", kUdpPort);
  ops.packing = st.packing;
  ops.notify_frame_ready = st20_digest_rx_frame_ready;
  if (frames != RxFrames::kGpuShared) ops.flags |= ST20_RX_FLAG_HDR_SPLIT;
  if (gpu) {
    ops.gpu_direct_framebuffer_in_vram_device_address = true;
    ops.gpu_context = gpu;
  }
  ScopedSt20Rx rx_handle(st20_rx_create(ctx->handle, &ops));
  if (!rx_handle && SplitLogTap::no_split)
    MTL_TEST_NA("hdr_split", "the RX port has no buffer split");
  if (!rx_handle && SplitLogTap::no_p2p)
    MTL_TEST_NA("gpu", "the IOMMU or the PCIe tree keeps the NIC from the GPU memory");
  ASSERT_TRUE(static_cast<bool>(rx_handle));

  rx_ctx->frame_time = static_cast<double>(NS_PER_S) / st_frame_rate(ops.fps);
  st20_bind_rx_digest_ctx(rx_ctx.get(), tx_ctx, rx_handle.get(), st);
  if (frames == RxFrames::kSlotted) rx_ctx->hdr_split_pkt_len = 1260; /* BPM */
  rx_ctx->sync_frames = gpu != nullptr;
  mtl_test::ScopedWorker rx_worker(rx_ctx.get(),
                                   std::thread(st20_digest_rx_frame_check, rx_ctx.get()));

  EXPECT_TRUE(mtl_test::wait_until(
      [&]() {
        return mtl_test::rx_frames(rx_ctx.get()) >= kSt20MinRxFrames &&
               mtl_test::sha_checked_frames(rx_ctx.get()) >= kSt20MinShaFrames;
      },
      kTimeoutMs))
      << "frames " << mtl_test::rx_frames(rx_ctx.get()) << ", digests "
      << mtl_test::sha_checked_frames(rx_ctx.get());
  rx_worker.stop();
  st20_rx_drain_bufq_put_framebuff(rx_ctx.get());
  EXPECT_EQ(mtl_test::relaxed_load(&rx_ctx->sha_fail_cnt), 0);
}

void RunLoopback(struct st_tests_context* ctx, uint64_t (*ptp_now)(void*),
                 RxFrames frames) {
  SplitLogTap log_tap;
  ScopedGpu gpu(nullptr, mtl_gpu_uninit);

  MTL_TEST_REQUIRE_PORTS(ctx, 2);
  MTL_TEST_REQUIRE_DPDK_PMD(ctx, MTL_PORT_P);
  if (frames == RxFrames::kGpuSplit || frames == RxFrames::kGpuShared) {
    gpu.reset(mtl_gpu_init(0, 0));
    if (!gpu) MTL_TEST_NA("gpu", "no Level Zero GPU, or MTL is built without it");
  }
  /* within the 16 queues of an iavf VF */
  for (int i = 0; i < MTL_PORT_MAX; i++) {
    ctx->para.tx_queues_cnt[i] = 4;
    ctx->para.rx_queues_cnt[i] = 4;
  }
  if (frames != RxFrames::kGpuShared) {
    ctx->para.nb_rx_hdr_split_queues = 1;
    ctx->para.hdr_split_slots = kSlots;
  }
  if (frames == RxFrames::kSlotted) ctx->para.hdr_split_mode = MTL_HDR_SPLIT_UDP;
  /* an ice PF restarts the port for a rate limit, which MTL refuses with a split queue */
  ctx->para.pacing = ST21_TX_PACING_WAY_TSC;
  ctx->para.ptp_get_time_fn = ptp_now;
  ctx->para.flags &= ~MTL_FLAG_DEV_AUTO_START_STOP;
  ctx->handle = mtl_init(&ctx->para);
  if (!ctx->handle && SplitLogTap::no_split)
    MTL_TEST_NA("hdr_split", "the DPDK cannot split by length");
  ASSERT_NE(ctx->handle, nullptr);

  const St20StreamSpec st{ST20_TYPE_FRAME_LEVEL,
                          ST20_TYPE_FRAME_LEVEL,
                          ST20_PACKING_BPM,
                          ST_FPS_P59_94,
                          1920,
                          1080,
                          false,
                          ST20_FMT_YUV_422_10BIT};
  auto tx_ctx = mtl_test::make_context(ctx, 0, TEST_SHA_HIST_NUM, true);
  tx_ctx->ready.store(false, std::memory_order_relaxed);
  struct st20_tx_ops ops_tx = {};
  st20_fill_loopback_tx_ops(ops_tx, tx_ctx.get(), st, "hdr_split_tx", kUdpPort);
  ScopedSt20Tx tx_handle(st20_tx_create(ctx->handle, &ops_tx));
  ASSERT_TRUE(static_cast<bool>(tx_handle));
  st20_init_tx_digest_frames(ctx->handle, tx_ctx.get(), tx_handle.get(), st);
  if (::testing::Test::HasFatalFailure()) return;
  st20_set_handle(tx_ctx.get(), tx_handle.get());
  tx_ctx->ready.store(true, std::memory_order_release);

  const int started = mtl_start(ctx->handle);
  if (started < 0 && SplitLogTap::no_split)
    MTL_TEST_NA("hdr_split", "the DPDK cannot split by length");
  ASSERT_GE(started, 0);
  for (int i = 0; i < kRxSessions; i++) {
    SCOPED_TRACE(i);
    RunRxSession(ctx, tx_ctx.get(), st, frames, gpu.get());
    if (::testing::Test::HasFatalFailure() || ::testing::Test::IsSkipped()) break;
  }
  tx_ctx->ready.store(false, std::memory_order_release);
  EXPECT_GE(mtl_stop(ctx->handle), 0);
}

}  // namespace

/* Replaces --hdr_split CLI flag and always-skipped St20_rx.digest_hdr_split. */
MTL_MARK(NoCtxTest, init_mode_st20_rx_hdr_split, "mtl_init,st20_tx,st20_rx",
         "INIT_MODE,HDR_SPLIT", "lifecycle,integrity",
         "Receives 1080p59.94 with ST20_RX_FLAG_HDR_SPLIT in two sessions, one after the "
         "other, on one header split queue; the SHA256 of the pixels in the slots must "
         "match.");
MTL_NEEDS(NoCtxTest, init_mode_st20_rx_hdr_split, "pf_pair,hdr_split");
TEST_F(NoCtxTest, init_mode_st20_rx_hdr_split) {
  RunLoopback(ctx, FakePtpClockNow, RxFrames::kSlotted);
}

MTL_MARK(NoCtxTest, st20_rx_hdr_split_st2110, "mtl_init,st20_tx,st20_rx",
         "INIT_MODE,HDR_SPLIT", "lifecycle,integrity",
         "Receives 1080p59.94 with MTL_HDR_SPLIT_ST2110 in two sessions, one after the "
         "other, on one header split queue; the SHA256 of each contiguous frame must "
         "match.");
MTL_NEEDS(NoCtxTest, st20_rx_hdr_split_st2110, "pf_pair,hdr_split");
TEST_F(NoCtxTest, st20_rx_hdr_split_st2110) {
  RunLoopback(ctx, FakePtpClockNow, RxFrames::kContiguous);
}

MTL_MARK(NoCtxTest, st20_rx_hdr_split_gpu, "mtl_init,mtl_gpu,st20_tx,st20_rx",
         "INIT_MODE,HDR_SPLIT,GPU", "lifecycle,integrity",
         "Receives 1080p59.94 with MTL_HDR_SPLIT_ST2110 into GPU memory in two sessions, "
         "one after the other; the SHA256 of each frame must match after "
         "st20_rx_sync_framebuff().");
MTL_NEEDS(NoCtxTest, st20_rx_hdr_split_gpu, "pf_pair,hdr_split,gpu");
TEST_F(NoCtxTest, st20_rx_hdr_split_gpu) {
  RunLoopback(ctx, FakePtpClockNow, RxFrames::kGpuSplit);
}

MTL_MARK(
    NoCtxTest, st20_rx_gpu_shared, "mtl_init,mtl_gpu,st20_tx,st20_rx", "GPU",
    "lifecycle,integrity",
    "Receives 1080p59.94 without header split into memory that the GPU shares, in two "
    "sessions, one after the other; the SHA256 of each frame must match.");
MTL_NEEDS(NoCtxTest, st20_rx_gpu_shared, "vf_pair,gpu");
TEST_F(NoCtxTest, st20_rx_gpu_shared) {
  RunLoopback(ctx, FakePtpClockNow, RxFrames::kGpuShared);
}
