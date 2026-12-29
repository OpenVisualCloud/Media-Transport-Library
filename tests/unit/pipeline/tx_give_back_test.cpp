/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * A frame the app gives back unsent is free again, and the TX pipelines say so as for a
 * frame that was sent: they wake a blocked get_frame() and call notify_frame_available.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*PipelineTxGiveBack*'
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st22p_tx_harness.h"
#include "pipeline/st30p_tx_harness.h"
#include "pipeline/st40p_tx_harness.h"

namespace {

#define UT_PIPE(NAME, prefix)                                              \
  struct NAME {                                                            \
    using Ctx = prefix##_ctx;                                              \
    static constexpr auto Init = prefix##_init;                            \
    static constexpr auto Create = prefix##_ctx_create;                    \
    static constexpr auto Destroy = prefix##_ctx_destroy;                  \
    static constexpr auto EnableBlocking = prefix##_ctx_enable_blocking;   \
    static constexpr auto WaitBlocked = prefix##_wait_blocked;             \
    static constexpr auto SetNotify = prefix##_set_notify_frame_available; \
    static constexpr auto Get = prefix##_get_frame;                        \
    static constexpr auto Abort = prefix##_put_frame_abort;                \
    static constexpr const char* kName = #NAME;                            \
  }
UT_PIPE(St20p, ut20p_tx);
UT_PIPE(St22p, ut22p_tx);
UT_PIPE(St30p, ut30p_tx);
UT_PIPE(St40p, ut40p_tx);
#undef UT_PIPE

constexpr auto kBlockTimeout = std::chrono::seconds(5);

/* A pipeline of one frame, which the app holds. */
template <typename P>
class PipelineTxGiveBack : public ::testing::Test {
 protected:
  using Frame = decltype(P::Get(nullptr));

  void SetUp() override {
    ASSERT_EQ(P::Init(), 0);
    ctx_ = P::Create(1);
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    P::Destroy(ctx_);
  }
  void HoldTheFrame() {
    held_ = P::Get(ctx_);
    ASSERT_NE(held_, nullptr);
  }
  /* give_back() frees the frame while another thread is blocked in get_frame() */
  template <typename GiveBack>
  void ExpectWakes(GiveBack give_back) {
    P::EnableBlocking(ctx_, std::chrono::nanoseconds(kBlockTimeout).count());
    ASSERT_NO_FATAL_FAILURE(HoldTheFrame());
    Frame got = nullptr;
    std::thread getter([&] { got = P::Get(ctx_); });
    const bool blocked = P::WaitBlocked(ctx_, 1);

    const auto t0 = std::chrono::steady_clock::now();
    give_back(held_);
    getter.join();

    EXPECT_TRUE(blocked);
    EXPECT_NE(got, nullptr);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, kBlockTimeout / 2)
        << "get_frame slept until its timeout with the frame free";
  }
  /* give_back() frees the frame of an app that does not block */
  template <typename GiveBack>
  void ExpectNotifies(GiveBack give_back) {
    int calls = 0;
    P::SetNotify(ctx_, [](void* priv) { return ++*static_cast<int*>(priv), 0; }, &calls);
    ASSERT_NO_FATAL_FAILURE(HoldTheFrame());

    give_back(held_);

    EXPECT_EQ(calls, 1);
  }

  typename P::Ctx* ctx_ = nullptr;
  Frame held_ = nullptr;
};

struct PipeName {
  template <typename P>
  static std::string GetName(int) {
    return P::kName;
  }
};
using Pipes = ::testing::Types<St20p, St22p, St30p, St40p>;
TYPED_TEST_SUITE(PipelineTxGiveBack, Pipes, PipeName);

TYPED_TEST(PipelineTxGiveBack, AnAbortWakesABlockedGet) {
  this->ExpectWakes(
      [this](auto* frame) { EXPECT_EQ(TypeParam::Abort(this->ctx_, frame), 0); });
}

TYPED_TEST(PipelineTxGiveBack, AnAbortNotifiesTheApp) {
  this->ExpectNotifies(
      [this](auto* frame) { EXPECT_EQ(TypeParam::Abort(this->ctx_, frame), 0); });
}

/* st20p frees a frame whose user meta does not fit it */
class St20PipelineTxGiveBack : public PipelineTxGiveBack<St20p> {
 protected:
  void PutTooMuchMeta(struct st_frame* frame) {
    frame->user_meta = meta_.data();
    frame->user_meta_size = meta_.size();
    EXPECT_EQ(ut20p_tx_put_frame(ctx_, frame), -EIO);
  }
  std::vector<uint8_t> meta_ = std::vector<uint8_t>(size_t{64} * 1024);
};

TEST_F(St20PipelineTxGiveBack, ARefusedPutWakesABlockedGet) {
  ExpectWakes([this](struct st_frame* frame) { PutTooMuchMeta(frame); });
}

TEST_F(St20PipelineTxGiveBack, ARefusedPutNotifiesTheApp) {
  ExpectNotifies([this](struct st_frame* frame) { PutTooMuchMeta(frame); });
}

}  // namespace
