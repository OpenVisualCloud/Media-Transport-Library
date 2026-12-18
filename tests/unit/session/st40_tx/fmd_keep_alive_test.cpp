/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * ST40_TX_FLAG_FMD_KEEP_ALIVE against ST 2110-41:2024 §5.1: a packet at least every
 * 500 ms, a zero-item packet allowed. Gaps are on scheduled TX time, not wire egress.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St40TxFmdKeepAlive*'
 */

#include <arpa/inet.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "session/st40_tx_harness.h"
#include "st2110/st_err.h"
#include "st40_api.h"

namespace {
constexpr uint32_t kDit = 0x2a5a5a;
constexpr size_t kRtpBaseLen = 12;
constexpr uint64_t kMs = 1000ull * 1000;
constexpr uint64_t kLimitNs = 400 * kMs; /* the flag's bound, 100 ms under §5.1 */
constexpr uint64_t kNoFloodNs =
    300 * kMs; /* a keep-alive comes N - 1 epochs or more late */
constexpr uint64_t kStartNs = 1000ull * 1000 * kMs;
constexpr uint64_t kStepNs = 100 * kMs / 1000;

struct Pkt {
  uint64_t tsc;  /* the TSC stamp */
  uint64_t sent; /* the mock TSC of the visit that sent it */
  std::vector<uint8_t> rtp;
};

uint16_t be16_at(const uint8_t* p) {
  uint16_t v;
  memcpy(&v, p, sizeof(v));
  return ntohs(v);
}

uint32_t be32_at(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return ntohl(v);
}

bool zero_item(const Pkt& p) {
  return p.rtp.size() == kRtpBaseLen;
}
}  // namespace

class St40TxFmdKeepAliveTest : public ::testing::Test {
 protected:
  ut_txa_ctx* ctx_ = nullptr;
  std::vector<uint8_t> data_ = std::vector<uint8_t>(13, 0x5a);
  std::vector<Pkt> pkts_[2]; /* P, R */
  uint64_t now_ = 0;         /* TSC */
  int64_t ptp_offset_ = 0;   /* PTP - TSC */
  bool app_time_ = false;    /* the app gives PTP + app_offset_ as each frame time */
  int64_t app_offset_ = 0;

  void SetUp() override {
    ASSERT_EQ(ut_txa_init(), 0);
    ctx_ = ut_txa_create();
    ASSERT_NE(ctx_, nullptr);
  }

  void TearDown() override {
    ut_txa_destroy(ctx_);
  }

  uint64_t ptp() const {
    return now_ + ptp_offset_;
  }

  void set_time(uint64_t ns) {
    now_ = ns;
    ut_txa_set_mock_ptp_time(ctx_, ptp());
    ut_txa_set_mock_tsc_time(ctx_, ns);
    if (app_time_)
      ut_txa_set_app_timestamp(ctx_, ST10_TIMESTAMP_FMT_TAI, ptp() + app_offset_);
  }

