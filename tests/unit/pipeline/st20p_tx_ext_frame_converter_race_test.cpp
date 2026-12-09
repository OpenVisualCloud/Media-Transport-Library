/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * ST20p (video) TX: a converted frame's notify_frame_done fires once, on the
 * thread that finished the conversion, never on the transport's frame_done().
 *
 * With the internal converter, notify_frame_done fires inside put_ext_frame();
 * with a plugin converter, inside convert_put_frame(). With
 * ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE the producer releases every frame,
 * odd ones from the callback and even ones later from its own loop, while
 * another thread spins the transport's next_frame and frame_done, so the release
 * races the transmit in both orders. A lost release shows up as a starved
 * get_frame() or a slot left in use.
 */

#include <gtest/gtest.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

#include "pipeline/st20p_tx_harness.h"

namespace {

constexpr int kFrameCnt = 3;
constexpr int kTarget = 50000;
constexpr auto kRunBudget = std::chrono::seconds(30);

thread_local bool tl_is_producer = false;

/* Skip core 0, which EAL init pins the main thread to. */
inline void pin_worker(std::thread& t, int slot) {
  long nproc = sysconf(_SC_NPROCESSORS_ONLN);
  if (nproc <= 1) return;
  cpu_set_t one;
  CPU_ZERO(&one);
  CPU_SET(1 + (slot % (int)(nproc - 1)), &one);
  pthread_setaffinity_np(t.native_handle(), sizeof(one), &one);
}

struct RaceCtx {
  ut20p_tx_ctx* tx_ctx = nullptr;
  std::vector<uint16_t> deferred; /* touched by the producer thread only */
  std::atomic<int> release_error{0};
  /* seen[opaque] counts done callbacks per frame; opaque is the 1-based frame number */
  std::vector<std::atomic<uint8_t>> seen;
  std::atomic<int> cb_total{0};
  std::atomic<int> cb_other_thread{0};
  std::atomic<int> cb_duplicate{0};
  std::atomic<int> cb_unknown{0};
  RaceCtx() : seen(kTarget + 1) {
    for (auto& s : seen) s.store(0);
  }
};

int OnFrameDone(void* priv, struct st_frame* frame) {
  auto* rc = static_cast<RaceCtx*>(priv);
  rc->cb_total.fetch_add(1, std::memory_order_relaxed);
  if (!tl_is_producer) rc->cb_other_thread.fetch_add(1, std::memory_order_relaxed);
  uintptr_t op = reinterpret_cast<uintptr_t>(frame->opaque);
  if (op == 0 || op > (uintptr_t)kTarget) {
    rc->cb_unknown.fetch_add(1, std::memory_order_relaxed);
  } else if (rc->seen[op].fetch_add(1, std::memory_order_relaxed) >= 1) {
    rc->cb_duplicate.fetch_add(1, std::memory_order_relaxed);
  }
  uint16_t idx = (uint16_t)ut20p_tx_frame_idx(frame);
  if (tl_is_producer && !(op & 1)) {
    rc->deferred.push_back(idx);
  } else if (ut20p_tx_notify_ext_frame_free(rc->tx_ctx, idx) != 0) {
    rc->release_error.fetch_add(1, std::memory_order_relaxed);
  }
  return 0;
}

void ReleaseDeferred(RaceCtx* rc) {
  for (uint16_t idx : rc->deferred) {
    if (ut20p_tx_notify_ext_frame_free(rc->tx_ctx, idx) != 0)
      rc->release_error.fetch_add(1, std::memory_order_relaxed);
  }
  rc->deferred.clear();
}

/* Runs produce(frame, n) for n = 1..kTarget on one thread against a transport
 * thread; produce() returns false on an API error. */
void RunRace(ut20p_tx_ctx* ctx,
             const std::function<bool(struct st_frame*, uintptr_t)>& produce) {
  RaceCtx rc;
  rc.tx_ctx = ctx;
  ut20p_tx_set_notify_frame_done(ctx, OnFrameDone, &rc);

  std::atomic<bool> stop{false};
  std::atomic<int> puts{0};
  std::atomic<bool> api_error{false};
  std::atomic<bool> starved{false};

  auto producer = [&]() {
    tl_is_producer = true;
    const auto start = std::chrono::steady_clock::now();
    for (int n = 1; n <= kTarget; n++) {
      struct st_frame* f = nullptr;
      ReleaseDeferred(&rc);
      /* A slot whose release is lost never comes back, so get_frame() starves. */
      while ((f = ut20p_tx_get_frame(ctx)) == nullptr) {
        if (std::chrono::steady_clock::now() - start > kRunBudget) {
          starved.store(true);
          return;
        }
        sched_yield();
      }
      if (!produce(f, (uintptr_t)n)) api_error.store(true);
      puts.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseDeferred(&rc);
  };

  auto tasklet = [&]() {
    while (!stop.load(std::memory_order_relaxed)) {
      uint16_t idx = 0;
      if (ut20p_tx_next_frame(ctx, &idx) != 0) {
        sched_yield();
        continue;
      }
      ut20p_tx_frame_done(ctx, idx);
    }
  };

  std::thread tp(producer);
  std::thread tt(tasklet);
  pin_worker(tp, 0);
  pin_worker(tt, 1);
  tp.join();
  const auto drain_start = std::chrono::steady_clock::now();
  while (!ut20p_tx_all_free(ctx) &&
         std::chrono::steady_clock::now() - drain_start < std::chrono::seconds(5))
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  stop.store(true);
  tt.join();
  ut20p_tx_set_notify_frame_done(ctx, nullptr, nullptr);

  (void)fprintf(stderr,
                "[converter race] puts=%d cb_total=%d other_thread=%d duplicate=%d "
                "unknown=%d release_error=%d starved=%d\n",
                puts.load(), rc.cb_total.load(), rc.cb_other_thread.load(),
                rc.cb_duplicate.load(), rc.cb_unknown.load(), rc.release_error.load(),
                (int)starved.load());

  EXPECT_FALSE(api_error.load()) << "producing a frame returned an error";
  EXPECT_FALSE(starved.load()) << "get_frame starved: a released slot never came back";
  EXPECT_EQ(rc.release_error.load(), 0) << "notify_ext_frame_free returned an error";
  EXPECT_TRUE(ut20p_tx_all_free(ctx)) << "slot left in use after every release";
  EXPECT_EQ(rc.cb_other_thread.load(), 0)
      << "notify_frame_done fired outside the converting thread";
  EXPECT_EQ(rc.cb_duplicate.load(), 0) << "duplicate notify_frame_done for one frame";
  EXPECT_EQ(rc.cb_unknown.load(), 0) << "notify_frame_done with unknown opaque";
  EXPECT_EQ(rc.cb_total.load(), puts.load()) << "done callbacks != frames";
}

}  // namespace

TEST(St20PipelineTxExtFrameRace, DocumentedConverterModeRaceStress) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";

  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(kFrameCnt);
  ASSERT_NE(ctx, nullptr);
  ut20p_tx_ctx_set_internal_converter(ctx);
  ut20p_tx_ctx_set_manual_release(ctx);

