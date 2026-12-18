/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * mt_dev_link_poll(), the control path read of each port link, sets the flag that the TX
 * tasklets read with mt_dev_link_down(). A flag read makes no link call. After a link up,
 * also the first one, it sends the IGMP membership report at +0, +0.5, +1 and +2 s.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='MtDevLinkPollTest.*'
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <vector>

#include "common/ut_common.h"
#include "dev/mt_dev_harness.h"

namespace {

constexpr uint64_t kStartNs = 1000000000;
constexpr int kPollMs = 100;
const std::vector<int> kReportMs = {0, 500, 1000, 2000};

class MtDevLinkPollTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ut_clock_start(kStartNs, 0);
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_dev_destroy_ctx(ctx_);
    ut_clock_stop();
  }
  void PollAt(int ms) {
    ut_clock_start(kStartNs + (uint64_t)ms * 1000000, 0);
    ut_dev_link_poll(ctx_);
  }
  /* the times, from from_ms, of the polls up to to_ms that sent a report */
  std::vector<int> ReportTimesMs(int from_ms, int to_ms) {
    std::vector<int> times;
    for (int ms = from_ms; ms <= to_ms; ms += kPollMs) {
      int before = ut_dev_mcast_reports(ctx_);
      PollAt(ms);
      if (ut_dev_mcast_reports(ctx_) > before) times.push_back(ms - from_ms);
    }
    return times;
  }
  ut_dev_ctx* ctx_ = nullptr;
};

TEST_F(MtDevLinkPollTest, PollOfALinkDownSetsTheFlag) {
  ut_dev_set_link(ctx_, false, 0);

  ut_dev_link_poll(ctx_);

  EXPECT_TRUE(ut_dev_link_down(ctx_));
  EXPECT_EQ(ut_dev_link_reads(ctx_), 1);
}

TEST_F(MtDevLinkPollTest, PollOfALinkUpClearsTheFlag) {
  ut_dev_set_link(ctx_, false, 0);
  ut_dev_link_poll(ctx_);
  ut_dev_set_link(ctx_, true, 0);

  ut_dev_link_poll(ctx_);

  EXPECT_FALSE(ut_dev_link_down(ctx_));
}

TEST_F(MtDevLinkPollTest, ReadErrorKeepsTheFlag) {
  ut_dev_set_link(ctx_, false, 0);
  ut_dev_link_poll(ctx_);
  ut_dev_set_link(ctx_, true, -ENOTSUP);

  ut_dev_link_poll(ctx_);

  EXPECT_TRUE(ut_dev_link_down(ctx_));
}

TEST_F(MtDevLinkPollTest, PortOfAnotherPmdIsNotRead) {
  ut_dev_set_link(ctx_, false, 0);
  ut_dev_set_pmd(ctx_, MTL_PMD_KERNEL_SOCKET);

  ut_dev_link_poll(ctx_);

  EXPECT_FALSE(ut_dev_link_down(ctx_));
  EXPECT_EQ(ut_dev_link_reads(ctx_), 0);
}

TEST_F(MtDevLinkPollTest, LinkUpSendsTheReportsAtThePlannedTimes) {
  ut_dev_set_link(ctx_, false, 0);
  PollAt(0);
  ut_dev_set_link(ctx_, true, 0);

  EXPECT_EQ(ReportTimesMs(1000, 3000), kReportMs);
}

TEST_F(MtDevLinkPollTest, FirstPollOfALinkUpSendsTheReportsAtThePlannedTimes) {
  ut_dev_set_link(ctx_, true, 0);

  EXPECT_EQ(ReportTimesMs(0, 3000), kReportMs);
}

TEST_F(MtDevLinkPollTest, LinkThatStaysUpSendsNoReportAfterTheBurst) {
  ut_dev_set_link(ctx_, true, 0);
  ReportTimesMs(0, 3000);

  EXPECT_TRUE(ReportTimesMs(3100, 60000).empty());
}

TEST_F(MtDevLinkPollTest, LinkDownStopsTheBurst) {
  ut_dev_set_link(ctx_, true, 0);
  PollAt(0);
  ut_dev_set_link(ctx_, false, 0);

  EXPECT_TRUE(ReportTimesMs(100, 3000).empty());
}

TEST_F(MtDevLinkPollTest, LinkUpAgainStartsANewBurst) {
  ut_dev_set_link(ctx_, true, 0);
  ReportTimesMs(0, 3000);
  ut_dev_set_link(ctx_, false, 0);
  PollAt(3100);
  ut_dev_set_link(ctx_, true, 0);

  EXPECT_EQ(ReportTimesMs(3200, 6000), kReportMs);
}

TEST_F(MtDevLinkPollTest, FlagReadMakesNoLinkCall) {
  ut_dev_set_link(ctx_, false, 0);
  ut_dev_link_poll(ctx_);

  int down = 0;
  for (int i = 0; i < 100; i++) down += ut_dev_link_down(ctx_);

  EXPECT_EQ(down, 100);
  EXPECT_EQ(ut_dev_link_reads(ctx_), 1);
}

}  // namespace