  /* A frame level FMD session at `fps` that starts now; its app gives `frames` frames. */
  void start(enum st_fps fps, bool keep_alive, int frames) {
    ut_txa_destroy(ctx_);
    ctx_ = ut_txa_create();
    ASSERT_NE(ctx_, nullptr);
    pkts_[0].clear();
    pkts_[1].clear();
    ptp_offset_ = 0;
    app_time_ = false;
    set_time(kStartNs);
    ASSERT_EQ(ut_txa_prepare_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, 0, 1), 0);
    ASSERT_EQ(ut_txa_set_fps(ctx_, fps), 0);
    ut_txa_set_fmd(ctx_, kDit, 1);
    ASSERT_EQ(ut_txa_init_hdr(ctx_, 0), 0);
    ut_txa_set_keep_alive(ctx_, keep_alive);
    ut_txa_reset_pacing_epoch(ctx_);
    ut_txa_set_frame_payload(ctx_, data_.data(), static_cast<uint32_t>(data_.size()));
    ut_txa_set_frame_count(ctx_, frames);
  }

  /* One tasklet visit; collects the pkts of each leg and returns the tasklet result. */
  int visit(int legs = 1) {
    std::vector<uint8_t> b(2048);
    struct ut_txa_pkt_meta meta;
    int ret = ut_txa_step_frame_tasklet(ctx_);

    for (int leg = 0; leg < legs; leg++) {
      for (int len;
           (len = ut_txa_pop_port_packet(ctx_, static_cast<enum mtl_session_port>(leg),
                                         &meta, b.data(), b.size())) >= 0;)
        pkts_[leg].push_back(
            {meta.tsc, now_,
             std::vector<uint8_t>(
                 b.begin() + static_cast<std::ptrdiff_t>(ut_txa_udp_hdr_len()),
                 b.begin() + len)});
    }
    return ret;
  }

  /* A visit every kStepNs, PTP and TSC together. */
  void run(uint64_t duration_ns, int legs = 1) {
    const uint64_t end = now_ + duration_ns;

    for (; now_ < end; set_time(now_ + kStepNs)) visit(legs);
  }

  /* The TSC target of the first keep-alive of a 59.94 fps session with no frame. */
  uint64_t first_keep_alive_tsc() {
    start(ST_FPS_P59_94, true, 0);
    run(1000 * kMs);
    return pkts_[0].empty() ? 0 : pkts_[0][0].tsc;
  }

  /* A 59.94 fps USER_PACING session, at 1 ms before `due`, whose app now gives one frame
   * with the time `frame_tai`. */
  void frame_before(uint64_t due, uint64_t frame_tai, bool keep_alive,
                    bool exact = false) {
    start(ST_FPS_P59_94, keep_alive, 0);
    ut_txa_set_user_pacing(ctx_, true);
    ut_txa_set_exact_user_pacing(ctx_, exact);
    run(due - kStartNs - kMs);
    ut_txa_set_app_timestamp(ctx_, ST10_TIMESTAMP_FMT_TAI, frame_tai);
    ut_txa_set_frame_count(ctx_, 1);
  }

  /* The longest TSC time with no pkt from `from` to now_. */
  uint64_t max_gap(uint64_t from) const {
    uint64_t gap = 0, last = from;
    for (const auto& p : pkts_[0]) {
      gap = std::max(gap, p.sent - last);
      last = p.sent;
    }
    return std::max(gap, now_ - last);
  }

  /* The shortest TSC time from a pkt to the next keep-alive. */
  uint64_t min_keep_alive_gap() const {
    uint64_t gap = UINT64_MAX;
    for (size_t i = 1; i < pkts_[0].size(); i++)
      if (zero_item(pkts_[0][i]))
        gap = std::min(gap, pkts_[0][i].sent - pkts_[0][i - 1].sent);
    return gap;
  }

  /* The TX time and RTP timestamp of each frame pkt. */
  std::vector<std::pair<uint64_t, uint32_t>> frames() const {
    std::vector<std::pair<uint64_t, uint32_t>> f;
    for (const auto& p : pkts_[0])
      if (!zero_item(p)) f.emplace_back(p.tsc, be32_at(&p.rtp[4]));
    return f;
  }

  /* TX at an epoch start, rounded to the 90 kHz clock, with the RTP timestamp of it. */
  static void expect_on_epoch_grid(const Pkt& p, enum st_fps fps) {
    const double period = 1e9 / st_frame_rate(fps);
    const double epoch = std::round(static_cast<double>(p.tsc) / period);
    EXPECT_NEAR(static_cast<double>(p.tsc), std::floor(epoch * period), 1e9 / 90000);
    EXPECT_EQ(be32_at(&p.rtp[4]), st10_tai_to_media_clk(p.tsc, 90000));
  }
};

/* Without the flag an app with no frame sends nothing, as before the flag. */
TEST_F(St40TxFmdKeepAliveTest, NoFramesNoFlagSendsNothing) {
  for (enum st_fps fps : {ST_FPS_P59_94, ST_FPS_P23_98}) {
    SCOPED_TRACE(::testing::Message() << "fps " << fps);
    start(fps, false, 0);

    run(2000 * kMs);

    EXPECT_TRUE(pkts_[0].empty());
    EXPECT_EQ(ut_txa_stat_build_ret_code(ctx_), -STI_FRAME_APP_GET_FRAME_BUSY);
    EXPECT_EQ(ut_txa_stat_fmd_keep_alive(ctx_), 0u);
  }
}

/* An idle session that waits for its keep-alive still reports that no frame came */
TEST_F(St40TxFmdKeepAliveTest, WaitForKeepAliveReportsNoFrame) {
  start(ST_FPS_P59_94, true, 0);

  run(100 * kMs);

  EXPECT_TRUE(pkts_[0].empty());
  EXPECT_EQ(ut_txa_stat_build_ret_code(ctx_), -STI_FRAME_APP_GET_FRAME_BUSY);
}