  alignas(64) static uint8_t buf[256];
  RunRace(ctx, [&](struct st_frame* f, uintptr_t n) {
    struct st_ext_frame ext = {};
    ext.addr[0] = buf;
    ext.linesize[0] = 128; /* UYVY 64px * 2 */
    ext.size = sizeof(buf);
    ext.opaque = reinterpret_cast<void*>(n);
    return ut20p_tx_put_ext_frame(ctx, f, &ext) == 0;
  });

  ut20p_tx_ctx_destroy(ctx);
}

TEST(St20PipelineTxExtFrameRace, PluginConverterRaceStress) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";

  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(kFrameCnt);
  ASSERT_NE(ctx, nullptr);
  ut20p_tx_ctx_set_plugin_converter(ctx);
  ut20p_tx_ctx_set_manual_release(ctx);
  for (int i = 0; i < kFrameCnt; i++) ut20p_tx_wire_frame(ctx, i)->data_size = 256;

  RunRace(ctx, [&](struct st_frame* f, uintptr_t n) {
    f->opaque = reinterpret_cast<void*>(n);
    ut20p_tx_set_frame_ready(ctx, ut20p_tx_frame_idx(f));
    struct st20_convert_frame_meta* meta = ut20p_tx_convert_get_frame(ctx);
    return meta && ut20p_tx_convert_put_frame(ctx, meta, 0) == 0;
  });

  ut20p_tx_ctx_destroy(ctx);
}
