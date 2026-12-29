/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pipeline TX notify_frame_late on the transport-late path: the transport
 * session calls the late callback it was registered with, passing the priv
 * it was created with (the pipeline ctx). The app must still see ops.priv.
 *
 * TxLateFrameTest runs a user-paced frame through the pipeline and the real transport
 * session: each late frame reaches the app as one callback, dropped or sent.
 */

#include <gtest/gtest.h>

#include <ostream>
#include <string>

#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st22p_tx_harness.h"
#include "pipeline/st30p_tx_harness.h"
#include "pipeline/st40p_tx_harness.h"
#include "session/st20_tx_harness.h"
#include "session/st40_tx_harness.h"

namespace {

struct LateSpy {
  int calls = 0;
  void* priv = nullptr;
  uint64_t epoch_skipped = 0;
};

LateSpy g_late;

int OnFrameLate(void* priv, uint64_t epoch_skipped) {
  g_late.calls++;
  g_late.priv = priv; /* recorded only: a wrong priv must not be dereferenced */
  g_late.epoch_skipped = epoch_skipped;
  return 0;
}

constexpr uint64_t kEpochSkipped = 3;

}  // namespace

TEST(PipelineTxNotifyFrameLate, St20pTransportLateReachesAppPriv) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  int app_priv;
  g_late = LateSpy();
  ut20p_tx_set_notify_frame_late(ctx, OnFrameLate, &app_priv);

  EXPECT_EQ(ut20p_tx_transport_report_late(ctx, kEpochSkipped), 0);
  EXPECT_EQ(g_late.calls, 1);
  EXPECT_EQ(g_late.priv, &app_priv);
  EXPECT_EQ(g_late.epoch_skipped, kEpochSkipped);

  ut20p_tx_ctx_destroy(ctx);
}

TEST(PipelineTxNotifyFrameLate, St30pTransportLateReachesAppPriv) {
  ASSERT_EQ(ut30p_tx_init(), 0) << "EAL init failed";
  ut30p_tx_ctx* ctx = ut30p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  int app_priv;
  g_late = LateSpy();
  ut30p_tx_set_notify_frame_late(ctx, OnFrameLate, &app_priv);

  EXPECT_EQ(ut30p_tx_transport_report_late(ctx, kEpochSkipped), 0);
  EXPECT_EQ(g_late.calls, 1);
  EXPECT_EQ(g_late.priv, &app_priv);
  EXPECT_EQ(g_late.epoch_skipped, kEpochSkipped);

  ut30p_tx_ctx_destroy(ctx);
}

TEST(PipelineTxNotifyFrameLate, St40pTransportLateReachesAppPriv) {
  ASSERT_EQ(ut40p_tx_init(), 0) << "EAL init failed";
  ut40p_tx_ctx* ctx = ut40p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  int app_priv;
  g_late = LateSpy();
  ut40p_tx_set_notify_frame_late(ctx, OnFrameLate, &app_priv);

  EXPECT_EQ(ut40p_tx_transport_report_late(ctx, kEpochSkipped), 0);
  EXPECT_EQ(g_late.calls, 1);
  EXPECT_EQ(g_late.priv, &app_priv);
  EXPECT_EQ(g_late.epoch_skipped, kEpochSkipped);

  ut40p_tx_ctx_destroy(ctx);
}

TEST(PipelineTxNotifyFrameLate, St22pTransportLateReachesAppPriv) {
  ASSERT_EQ(ut22p_tx_init(), 0) << "EAL init failed";
  ut22p_tx_ctx* ctx = ut22p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  int app_priv;
  g_late = LateSpy();
  ut22p_tx_set_notify_frame_late(ctx, OnFrameLate, &app_priv);

  EXPECT_EQ(ut22p_tx_transport_report_late(ctx, kEpochSkipped), 0);
  EXPECT_EQ(g_late.calls, 1);
  EXPECT_EQ(g_late.priv, &app_priv);
  EXPECT_EQ(g_late.epoch_skipped, kEpochSkipped);

  ut22p_tx_ctx_destroy(ctx);
}

