/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The frame slot pool that the pipelines share: the scans, the blocking claim, and what
 * ends it. The two stress tests are meant for ThreadSanitizer too; how to run them there
 * is in doc/development/unit_quickstart.md.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "pipeline/st_frame_pool_harness.h"

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

namespace {

constexpr uint64_t kMs = 1000000;
/* No test gets here unless a wake was lost. */
constexpr uint64_t kNeverNs = kMs * 10 * 1000;
constexpr auto kLate = milliseconds(5000);
/* Long enough for a new thread to sleep in its wait. */
constexpr auto kSettle = milliseconds(30);

class StFramePoolTest : public ::testing::Test {
 protected:
  void TearDown() override {
    if (ctx_) ut_fp_destroy(ctx_);
  }
  void Create(int cnt, uint64_t timeout_ns = kNeverNs) {
    ctx_ = ut_fp_create(cnt, timeout_ns);
    ASSERT_NE(ctx_, nullptr);
  }
  int GetFree() {
    return ut_fp_claim_wait(ctx_, UT_FP_APP, -1, UT_FP_FREE, UT_FP_IN_USER);
  }
  int GetReady() {
    return ut_fp_claim_wait(ctx_, UT_FP_CODEC, -1, UT_FP_READY, UT_FP_IN_CODEC);
  }

  ut_fp_ctx* ctx_ = nullptr;
};

} /* namespace */

TEST_F(StFramePoolTest, FindStartsAtTheCursorAndWraps) {
  Create(4);
  ut_fp_set(ctx_, 1, UT_FP_READY);
  ut_fp_set(ctx_, 3, UT_FP_READY);

  EXPECT_EQ(ut_fp_find(ctx_, 0, UT_FP_READY), 1);
  EXPECT_EQ(ut_fp_find(ctx_, 2, UT_FP_READY), 3);
  ut_fp_set(ctx_, 3, UT_FP_FREE);
  EXPECT_EQ(ut_fp_find(ctx_, 2, UT_FP_READY), 1);
  EXPECT_EQ(ut_fp_find(ctx_, 2, UT_FP_IN_CODEC), -1);

  EXPECT_EQ(ut_fp_claim_wait(ctx_, UT_FP_APP, 2, UT_FP_FREE, UT_FP_IN_USER), 2);
}

/* The sequence number wraps after 2^32 frames; the frames before the wrap are older. */
TEST_F(StFramePoolTest, FindOldestFollowsTheSequenceAcrossItsWrap) {
  Create(4);
  const uint32_t seq[] = {1, UINT32_MAX, 0, UINT32_MAX - 1};
  for (int i = 0; i < 4; i++) {
    ut_fp_set_seq(ctx_, i, seq[i]);
    ut_fp_set(ctx_, i, UT_FP_READY);
  }

  for (int want : {3, 1, 2, 0}) {
    EXPECT_EQ(ut_fp_find_oldest(ctx_, UT_FP_READY), want);
    ut_fp_set(ctx_, want, UT_FP_FREE);
  }
  EXPECT_EQ(ut_fp_find_oldest(ctx_, UT_FP_READY), -1);
}

TEST_F(StFramePoolTest, StatStrCountsTheUsedStates) {
  Create(4);
  ut_fp_set(ctx_, 0, UT_FP_READY);
  ut_fp_set(ctx_, 2, UT_FP_IN_CODEC);

  char str[64];
  ut_fp_stat_str(ctx_, str, sizeof(str));
  EXPECT_EQ(std::string(str), "F:2 R:1 C:1 ");
  char small[6];
  ut_fp_stat_str(ctx_, small, sizeof(small));
  EXPECT_EQ(std::string(small), "F:2 R");
}

/* st20p RX can free its frames in a live session, when the detection fails. A scan after
 * that must not read the freed array. */
TEST_F(StFramePoolTest, UninitForgetsTheSlots) {
  Create(4);
  ut_fp_set(ctx_, 1, UT_FP_READY);
  ut_fp_pool_uinit(ctx_);

  EXPECT_EQ(ut_fp_slots(ctx_), nullptr);
  EXPECT_EQ(ut_fp_cnt(ctx_), 0);
  EXPECT_EQ(ut_fp_find_oldest(ctx_, UT_FP_READY), -1);
}

TEST_F(StFramePoolTest, NotifyEndsTheWaitWithTheSlot) {
  Create(1);
  int got = -1;
  std::thread getter([&] { got = GetReady(); });
  std::this_thread::sleep_for(kSettle);
  ut_fp_set(ctx_, 0, UT_FP_READY);
  const auto start = Clock::now();
  ut_fp_notify(ctx_, UT_FP_CODEC);
  getter.join();

  EXPECT_EQ(got, 0);
  EXPECT_EQ(ut_fp_stat(ctx_, 0), UT_FP_IN_CODEC);
  EXPECT_LT(Clock::now() - start, kLate);
}

