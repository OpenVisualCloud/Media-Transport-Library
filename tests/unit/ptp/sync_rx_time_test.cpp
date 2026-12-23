/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='PtpSyncRxTime*'
 */

#include <gtest/gtest.h>

#include "ptp/ptp_harness.h"

namespace {

constexpr uint64_t kMbufNs = 1797340059851030528ull;
constexpr uint64_t kApiNs = 1797340055556063232ull;

class PtpSyncRxTimeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_ptp_init(), 0);
    ctx_ = ut_ptp_create();
    ASSERT_NE(ctx_, nullptr);
    ut_ptp_set_no_timesync(ctx_, false);
    ut_ptp_set_read_rx_ns(kApiNs);
  }
  void TearDown() override {
    ut_ptp_destroy(ctx_);
  }
  ut_ptp_ctx* ctx_ = nullptr;
};

/* ice gives an L4 sync its stamp only in the mbuf; the API read is stale. */
TEST_F(PtpSyncRxTimeTest, PtpOffloadStampIsT2) {
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_PTP);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs, true), 0);
  EXPECT_EQ(ut_ptp_t2(ctx_), kMbufNs);
}

TEST_F(PtpSyncRxTimeTest, SessionsOffloadStampIsT2) {
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_SESSIONS);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs, true), 0);
  EXPECT_EQ(ut_ptp_t2(ctx_), kMbufNs);
}

TEST_F(PtpSyncRxTimeTest, UnstampedMbufTakesTheApiRead) {
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_PTP);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs, false), 0);
  EXPECT_EQ(ut_ptp_t2(ctx_), kApiNs);
}

TEST_F(PtpSyncRxTimeTest, NoOffloadTakesTheApiRead) {
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_OFF);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs, true), 0);
  EXPECT_EQ(ut_ptp_t2(ctx_), kApiNs);
}

/* Without timesync, t2 is in the TSC domain of the software path, not the PHC. */
TEST_F(PtpSyncRxTimeTest, NoTimesyncIgnoresTheMbufStamp) {
  ut_ptp_set_no_timesync(ctx_, true);
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_PTP);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs, true), 0);
  EXPECT_NE(ut_ptp_t2(ctx_), kMbufNs);
  EXPECT_NE(ut_ptp_t2(ctx_), 0u);
}

}  // namespace
