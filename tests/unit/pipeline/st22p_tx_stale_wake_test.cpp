/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * ST22p TX pipeline blocking get_frame() stale-wake and destroy regression tests.
 *
 * With ST22P_TX_FLAG_BLOCK_GET, each frame done once set a wake flag, also
 * when no thread waits. A later get_frame() that found no free frame saw the
 * old flag, skipped the wait, and returned NULL at once, while the transport was
 * about to free a frame. The FFmpeg mtl_st22p muxer (3 frame buffers) stopped
 * after 4 frames with "st22p_tx_get_frame timeout" and EIO.
 */

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "pipeline/st22p_tx_harness.h"

TEST(St22PipelineTxBlocking, StaleWakeDoesNotSkipTheWait) {
  ASSERT_EQ(ut22p_tx_init(), 0) << "EAL init failed";

  constexpr int kFrameCnt = 3;
  constexpr uint64_t kBlockTimeoutNs = 2ULL * 1000 * 1000 * 1000; /* 2 s */

  ut22p_tx_ctx* ctx = ut22p_tx_ctx_create(kFrameCnt);
  ASSERT_NE(ctx, nullptr);
  ut22p_tx_ctx_enable_blocking(ctx, kBlockTimeoutNs);

  /* The app holds all 3 frames. */
  struct st_frame* frames[kFrameCnt];
  for (int i = 0; i < kFrameCnt; i++) {
    frames[i] = ut22p_tx_get_frame(ctx);
    ASSERT_NE(frames[i], nullptr) << "frame " << i;
  }

  /* The transport sends frame 0. Its frame done wakes a get_frame() that no
   * thread is in, so the wake stays pending. */
  uint16_t idx;
  ASSERT_EQ(ut22p_tx_put_frame(ctx, frames[0]), 0);
  ASSERT_EQ(ut22p_tx_next_frame(ctx, &idx), 0);
  ASSERT_EQ(ut22p_tx_frame_done(ctx, idx), 0);

  /* The free frame is there, so this get does not wait and the stale wake
   * stays set. */
  frames[0] = ut22p_tx_get_frame(ctx);
  ASSERT_NE(frames[0], nullptr);

  /* Frame 1 goes to the transport, which frees it after 100 ms. */
  ASSERT_EQ(ut22p_tx_put_frame(ctx, frames[1]), 0);
  int release_ret[2] = {-1, -1};
  std::thread transport([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    uint16_t i;
    release_ret[0] = ut22p_tx_next_frame(ctx, &i);
    release_ret[1] = ut22p_tx_frame_done(ctx, i);
  });

  /* No frame is free now. The get must wait for the frame done of frame 1,
   * not return NULL on the stale wake of frame 0. */
  struct st_frame* frame = ut22p_tx_get_frame(ctx);
  transport.join();

  EXPECT_EQ(release_ret[0], 0);
  EXPECT_EQ(release_ret[1], 0);
  EXPECT_NE(frame, nullptr)
      << "get_frame returned NULL at once on a stale wake instead of waiting "
         "for the frame the transport freed";

  ut22p_tx_ctx_destroy(ctx);
}

TEST(St22PipelineTxBlocking, DestroyEndsEveryBlockedGet) {
  ASSERT_EQ(ut22p_tx_init(), 0) << "EAL init failed";

  constexpr int kFrameCnt = 1;
  constexpr uint64_t kBlockTimeoutNs = 2ULL * 1000 * 1000 * 1000; /* 2 s */

  ut22p_tx_ctx* ctx = ut22p_tx_ctx_create(kFrameCnt);
  ASSERT_NE(ctx, nullptr);
  ut22p_tx_ctx_enable_blocking(ctx, kBlockTimeoutNs);
  ut22p_tx_ctx_enable_encode_blocking(ctx, kBlockTimeoutNs);

  struct st_frame* held = ut22p_tx_get_frame(ctx);
  ASSERT_NE(held, nullptr);

  struct st_frame* frames[2] = {};
  uint64_t elapsed_ns[2] = {};
  auto getter = [&](int i) {
    const auto t0 = std::chrono::steady_clock::now();
    frames[i] = ut22p_tx_get_frame(ctx);
    elapsed_ns[i] = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  };
  std::thread g0(getter, 0);
  std::thread g1(getter, 1);

  std::this_thread::sleep_for(std::chrono::milliseconds(80));
  ut22p_tx_begin_destroy(ctx);
  g0.join();
  g1.join();

  for (int i = 0; i < 2; i++) {
    EXPECT_EQ(frames[i], nullptr) << "getter " << i;
    EXPECT_LT(elapsed_ns[i], kBlockTimeoutNs / 2)
        << "destroy did not end the wait of getter " << i;
  }

  ut22p_tx_ctx_destroy(ctx);
}

