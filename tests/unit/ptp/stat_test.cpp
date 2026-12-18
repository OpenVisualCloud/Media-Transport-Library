/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * A fault that repeats for each PTP message goes into a counter of the periodic stat
 * dump, not into a log line for each message, and the dump clears the counter.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='PtpStat*'
 */

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "ptp/ptp_harness.h"

namespace {

using Bytes = std::vector<uint8_t>;

constexpr int32_t kExpectDelta = 1000;
constexpr int64_t kFarDelta = 5000; /* more than 1 us from kExpectDelta */
constexpr int kResetAfter = 21;     /* continuous errors that reset the expectation */
constexpr uint64_t kT1 = 1000ull * 1000 * 1000;
constexpr uint8_t kSync = 0;
constexpr uint8_t kDelayResp = 9;
constexpr uint8_t kSignaling = 12;
constexpr uint8_t kSeq = 7;
const Bytes kOurPortId = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};

/* A message from the master in sequence kSeq; a delay_resp names kOurPortId. */
Bytes Message(uint8_t type) {
  Bytes m(64, 0);
  m[0] = type;
  m[1] = 2;
  m[31] = kSeq;
  std::copy(kOurPortId.begin(), kOurPortId.end(), m.begin() + 44);
  return m;
}

class PtpStatTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_ptp_init(), 0);
    ctx_ = ut_ptp_create();
    ASSERT_NE(ctx_, nullptr);
    ut_ptp_set_master_initialized(ctx_, true);
    ut_ptp_set_our_port_id(ctx_, kOurPortId.data());
    ut_ptp_log_start();
  }
  void TearDown() override {
    ut_ptp_log_stop();
    ut_ptp_destroy(ctx_);
  }
  void FeedResults(int n, int64_t t2_t1_delta, int64_t t4_t3_delta) {
    for (int i = 0; i < n; i++) {
      ut_ptp_set_t1(ctx_, kT1);
      ut_ptp_set_t2(ctx_, kT1 + t2_t1_delta);
      ut_ptp_set_t3(ctx_, kT1 + t2_t1_delta + 1000);
      ut_ptp_set_t4(ctx_, kT1 + t2_t1_delta + 1000 + t4_t3_delta);
      ut_ptp_parse_result(ctx_);
    }
  }
  int Parse(uint8_t type, size_t len) {
    Bytes m = Message(type);
    return ut_ptp_parse(ctx_, m.data(), len);
  }
  std::string DumpLog() {
    ut_ptp_log_start();
    ut_ptp_stat_dump(ctx_);
    return ut_ptp_log_text();
  }

  ut_ptp_ctx* ctx_ = nullptr;
};

class PtpStatCalibrateTest : public PtpStatTest {
 protected:
  void SetUp() override {
    PtpStatTest::SetUp();
    ut_ptp_set_calibrate_t2_t3(ctx_, true);
  }
};

TEST_F(PtpStatCalibrateTest, T2T1DeltaResetIsNotLogged) {
  ut_ptp_set_expect_t2_t1_delta_avg(ctx_, kExpectDelta);
  FeedResults(kResetAfter, kFarDelta, kExpectDelta);
  EXPECT_EQ(ut_ptp_log_errs(), 0) << ut_ptp_log_text();
}

TEST_F(PtpStatCalibrateTest, T2T1DeltaResetIsCounted) {
  ut_ptp_set_expect_t2_t1_delta_avg(ctx_, kExpectDelta);
  FeedResults(kResetAfter, kFarDelta, kExpectDelta);
  EXPECT_NE(DumpLog().find("t2_t1_delta reset 1, t4_t3_delta reset 0"),
            std::string::npos);
}

TEST_F(PtpStatCalibrateTest, T4T3DeltaResetIsNotLogged) {
  ut_ptp_set_expect_t4_t3_delta_avg(ctx_, kExpectDelta);
  FeedResults(kResetAfter, kExpectDelta, kFarDelta);
  EXPECT_EQ(ut_ptp_log_errs(), 0) << ut_ptp_log_text();
}

TEST_F(PtpStatCalibrateTest, T4T3DeltaResetIsCounted) {
  ut_ptp_set_expect_t4_t3_delta_avg(ctx_, kExpectDelta);
  FeedResults(kResetAfter, kExpectDelta, kFarDelta);
  EXPECT_NE(DumpLog().find("t2_t1_delta reset 0, t4_t3_delta reset 1"),
            std::string::npos);
}

TEST_F(PtpStatCalibrateTest, DumpClearsTheResetCount) {
  ut_ptp_set_expect_t2_t1_delta_avg(ctx_, kExpectDelta);
  FeedResults(kResetAfter, kFarDelta, kExpectDelta);
  ASSERT_NE(DumpLog().find("delta reset"), std::string::npos);
  EXPECT_EQ(DumpLog().find("delta reset"), std::string::npos);
}

TEST_F(PtpStatTest, DelayRespSequenceMismatchIsCountedNotLogged) {
  ut_ptp_set_t3_sequence_id(ctx_, kSeq + 1);
  Parse(kDelayResp, 54);
  EXPECT_EQ(ut_ptp_log_errs(), 0) << ut_ptp_log_text();
  EXPECT_NE(DumpLog().find("t3 sequence id mismatch 1"), std::string::npos);
}

TEST_F(PtpStatTest, UnknownMessageTypeIsCountedNotLogged) {
  EXPECT_LT(Parse(kSignaling, 44), 0);
  EXPECT_EQ(ut_ptp_log_errs(), 0) << ut_ptp_log_text();
  EXPECT_NE(DumpLog().find("unknown message type 1"), std::string::npos);
}

/* librte_ethdev fails the rx timestamp read of the harness port */
TEST_F(PtpStatTest, SyncRxTimestampErrorIsCountedNotLogged) {
  ut_ptp_set_no_timesync(ctx_, false);
  EXPECT_EQ(Parse(kSync, 44), 0);
  EXPECT_EQ(ut_ptp_log_errs(), 0) << ut_ptp_log_text();
  ut_ptp_set_no_timesync(ctx_, true);
  EXPECT_NE(DumpLog().find("rx time error 1,"), std::string::npos);
}

TEST_F(PtpStatTest, PhcReadErrorIsCountedNotLogged) {
  ut_ptp_set_no_timesync(ctx_, false);
  ut_ptp_set_read_time_ret(-1);
  ut_ptp_read_time(ctx_);
  ut_ptp_read_time(ctx_);
  EXPECT_EQ(ut_ptp_log_errs(), 0) << ut_ptp_log_text();
  ut_ptp_set_read_time_ret(0);
  EXPECT_NE(DumpLog().find("PHC read error 2,"), std::string::npos);
}

TEST_F(PtpStatTest, PhcAdjustErrorIsCountedNotLogged) {
  ut_ptp_set_no_timesync(ctx_, false);
  ut_ptp_set_adjust_time_ret(-1);
  ut_ptp_adjust_delta(ctx_, 100, false);
  EXPECT_EQ(ut_ptp_log_errs(), 0) << ut_ptp_log_text();
  ut_ptp_set_adjust_time_ret(0);
  EXPECT_NE(DumpLog().find("PHC adjust error 1,"), std::string::npos);
}

}  // namespace
