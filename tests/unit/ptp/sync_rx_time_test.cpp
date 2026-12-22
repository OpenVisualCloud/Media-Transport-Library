/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='PtpSyncRxTime*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "ptp/ptp_harness.h"

namespace {

constexpr uint64_t kMbufNs = 1797340059851030528ull;
/* kMbufNs - 2^32: the API read with a stale upper half */
constexpr uint64_t kApiNs = 1797340055556063232ull;

class PtpSyncRxTimeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_ptp_init(), 0);
    ctx_ = ut_ptp_create();
    ASSERT_NE(ctx_, nullptr);
    ut_ptp_set_no_timesync(ctx_, false);
    ut_ptp_set_read_rx_ns(kApiNs);
    ut_ptp_set_raw_time(kMbufNs + 20 * 1000); /* the PHC 20 us after the sync */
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

/* ice keeps the upper 32 bits of the stamp per RX queue and reads the PHC again only
 * after 4 ms without a packet: on a busy queue they miss a step of the PHC. */
TEST_F(PtpSyncRxTimeTest, StampUpperBitsMissingAPhcStepAreTakenFromThePhc) {
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_PTP);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs - (8ull << 32), true), 0);
  EXPECT_EQ(ut_ptp_t2(ctx_), kMbufNs);
}

/* A step back of the PHC longer than the gap between two packets looks like a wrap. */
TEST_F(PtpSyncRxTimeTest, StampUpperBitsOfAFalseWrapAreTakenFromThePhc) {
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_PTP);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs + (1ull << 32), true), 0);
  EXPECT_EQ(ut_ptp_t2(ctx_), kMbufNs);
}

/* A failed PHC read gives 0, and 0 cannot extend the stamp. The lower 32 bits of kMbufNs
 * are 0, so + 1000 gives a t2 of 1000 when the failure is missed. */
TEST_F(PtpSyncRxTimeTest, PhcReadFailureTakesTheApiRead) {
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_PTP);
  ut_ptp_set_read_time_ret(-EIO);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs + 1000, true), 0);
  EXPECT_EQ(ut_ptp_t2(ctx_), kApiNs);
}

/* igc: the API read subtracts the RX PHY latency, the mbuf stamp does not. */
TEST_F(PtpSyncRxTimeTest, SessionsOffloadTakesTheApiRead) {
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_SESSIONS);
  ASSERT_EQ(ut_ptp_parse_sync(ctx_, kMbufNs, true), 0);
  EXPECT_EQ(ut_ptp_t2(ctx_), kApiNs);
}

/* The extension of the ice PMD on a queue that is never idle for 4 ms. */
class BusyIceQueue {
 public:
  explicit BusyIceQueue(uint64_t phc) : high_(phc >> 32), low_(phc) {
  }
  uint64_t Stamp(uint64_t phc) {
    uint32_t low = phc;
    if (low < low_) high_++;
    low_ = low;
    return (uint64_t)high_ << 32 | low;
  }

 private:
  uint32_t high_;
  uint32_t low_;
};

/* The first step is TAI - UTC: ice seeds the PHC from CLOCK_REALTIME. */
TEST_F(PtpSyncRxTimeTest, PhcStaysOnTheGrandmasterAfterAStepOnABusyQueue) {
  constexpr uint64_t kMs = 1000 * 1000;
  constexpr uint64_t kPathNs = 500;
  uint64_t gm = kMbufNs + 37 * 1000 * kMs;
  BusyIceQueue queue(kMbufNs);
  auto advance = [&gm](uint64_t ns) {
    gm += ns;
    ut_ptp_set_raw_time(ut_ptp_get_raw_time() + ns);
  };

  ut_ptp_set_raw_time(kMbufNs);
  ut_ptp_set_rx_timestamp(ctx_, UT_PTP_RX_TS_PTP);
  for (int cycle = 0; cycle < 8; cycle++) {
    for (int pkt = 0; pkt < 125; pkt++) {
      advance(kMs);
      queue.Stamp(ut_ptp_get_raw_time());
    }
    uint64_t t1 = gm;
    advance(kPathNs);
    uint64_t stamp = queue.Stamp(ut_ptp_get_raw_time());
    advance(20 * 1000);
    ASSERT_EQ(ut_ptp_parse_sync(ctx_, stamp, true), 0);
    ut_ptp_set_t1(ctx_, t1);
    advance(kMs);
    ut_ptp_set_t3(ctx_, ut_ptp_get_raw_time());
    ut_ptp_set_t4(ctx_, gm + kPathNs);
    ut_ptp_try_complete_result(ctx_);
    ASSERT_EQ((int64_t)(ut_ptp_get_raw_time() - gm), 0) << "cycle " << cycle;
  }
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