class St40TxFmdKeepAliveFpsTest : public St40TxFmdKeepAliveTest,
                                  public ::testing::WithParamInterface<enum st_fps> {};

/* §5.1 with no frame for 2 s: zero-item pkts with marker 0 on the epoch grid, the seq
 * contiguous, less than kLimitNs from the start, from pkt to pkt and to the end. */
TEST_P(St40TxFmdKeepAliveFpsTest, NoFramesKeepsGapsUnderLimit) {
  start(GetParam(), true, 0);

  run(2000 * kMs);

  ASSERT_GE(pkts_[0].size(), 5u);
  EXPECT_LT(max_gap(kStartNs), kLimitNs);
  EXPECT_EQ(ut_txa_stat_fmd_keep_alive(ctx_), pkts_[0].size());
  for (size_t i = 0; i < pkts_[0].size(); i++) {
    const Pkt& p = pkts_[0][i];
    SCOPED_TRACE(::testing::Message() << "pkt " << i);
    ASSERT_TRUE(zero_item(p)) << p.rtp.size() << " bytes";
    EXPECT_EQ(p.rtp[0], 0x80);
    EXPECT_FALSE(p.rtp[1] & 0x80) << "marker";
    EXPECT_EQ(be16_at(&p.rtp[2]), i) << "seq";
    expect_on_epoch_grid(p, GetParam());
  }
}

INSTANTIATE_TEST_SUITE_P(AllFps, St40TxFmdKeepAliveFpsTest,
                         ::testing::Values(ST_FPS_P59_94, ST_FPS_P50, ST_FPS_P29_97,
                                           ST_FPS_P25, ST_FPS_P119_88, ST_FPS_P120,
                                           ST_FPS_P100, ST_FPS_P60, ST_FPS_P30,
                                           ST_FPS_P24, ST_FPS_P23_98),
                         [](const ::testing::TestParamInfo<enum st_fps>& info) {
                           return "Fps" + std::to_string(static_cast<int>(info.param));
                         });

/* The frame times of the app: none, one frame time ahead (USER_PACING), off the epoch
 * grid (EXACT_USER_PACING), the RTP timestamp only (USER_TIMESTAMP). */
enum class AppTime { kNone, kUserPacing, kExactUserPacing, kUserTimestamp };

std::string app_time_name(const ::testing::TestParamInfo<AppTime>& info) {
  static const char* const names[] = {"None", "UserPacing", "ExactUserPacing",
                                      "UserTimestamp"};
  return names[static_cast<int>(info.param)];
}

class St40TxFmdKeepAliveTimingTest : public St40TxFmdKeepAliveTest,
                                     public ::testing::WithParamInterface<AppTime> {
 protected:
  void set_app_time(enum st_fps fps) {
    const int64_t frame_ns = static_cast<int64_t>(1e9 / st_frame_rate(fps));
    app_time_ = GetParam() != AppTime::kNone;
    app_offset_ = GetParam() == AppTime::kUserPacing ? frame_ns
                  : GetParam() == AppTime::kExactUserPacing
                      ? frame_ns + static_cast<int64_t>(300 * kMs / 1000)
                      : 0;
    ut_txa_set_user_pacing(ctx_, GetParam() == AppTime::kUserPacing ||
                                     GetParam() == AppTime::kExactUserPacing);
    ut_txa_set_exact_user_pacing(ctx_, GetParam() == AppTime::kExactUserPacing);
    ut_txa_set_user_timestamp(ctx_, GetParam() == AppTime::kUserTimestamp);
    set_time(now_);
  }
};

/* Frames for 1.2 s, none for 2 s, frames again for 1.2 s: the frames keep the TX time and
 * RTP timestamp they have without the flag, and keep-alives fill only the time with no
 * frame. */
