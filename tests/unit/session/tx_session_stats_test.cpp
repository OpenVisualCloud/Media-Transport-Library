/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The stats get and reset of an ST30 or ST40 TX session. The tasklet holds the session's
 * lock while it calls the app back, so they must not take it.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*TxSessionStatsApiTest*'
 */

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <string>

#include "session/st30_tx_harness.h"
#include "session/st40_tx_harness.h"
#include "session/stderr_capture.h"

namespace {

constexpr uint64_t kPeriodNs = 1000000; /* of both session harnesses */
constexpr uint64_t kLateTai = 8 * kPeriodNs;

struct St30 {
  using Ctx = ut_txa30_ctx;
  using Ops = st30_tx_ops;
  using Meta = st30_tx_frame_meta;
  using Stats = st30_tx_user_stats;
  static constexpr auto Init = ut_txa30_init;
  static constexpr auto Create = ut_txa30_create;
  static constexpr auto Destroy = ut_txa30_destroy;
  static constexpr auto SetOps = ut_txa30_set_app_ops;
  static constexpr auto Handle = ut_txa30_handle;
  static constexpr auto Counters = ut_txa30_user_stats;
  static constexpr auto Get = ut_txa30_get_session_stats;
  static constexpr auto Reset = ut_txa30_reset_session_stats;
  static constexpr auto LogStat = ut_txa30_log_stat;
  static int RunLateFrame(Ctx* ctx) {
    ut_txa30_set_user_pacing(ctx, true);
    ut_txa30_set_mock_ptp_time(ctx, 10 * kPeriodNs);
    return ut_txa30_run_frame_tasklet_locked(ctx, kLateTai);
  }
};

struct St40 {
  using Ctx = ut_txa_ctx;
  using Ops = st40_tx_ops;
  using Meta = st40_tx_frame_meta;
  using Stats = st40_tx_user_stats;
  static constexpr auto Init = ut_txa_init;
  static constexpr auto Create = ut_txa_create;
  static constexpr auto Destroy = ut_txa_destroy;
  static constexpr auto SetOps = ut_txa_set_app_ops;
  static constexpr auto Handle = ut_txa_handle;
  static constexpr auto Counters = ut_txa_user_stats;
  static constexpr auto Get = st40_tx_get_session_stats;
  static constexpr auto Reset = st40_tx_reset_session_stats;
  static constexpr auto LogStat = ut_txa_log_stat;
  static int RunLateFrame(Ctx* ctx) {
    uint64_t tsc = 0;
    ut_txa_set_cur_epochs(ctx, 5); /* the next free epoch is long past */
    ut_txa_set_mock_ptp_time(ctx, 10 * kPeriodNs);
    return ut_txa_run_frame_tasklet(ctx, ST10_TIMESTAMP_FMT_TAI, 0, &tsc);
  }
};

template <typename M>
class TxSessionStatsApiTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, M::Init());
    ctx_ = M::Create();
    ASSERT_NE(nullptr, ctx_);
  }
  void TearDown() override {
    if (other_.valid()) other_.wait(); /* it still uses the session */
    if (ctx_) M::Destroy(ctx_);
  }

  /* counts scale * (i + 1) on field i, so a field read from the wrong place shows */
  void Count(uint64_t scale) {
    auto* f = reinterpret_cast<uint64_t*>(M::Counters(ctx_));
    for (size_t i = 0; i < kFields; i++) f[i] += scale * (i + 1);
  }
  void ExpectGet(uint64_t scale) {
    typename M::Stats got;
    ASSERT_EQ(0, M::Get(M::Handle(ctx_), &got));
    const auto* f = reinterpret_cast<const uint64_t*>(&got);
    for (size_t i = 0; i < kFields; i++)
      EXPECT_EQ(scale * (i + 1), f[i]) << "field " << i;
  }

  /* In a callback: first another thread makes the calls, as one that waits for the
   * session's lock then ends after the callback and does not hang the test. */
  void UseStats(int* served) {
    if (hung_) return;
    auto calls = [this] {
      typename M::Stats got;
      return !M::Get(M::Handle(ctx_), &got) && !M::Reset(M::Handle(ctx_));
    };
    other_ = std::async(std::launch::async, calls);
    hung_ = other_.wait_for(std::chrono::seconds(2)) != std::future_status::ready;
    if (!hung_ && other_.get() && calls()) (*served)++;
  }

  static TxSessionStatsApiTest* Self(void* priv) {
    return static_cast<TxSessionStatsApiTest*>(priv);
  }
  static int GetNextFrame(void* priv, uint16_t* idx, typename M::Meta* meta) {
    *idx = 0;
    meta->tfmt = ST10_TIMESTAMP_FMT_TAI;
    meta->timestamp = kLateTai;
    Self(priv)->UseStats(&Self(priv)->in_next_);
    return 0;
  }
  static int FrameDone(void* priv, uint16_t, typename M::Meta*) {
    Self(priv)->UseStats(&Self(priv)->in_done_);
    return 0;
  }
  static int FrameLate(void* priv, uint64_t) {
    Self(priv)->UseStats(&Self(priv)->in_late_);
    return 0;
  }

  static constexpr size_t kFields = sizeof(typename M::Stats) / sizeof(uint64_t);
  typename M::Ctx* ctx_ = nullptr;
  std::future<bool> other_;
  bool hung_ = false;
  int in_next_ = 0;
  int in_done_ = 0;
  int in_late_ = 0;
};

using Media = ::testing::Types<St30, St40>;
TYPED_TEST_SUITE(TxSessionStatsApiTest, Media);

TYPED_TEST(TxSessionStatsApiTest, WorksInEachCallbackOfTheSession) {
  typename TypeParam::Ops ops = {};
  ops.priv = this;
  ops.get_next_frame = this->GetNextFrame;
  ops.notify_frame_done = this->FrameDone;
  ops.notify_frame_late = this->FrameLate;
  TypeParam::SetOps(this->ctx_, &ops);

  ASSERT_EQ(0, TypeParam::RunLateFrame(this->ctx_));

  EXPECT_GE(this->in_next_, 1);
  EXPECT_EQ(this->in_done_, 1);
  EXPECT_EQ(this->in_late_, 1);
}

TYPED_TEST(TxSessionStatsApiTest, GetCountsEveryFieldFromTheLastReset) {
  this->Count(1000);
  this->ExpectGet(1000);
  ASSERT_EQ(0, TypeParam::Reset(TypeParam::Handle(this->ctx_)));
  this->ExpectGet(0);
  this->Count(1);
  this->ExpectGet(1);
  ASSERT_EQ(0, TypeParam::Reset(TypeParam::Handle(this->ctx_)));
  this->Count(2);
  this->ExpectGet(2);
}

/* The periodic log keeps deltas against its own snapshot of the counters. */
TYPED_TEST(TxSessionStatsApiTest, ResetLeavesThePeriodicLogWhole) {
  auto* counters = TypeParam::Counters(this->ctx_);
  counters->common.stat_epoch_drop = 3;
  TypeParam::LogStat(this->ctx_);

  counters->common.stat_epoch_drop += 4;
  ASSERT_EQ(0, TypeParam::Reset(TypeParam::Handle(this->ctx_)));
  counters->common.stat_epoch_drop += 5;
  std::string log =
      ut_session::capture_stderr([this] { TypeParam::LogStat(this->ctx_); });
  EXPECT_NE(std::string::npos, log.find("epoch drop 9")) << log;
}

}  // namespace