namespace {

constexpr uint64_t kPeriodNs = 1000000; /* of both session harnesses */
constexpr uint64_t kCurEpoch = 10;

struct LateCase {
  const char* name;
  bool drop_when_late;
  uint64_t frame_tai;
  uint64_t now;
  bool sent;
  int late_calls;
  uint64_t epoch_skipped;
};

void PrintTo(const LateCase& c, std::ostream* os) {
  *os << c.name;
}

struct AppSpy {
  int done_calls = 0;
  enum st_frame_status status = ST_FRAME_STATUS_MAX;
  int late_calls = 0;
  uint64_t epoch_skipped = 0;
};

template <typename Frame>
int SpyFrameDone(void* priv, Frame* frame) {
  auto* app = static_cast<AppSpy*>(priv);
  app->done_calls++;
  app->status = frame->status;
  return 0;
}

int SpyFrameLate(void* priv, uint64_t epoch_skipped) {
  auto* app = static_cast<AppSpy*>(priv);
  app->late_calls++;
  app->epoch_skipped = epoch_skipped;
  return 0;
}

class TxLateFrameTest : public ::testing::TestWithParam<LateCase> {
 protected:
  void ExpectReported(bool sent) {
    const LateCase& c = GetParam();
    EXPECT_EQ(sent, c.sent);
    EXPECT_EQ(app_.done_calls, 1);
    EXPECT_EQ(app_.status, c.sent ? ST_FRAME_STATUS_COMPLETE : ST_FRAME_STATUS_DROPPED);
    EXPECT_EQ(app_.late_calls, c.late_calls);
    EXPECT_EQ(app_.epoch_skipped, c.epoch_skipped);
  }
  AppSpy app_;
};

/* 0.9 periods late: DROP_WHEN_LATE still sends it, but its nearest epoch is past */
constexpr uint64_t kGraceTai = kCurEpoch * kPeriodNs - 600000;
constexpr uint64_t kGraceNow = kGraceTai + 900000;
constexpr uint64_t kNow = kCurEpoch * kPeriodNs;

const LateCase kLateCases[] = {
    {"LateIsSent", false, 5 * kPeriodNs, kNow, true, 1, 5},
    {"LateIsDropped", true, 5 * kPeriodNs, kNow, false, 1, 0},
    {"LateInGracePeriodIsSent", true, kGraceTai, kGraceNow, true, 1, 1},
    {"InCurrentEpoch", true, kNow, kNow + kPeriodNs - 1, true, 0, 0},
    {"Ahead", true, kNow + kPeriodNs, kNow, true, 0, 0},
};

std::string LateCaseName(const ::testing::TestParamInfo<LateCase>& info) {
  return info.param.name;
}

}  // namespace

TEST_P(TxLateFrameTest, St20pReportsItOnce) {
  const LateCase& c = GetParam();
  ASSERT_EQ(ut_txv_init(), 0) << "EAL init failed";
  ut20p_tx_ctx* pipe = ut20p_tx_ctx_create(1);
  ASSERT_NE(pipe, nullptr);
  ut_txv_ctx* session = ut_txv_create();
  ASSERT_NE(session, nullptr);

  ut20p_tx_ctx_set_user_pacing(pipe);
  if (c.drop_when_late) ut20p_tx_ctx_set_drop_when_late(pipe, kPeriodNs, c.now);
  ut20p_tx_set_notify_frame_done(pipe, SpyFrameDone<struct st_frame>, &app_);
  ut20p_tx_set_notify_frame_late(pipe, SpyFrameLate, &app_);
  ut_txv_set_app_ops(session, ut20p_tx_transport_ops_of(pipe));
  ut_txv_set_cur_epochs(session, kCurEpoch - 1);
  ut_txv_set_mock_ptp_time(session, c.now);

  struct st_frame* frame = ut20p_tx_get_frame(pipe);
  ASSERT_NE(frame, nullptr);
  frame->tfmt = ST10_TIMESTAMP_FMT_TAI;
  frame->timestamp = c.frame_tai;
  ASSERT_EQ(ut20p_tx_put_frame(pipe, frame), 0);
  uint64_t tsc = 0, ptp = 0;
  ExpectReported(
      ut_txv_run_frame_tasklet(session, ST10_TIMESTAMP_FMT_TAI, 0, &tsc, &ptp) == 0);
  EXPECT_EQ(ut20p_tx_all_free(pipe), 1);

  ut_txv_destroy(session);
  ut20p_tx_ctx_destroy(pipe);
}

TEST_P(TxLateFrameTest, St40pReportsItOnce) {
  const LateCase& c = GetParam();
  ASSERT_EQ(ut_txa_init(), 0) << "EAL init failed";
  ut40p_tx_ctx* pipe = ut40p_tx_ctx_create(1);
  ASSERT_NE(pipe, nullptr);
  ut_txa_ctx* session = ut_txa_create();
  ASSERT_NE(session, nullptr);

  ut40p_tx_ctx_set_user_pacing(pipe);
  if (c.drop_when_late) ut40p_tx_ctx_set_drop_when_late(pipe, kPeriodNs, c.now);
  ut40p_tx_set_notify_frame_done(pipe, SpyFrameDone<struct st40_frame_info>, &app_);
  ut40p_tx_set_notify_frame_late(pipe, SpyFrameLate, &app_);
  ut_txa_set_app_ops(session, ut40p_tx_transport_ops_of(pipe));
  ut_txa_set_cur_epochs(session, kCurEpoch - 1);
  ut_txa_set_mock_ptp_time(session, c.now);

  struct st40_frame_info* frame = ut40p_tx_get_frame(pipe);
  ASSERT_NE(frame, nullptr);
  frame->tfmt = ST10_TIMESTAMP_FMT_TAI;
  frame->timestamp = c.frame_tai;
  ASSERT_EQ(ut40p_tx_put_frame(pipe, frame), 0);
  uint64_t tsc = 0;
  ExpectReported(ut_txa_run_frame_tasklet(session, ST10_TIMESTAMP_FMT_TAI, 0, &tsc) == 0);
  EXPECT_EQ(ut40p_tx_all_free(pipe), 1);

  ut_txa_destroy(session);
  ut40p_tx_ctx_destroy(pipe);
}

INSTANTIATE_TEST_SUITE_P(PipelineTx, TxLateFrameTest, ::testing::ValuesIn(kLateCases),
                         LateCaseName);