TEST_P(St40TxFmdKeepAliveTimingTest, FramesKeepTheirTiming) {
  for (enum st_fps fps : {ST_FPS_P59_94, ST_FPS_P23_98}) {
    std::vector<std::pair<uint64_t, uint32_t>> frames[2];
    for (bool keep_alive : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "fps " << fps << " keep_alive " << keep_alive);
      const int per_s = static_cast<int>(st_frame_rate(fps));
      start(fps, keep_alive, per_s);
      set_app_time(fps);
      run(1200 * kMs);
      run(2000 * kMs);
      ut_txa_set_frame_count(ctx_, 2 * per_s);
      run(1200 * kMs);

      size_t first_ka = SIZE_MAX, last_ka = 0, n_ka = 0;
      for (size_t i = 0; i < pkts_[0].size(); i++) {
        const Pkt& p = pkts_[0][i];
        if (zero_item(p)) {
          first_ka = std::min(first_ka, i);
          last_ka = i;
          n_ka++;
        } else {
          frames[keep_alive].emplace_back(p.tsc, be32_at(&p.rtp[4]));
        }
      }
      EXPECT_EQ(frames[keep_alive].size(), static_cast<size_t>(2 * per_s));
      if (!keep_alive) {
        EXPECT_EQ(n_ka, 0u);
        continue;
      }
      EXPECT_LT(max_gap(kStartNs), kLimitNs);
      ASSERT_GT(n_ka, 0u);
      EXPECT_EQ(last_ka - first_ka + 1, n_ka) << "a frame between two keep-alives";
      EXPECT_EQ(first_ka, static_cast<size_t>(per_s)) << "a keep-alive between frames";
      EXPECT_EQ(ut_txa_stat_fmd_keep_alive(ctx_), n_ka);
    }
    EXPECT_EQ(frames[0], frames[1]) << "fps " << fps;
  }
}

INSTANTIATE_TEST_SUITE_P(AppTimes, St40TxFmdKeepAliveTimingTest,
                         ::testing::Values(AppTime::kNone, AppTime::kUserPacing,
                                           AppTime::kExactUserPacing,
                                           AppTime::kUserTimestamp),
                         app_time_name);

class St40TxFmdKeepAlivePtpStepTest : public St40TxFmdKeepAliveTest,
                                      public ::testing::WithParamInterface<uint64_t> {};

/* PTP steps back with the TSC unchanged: the keep-alives stay less than kLimitNs apart on
 * the TSC, and none comes at once after another. */
TEST_P(St40TxFmdKeepAlivePtpStepTest, PtpStepBackKeepsGapsWithNoFlood) {
  start(ST_FPS_P59_94, true, 0);
  run(1000 * kMs);
  ptp_offset_ -= static_cast<int64_t>(GetParam());

  run(2000 * kMs);

  ASSERT_GE(pkts_[0].size(), 7u);
  EXPECT_LT(max_gap(kStartNs), kLimitNs);
  EXPECT_GT(min_keep_alive_gap(), kNoFloodNs);
}

INSTANTIATE_TEST_SUITE_P(Steps, St40TxFmdKeepAlivePtpStepTest,
                         ::testing::Values(200 * kMs, 2000 * kMs),
                         [](const ::testing::TestParamInfo<uint64_t>& info) {
                           return std::to_string(info.param / kMs) + "ms";
                         });

/* A USER_PACING time 2 s ahead, which the session sends at once, then no frame. */
TEST_F(St40TxFmdKeepAliveTest, FarUserTimeKeepsGapsWithNoFlood) {
  start(ST_FPS_P59_94, true, 1);
  ut_txa_set_user_pacing(ctx_, true);
  app_time_ = true;
  app_offset_ = 2000 * kMs;
  set_time(now_);

  run(3000 * kMs);

  ASSERT_EQ(frames().size(), 1u);
  ASSERT_GE(pkts_[0].size(), 8u);
  EXPECT_LT(max_gap(kStartNs), kLimitNs);
  EXPECT_GT(min_keep_alive_gap(), kNoFloodNs);
}

/* USER_PACING times 500 ms late, which the session sends at once: the next keep-alive
 * comes a full count of epochs after the last frame, and the keep-alive RTP timestamps
 * step uniformly (ST 2110-10:2022 §7.4). */