TEST_F(StFramePoolTest, NoSlotEndsTheWaitAtTheTimeout) {
  Create(1, 20 * kMs);
  ut_fp_set(ctx_, 0, UT_FP_READY);
  const auto start = Clock::now();
  EXPECT_EQ(GetFree(), -1);
  EXPECT_GE(Clock::now() - start, milliseconds(20));
}

/* The slot turns up while the waiter sleeps for the last time, its notify too late:
 * END_CLAIM_AGAIN takes it, END_GIVE_BACK leaves it for the next get. */
TEST_F(StFramePoolTest, SlotThatComesWithTheTimeout) {
  Create(2);
  ut_fp_set(ctx_, 0, UT_FP_IN_CODEC);
  ut_fp_set(ctx_, 1, UT_FP_IN_CODEC);
  ut_fp_set_hook(
      [](ut_fp_step step, void* arg) {
        auto* ctx = static_cast<ut_fp_ctx*>(arg);
        if (step != UT_FP_SLEEP) return;
        ut_fp_set(ctx, 0, UT_FP_READY);
        ut_fp_set(ctx, 1, UT_FP_FREE);
      },
      ctx_);
  EXPECT_EQ(GetReady(), 0);
  ut_fp_set(ctx_, 1, UT_FP_IN_CODEC);
  EXPECT_EQ(GetFree(), -1);
  ut_fp_set_hook(nullptr, nullptr);
  EXPECT_EQ(ut_fp_stat(ctx_, 1), UT_FP_FREE);
}

/* The first claim fails, the one in the wait succeeds, and then destroy starts:
 * END_CLAIM_AGAIN returns the slot, END_GIVE_BACK does not. */
TEST_F(StFramePoolTest, DestroyAfterTheClaimInTheWait) {
  for (auto waiter : {UT_FP_APP, UT_FP_CODEC}) {
    const auto wanted = waiter == UT_FP_APP ? UT_FP_FREE : UT_FP_READY;
    struct Arg {
      ut_fp_ctx* ctx;
      enum ut_fp_stat wanted;
    };
    Create(1);
    Arg arg{ctx_, wanted};
    ut_fp_set(ctx_, 0, UT_FP_IN_CODEC);
    ut_fp_set_hook(
        [](ut_fp_step step, void* p) {
          auto* arg = static_cast<Arg*>(p);
          if (step == UT_FP_LOCK) ut_fp_set(arg->ctx, 0, arg->wanted);
          if (step == UT_FP_UNLOCK) ut_fp_force_destroying(arg->ctx);
        },
        &arg);
    int got = waiter == UT_FP_APP ? GetFree() : GetReady();
    ut_fp_set_hook(nullptr, nullptr);
    EXPECT_EQ(got, waiter == UT_FP_APP ? -1 : 0);
    EXPECT_EQ(ut_fp_stat(ctx_, 0), waiter == UT_FP_APP ? UT_FP_FREE : UT_FP_IN_CODEC);
    ut_fp_destroy(ctx_);
    ctx_ = nullptr;
  }
}

/* ST_FRAME_WAKE_KEPT: the wake waits for the next get, and ends one get only. */
TEST_F(StFramePoolTest, KeptWakeEndsTheNextWaitOnce) {
  Create(1, 200 * kMs);
  ut_fp_wake_block(ctx_, UT_FP_CODEC);

  auto start = Clock::now();
  EXPECT_EQ(GetReady(), -1);
  EXPECT_LT(Clock::now() - start, milliseconds(200));

  start = Clock::now();
  EXPECT_EQ(GetReady(), -1);
  EXPECT_GE(Clock::now() - start, milliseconds(200));
}

/* ST_FRAME_WAKE_WAITING_ONLY: a wake with no thread waiting is gone. */
TEST_F(StFramePoolTest, WakeForWaitingThreadsOnlyDoesNotCutTheNextWait) {
  Create(1, 50 * kMs);
  ut_fp_set(ctx_, 0, UT_FP_READY);
  ut_fp_wake_block(ctx_, UT_FP_APP);
  const auto start = Clock::now();
  EXPECT_EQ(GetFree(), -1);
  EXPECT_GE(Clock::now() - start, milliseconds(50));
}

TEST_F(StFramePoolTest, WakeBlockEndsAWaitInProgress) {
  Create(1);
  ut_fp_set(ctx_, 0, UT_FP_IN_CODEC);
  for (auto waiter : {UT_FP_APP, UT_FP_CODEC}) {
    int got = 0;
    std::thread getter([&] { got = waiter == UT_FP_APP ? GetFree() : GetReady(); });
    std::this_thread::sleep_for(kSettle);
    const auto start = Clock::now();
    ut_fp_wake_block(ctx_, waiter);
    getter.join();
    EXPECT_EQ(got, -1);
    EXPECT_LT(Clock::now() - start, kLate);
  }
}