/* Two frames done before either of two blocked gets runs: each takes one. */
TEST(St22PipelineTxBlocking, TwoFrameDonesWakeTwoWaiters) {
  ASSERT_EQ(ut22p_tx_init(), 0) << "EAL init failed";

  constexpr uint64_t kBlockTimeoutNs = 5ULL * 1000 * 1000 * 1000; /* 5 s */

  ut22p_tx_ctx* ctx = ut22p_tx_ctx_create(2);
  ASSERT_NE(ctx, nullptr);
  ut22p_tx_ctx_enable_blocking(ctx, kBlockTimeoutNs);
  ut22p_tx_ctx_allow_frames_done_at_once(ctx);

  uint16_t idx[2];
  for (int i = 0; i < 2; i++) {
    struct st_frame* frame = ut22p_tx_get_frame(ctx);
    ASSERT_NE(frame, nullptr) << "frame " << i;
    ASSERT_EQ(ut22p_tx_put_frame(ctx, frame), 0);
    ASSERT_EQ(ut22p_tx_next_frame(ctx, &idx[i]), 0);
  }

  struct st_frame* got[2] = {nullptr, nullptr};
  std::thread waiters[2];
  for (int i = 0; i < 2; i++)
    waiters[i] = std::thread([&, i]() { got[i] = ut22p_tx_get_frame(ctx); });
  const bool blocked = ut22p_tx_wait_blocked(ctx, 2);

  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(ut22p_tx_frames_done_at_once(ctx, idx, 2), 0);
  for (auto& waiter : waiters) waiter.join();
  const auto elapsed = std::chrono::steady_clock::now() - t0;

  EXPECT_TRUE(blocked);
  EXPECT_NE(got[0], nullptr);
  EXPECT_NE(got[1], nullptr);
  EXPECT_LT(elapsed, std::chrono::nanoseconds(kBlockTimeoutNs) / 2)
      << "one waiter slept until its timeout with a free frame in the pipeline";

  ut22p_tx_ctx_destroy(ctx);
}

namespace {

/* The app holds both frames, and a get_frame() has found none, but does not wait yet. */
class St22pTxLostWakeTest : public ::testing::Test {
 public:
  void SetUp() override {
    ASSERT_EQ(ut22p_tx_init(), 0) << "EAL init failed";
    ctx = ut22p_tx_ctx_create(2);
    ASSERT_NE(ctx, nullptr);
    ut22p_tx_ctx_enable_blocking(ctx, kTimeoutNs);
    for (auto& f : held) {
      f = ut22p_tx_get_frame(ctx);
      ASSERT_NE(f, nullptr);
    }
  }
  void TearDown() override {
    ut22p_tx_ctx_destroy(ctx);
  }

  static constexpr uint64_t kTimeoutNs = 2ULL * 1000 * 1000 * 1000;
  static constexpr auto kSoon = std::chrono::milliseconds(500);
  ut22p_tx_ctx* ctx = nullptr;
  struct st_frame* held[2] = {};
};

}  // namespace

TEST_F(St22pTxLostWakeTest, AbortJustBeforeTheWait) {
  ut22p_tx_before_lock(
      [](void* arg) {
        auto* t = static_cast<St22pTxLostWakeTest*>(arg);
        EXPECT_EQ(ut22p_tx_put_frame_abort(t->ctx, t->held[0]), 0);
      },
      this);
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(ut22p_tx_get_frame(ctx), held[0]);
  EXPECT_LT(std::chrono::steady_clock::now() - start, kSoon);
}

TEST_F(St22pTxLostWakeTest, ShorterTimeoutJustBeforeTheWait) {
  ut22p_tx_before_lock(
      [](void* arg) {
        auto* ctx = static_cast<ut22p_tx_ctx*>(arg);
        EXPECT_EQ(ut22p_tx_set_block_timeout(ctx, 0), 0);
        ut22p_tx_wake_block(ctx);
      },
      ctx);
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(ut22p_tx_get_frame(ctx), nullptr);
  EXPECT_LT(std::chrono::steady_clock::now() - start, kSoon);
}