TEST_F(St40TxFmdKeepAliveTest, LateUserTimesGetNoKeepAliveAtOnce) {
  start(ST_FPS_P59_94, true, 10);
  ut_txa_set_user_pacing(ctx_, true);
  app_time_ = true;
  app_offset_ = -static_cast<int64_t>(500 * kMs);
  set_time(now_);

  run(2000 * kMs);

  ASSERT_EQ(frames().size(), 10u);
  ASSERT_GE(pkts_[0].size(), 14u);
  EXPECT_LT(max_gap(kStartNs), kLimitNs);
  EXPECT_GT(min_keep_alive_gap(), kNoFloodNs);
  std::vector<uint32_t> steps;
  for (size_t i = 11; i < pkts_[0].size(); i++)
    steps.push_back(be32_at(&pkts_[0][i].rtp[4]) - be32_at(&pkts_[0][i - 1].rtp[4]));
  for (uint32_t step : steps) EXPECT_NEAR(step, steps[0], 1);
}

/* A USER_PACING frame 200 ms after a keep-alive that is due 1 ms after the frame comes:
 * the keep-alive goes at its time, then the frame at the time it has without the flag. */
TEST_F(St40TxFmdKeepAliveTest, KeepAliveGoesBeforeALaterFrame) {
  const uint64_t due = first_keep_alive_tsc();
  ASSERT_NE(due, 0u);
  std::vector<std::pair<uint64_t, uint32_t>> frame[2];

  for (bool keep_alive : {false, true}) {
    SCOPED_TRACE(::testing::Message() << "keep_alive " << keep_alive);
    frame_before(due, due + 200 * kMs, keep_alive);
    run(1000 * kMs);
    frame[keep_alive] = frames();
    ASSERT_EQ(frame[keep_alive].size(), 1u);
    if (!keep_alive) continue;
    ASSERT_GE(pkts_[0].size(), 2u);
    EXPECT_TRUE(zero_item(pkts_[0][0]));
    EXPECT_EQ(pkts_[0][0].tsc, due);
    EXPECT_FALSE(zero_item(pkts_[0][1]));
    EXPECT_LT(max_gap(kStartNs), kLimitNs);
  }
  EXPECT_EQ(frame[0], frame[1]);
}

/* While the frame 200 ms ahead waits, the keep-alive 1 ms ahead gates the visit: pending
 * inside a 10 ms schedule window, where the frame alone gives all done. */
TEST_F(St40TxFmdKeepAliveTest, KeepAliveBeforeAFrameGatesTheVisit) {
  const uint64_t due = first_keep_alive_tsc();
  ASSERT_NE(due, 0u);

  for (bool keep_alive : {false, true}) {
    SCOPED_TRACE(::testing::Message() << "keep_alive " << keep_alive);
    frame_before(due, due + 200 * kMs, keep_alive);
    ut_txa_set_sch_schedule_ns(ctx_, 10 * kMs);

    EXPECT_EQ(visit(), keep_alive ? 1 : 0);
    EXPECT_EQ(ut_txa_stat_build_ret_code(ctx_), -STI_TSCTRS_TARGET_TSC_NOT_REACH);
    EXPECT_TRUE(pkts_[0].empty());
  }
}

/* Pins the tie: a USER_PACING frame for the epoch of the due keep-alive has the same TSC
 * target; the frame goes in its place, and the next keep-alive counts from it. The mock
 * TSC does not move inside a visit, so this pins the result, not the >= of
 * keep_alive_first.
 */
TEST_F(St40TxFmdKeepAliveTest, FrameOnTheKeepAliveEpochGoesInItsPlace) {
  const uint64_t due = first_keep_alive_tsc();
  ASSERT_NE(due, 0u);
  frame_before(due, due, true);

  run(1000 * kMs);

  ASSERT_GE(pkts_[0].size(), 2u);
  EXPECT_FALSE(zero_item(pkts_[0][0]));
  EXPECT_EQ(pkts_[0][0].tsc, due);
  EXPECT_TRUE(zero_item(pkts_[0][1]));
  EXPECT_GT(pkts_[0][1].sent - pkts_[0][0].sent, kNoFloodNs);
}

/* Pins the order: an EXACT_USER_PACING time 3 us after the due keep-alive is not
 * on the 90 kHz clock, so the keep-alive goes first; two pkts 3 us apart are within the
 * C_MAX of 4 of ST 2110-41 §7. */