TEST_F(StFramePoolTest, DestroyEndsEveryWait) {
  Create(1);
  ut_fp_set(ctx_, 0, UT_FP_IN_CODEC);
  std::atomic<int> null{0};
  std::vector<std::thread> getters;
  for (int i = 0; i < 6; i++)
    getters.emplace_back([&, i] {
      if ((i % 2 ? GetFree() : GetReady()) < 0) null++;
    });
  std::this_thread::sleep_for(kSettle);
  const auto start = Clock::now();
  ut_fp_begin_destroy(ctx_);
  for (auto& t : getters) t.join();

  EXPECT_EQ(null, 6);
  EXPECT_LT(Clock::now() - start, kLate);
}

/*
 * One slot and one frame at a time, so no later wake hides a lost one: if the notify
 * falls between the waiter's scan and its sleep and is lost, the get sleeps to its
 * timeout. The delay before each frame moves the notify over that window.
 */
TEST_F(StFramePoolTest, StressHandoffLosesNoWake) {
  constexpr int kHandoffs = 20000;
  for (auto waiter : {UT_FP_APP, UT_FP_CODEC}) {
    Create(1);
    std::atomic<int> got{0};
    std::atomic<bool> late{false};
    std::thread getter([&] {
      while (got < kHandoffs && !late) {
        const auto start = Clock::now();
        int idx = ut_fp_claim_wait(ctx_, waiter, -1, UT_FP_READY, UT_FP_IN_CODEC);
        if (Clock::now() - start > kLate) late = true;
        if (idx < 0) continue;
        ut_fp_set(ctx_, idx, UT_FP_FREE);
        got++;
      }
    });

    uint32_t rand = 1;
    for (int i = 0; i < kHandoffs && !late; i++) {
      while (got != i && !late) std::this_thread::yield();
      rand = rand * 1103515245 + 12345;
      for (volatile uint32_t spin = (rand >> 16) % 4096; spin; spin = spin - 1) {
      }
      ut_fp_set(ctx_, 0, UT_FP_READY);
      ut_fp_notify(ctx_, waiter);
    }
    getter.join();
    EXPECT_FALSE(late) << "waiter " << waiter
                       << ": a get slept through its notify, frame " << got;
    ut_fp_destroy(ctx_);
    ctx_ = nullptr;
  }
}

/*
 * Two threads fill free slots, three take ready ones, one calls wake_block() on both
 * waiters all the time, and the pool is destroyed with all of them in their gets. Each
 * frame must arrive once, each get must return, and ThreadSanitizer must see no thread
 * touch a frame it does not own.
 */
TEST_F(StFramePoolTest, StressWaitersWakeBlockAndDestroy) {
  constexpr int kRounds = 40;
  constexpr int kSlots = 3;
  constexpr int kFrames = 200;

  for (int round = 0; round < kRounds; round++) {
    Create(kSlots);
    std::atomic<bool> stop{false};
    std::atomic<bool> late{false};
    std::atomic<uint64_t> next{0}, sent{0}, received{0};
    std::atomic<int> frames{0};
    std::vector<std::thread> threads;

    auto timed = [&](auto get) {
      const auto start = Clock::now();
      int idx = get();
      if (Clock::now() - start > kLate) late = true;
      return idx;
    };
    for (int i = 0; i < 2; i++)
      threads.emplace_back([&] {
        while (!stop) {
          int idx = timed([&] { return GetFree(); });
          if (idx < 0) continue;
          uint64_t value = ++next;
          *ut_fp_payload(ctx_, idx) = value;
          sent += value;
          ut_fp_set(ctx_, idx, UT_FP_READY);
          ut_fp_notify(ctx_, UT_FP_CODEC);
        }
      });
    for (int i = 0; i < 3; i++)
      threads.emplace_back([&] {
        while (!stop) {
          int idx = timed([&] { return GetReady(); });
          if (idx < 0) continue;
          received += *ut_fp_payload(ctx_, idx);
          *ut_fp_payload(ctx_, idx) = 0;
          frames++;
          ut_fp_set(ctx_, idx, UT_FP_FREE);
          ut_fp_notify(ctx_, UT_FP_APP);
        }
      });
    threads.emplace_back([&] {
      while (!stop) {
        ut_fp_wake_block(ctx_, UT_FP_APP);
        ut_fp_wake_block(ctx_, UT_FP_CODEC);
        std::this_thread::yield();
      }
    });

    while (frames < kFrames && !late) std::this_thread::yield();
    stop = true;
    ut_fp_begin_destroy(ctx_);
    for (auto& t : threads) t.join();

    uint64_t left = 0;
    for (int i = 0; i < kSlots; i++) {
      if (ut_fp_stat(ctx_, i) == UT_FP_READY)
        left += *ut_fp_payload(ctx_, i);
      else
        EXPECT_EQ(ut_fp_stat(ctx_, i), UT_FP_FREE) << "round " << round << " slot " << i;
    }
    EXPECT_FALSE(late) << "round " << round << ": a get slept to its timeout";
    EXPECT_EQ(sent, received + left) << "round " << round;
    ut_fp_destroy(ctx_);
    ctx_ = nullptr;
    if (HasFailure()) return;
  }
}
