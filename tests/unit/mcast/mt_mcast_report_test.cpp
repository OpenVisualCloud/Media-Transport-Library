/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * mt_mcast_report(), which mt_dev_link_poll() calls after a link up, sends the state of
 * each joined group again, so the switch forwards the groups a join lost on a down link.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='McastReport.*'
 */

#include <gtest/gtest.h>

#include <cstring>

#include "mcast/mt_mcast_harness.h"

namespace {

constexpr uint8_t kModeIsExclude = 0x02;

/* 239.1.0.<last> in network order */
uint32_t Group(uint8_t last) {
  const uint8_t ip[4] = {239, 1, 0, last};
  uint32_t group;
  std::memcpy(&group, ip, sizeof(group));
  return group;
}

class McastReport : public ::testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_mcast_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_mcast_destroy(ctx_);
  }
  ut_mcast_ctx* ctx_ = nullptr;
};

TEST_F(McastReport, ReportCarriesEachJoinedGroup) {
  ASSERT_EQ(ut_mcast_join(ctx_, Group(1)), 0);
  ASSERT_EQ(ut_mcast_join(ctx_, Group(2)), 0);
  ut_mcast_clear_sent(ctx_);

  EXPECT_EQ(ut_mcast_report(ctx_), 0);

  ASSERT_EQ(ut_mcast_sent(ctx_), 1);
  ASSERT_EQ(ut_mcast_last_records(ctx_), 2);
  EXPECT_EQ(ut_mcast_last_record_type(ctx_, 0), kModeIsExclude);
  EXPECT_EQ(ut_mcast_last_record_group(ctx_, 0), Group(1));
  EXPECT_EQ(ut_mcast_last_record_type(ctx_, 1), kModeIsExclude);
  EXPECT_EQ(ut_mcast_last_record_group(ctx_, 1), Group(2));
}

TEST_F(McastReport, ReportIsSentAfterAQueryOfTheSwitch) {
  ASSERT_EQ(ut_mcast_join(ctx_, Group(1)), 0);
  ut_mcast_set_query_seen(ctx_);
  ut_mcast_clear_sent(ctx_);

  EXPECT_EQ(ut_mcast_report(ctx_), 0);

  EXPECT_EQ(ut_mcast_sent(ctx_), 1);
}

TEST_F(McastReport, PortWithoutMulticastSendsNoReport) {
  ut_mcast_drop(ctx_);

  EXPECT_EQ(ut_mcast_report(ctx_), 0);

  EXPECT_EQ(ut_mcast_sent(ctx_), 0);
}

}  // namespace