TEST_F(St40TxFmdKeepAliveTest, ExactFrameJustAfterTheKeepAliveGoesSecond) {
  const uint64_t due = first_keep_alive_tsc();
  ASSERT_NE(due, 0u);
  frame_before(due, due + 3000, true, true);
  visit();
  ASSERT_TRUE(pkts_[0].empty());

  set_time(due + 1000);
  visit();
  set_time(due + 3000);
  visit();

  ASSERT_EQ(pkts_[0].size(), 2u);
  EXPECT_TRUE(zero_item(pkts_[0][0]));
  EXPECT_EQ(pkts_[0][0].tsc, due);
  EXPECT_FALSE(zero_item(pkts_[0][1]));
  EXPECT_EQ(pkts_[0][1].tsc, due + 3000);
}

/* A missing R mbuf holds the keep-alive; the retry sends it on P and R with the seq it
 * had. */
TEST_F(St40TxFmdKeepAliveTest, KeepAliveRAllocFailureRetriesOnItsSeq) {
  start(ST_FPS_P59_94, true, 0);
  ASSERT_EQ(ut_txa_enable_redundant(ctx_), 0);
  ut_txa_hold_pool(ctx_, UT_TXA_POOL_R);
  run(500 * kMs, 2);
  ASSERT_TRUE(pkts_[0].empty());
  ASSERT_EQ(ut_txa_stat_build_ret_code(ctx_), -STI_FRAME_PKT_ALLOC_FAIL);
  ut_txa_release_pools(ctx_);

  run(1000 * kMs, 2);

  ASSERT_GE(pkts_[0].size(), 2u);
  ASSERT_EQ(pkts_[1].size(), pkts_[0].size());
  for (size_t i = 0; i < pkts_[0].size(); i++) {
    EXPECT_EQ(be16_at(&pkts_[0][i].rtp[2]), i);
    EXPECT_EQ(pkts_[1][i].rtp, pkts_[0][i].rtp) << i;
  }
}

/* An aborted oversized frame sends nothing, so the keep-alive counts from the frame
 * before. */
TEST_F(St40TxFmdKeepAliveTest, AbortedFrameKeepsTheKeepAlive) {
  std::vector<uint8_t> big(ST40_FMD_MAX_ITEM_BYTES + 1, 0x5a);
  start(ST_FPS_P59_94, true, 10);
  run(500 * kMs);
  ut_txa_set_frame_payload(ctx_, big.data(), static_cast<uint32_t>(big.size()));
  ut_txa_set_frame_count(ctx_, 11);

  run(2000 * kMs);

  EXPECT_EQ(ut_txa_notify_frame_done_calls(ctx_), 11);
  EXPECT_EQ(frames().size(), 10u);
  ASSERT_GT(ut_txa_stat_fmd_keep_alive(ctx_), 0u);
  EXPECT_LT(max_gap(kStartNs), kLimitNs);
}

/* ST 2022-7: R sends each keep-alive as P does, with the same RTP bytes and TX time. */
TEST_F(St40TxFmdKeepAliveTest, KeepAliveGoesOnBothLegs) {
  start(ST_FPS_P59_94, true, 0);
  ASSERT_EQ(ut_txa_enable_redundant(ctx_), 0);

  run(1000 * kMs, 2);

  ASSERT_GE(pkts_[0].size(), 2u);
  ASSERT_EQ(pkts_[1].size(), pkts_[0].size());
  for (size_t i = 0; i < pkts_[0].size(); i++) {
    EXPECT_EQ(pkts_[1][i].rtp, pkts_[0][i].rtp) << i;
    EXPECT_EQ(pkts_[1][i].tsc, pkts_[0][i].tsc) << i;
  }
}

TEST_F(St40TxFmdKeepAliveTest, OpsCheckRefusesKeepAliveWithoutFastMetadata) {
  EXPECT_EQ(ut_txa_ops_check(ST40_TX_FLAG_FMD_KEEP_ALIVE, 0, 0, 0), -EINVAL);
  EXPECT_EQ(ut_txa_ops_check(ST40_TX_FLAG_FAST_METADATA | ST40_TX_FLAG_FMD_KEEP_ALIVE,
                             kDit, 1, 0),
            0);
}

TEST_F(St40TxFmdKeepAliveTest, OpsCheckRefusesKeepAliveAtRtpLevel) {
  EXPECT_EQ(ut_txa_ops_check_rtp_level(ST40_TX_FLAG_FAST_METADATA), 0);
  EXPECT_EQ(ut_txa_ops_check_rtp_level(ST40_TX_FLAG_FAST_METADATA |
                                       ST40_TX_FLAG_FMD_KEEP_ALIVE),
            -EINVAL);
}
