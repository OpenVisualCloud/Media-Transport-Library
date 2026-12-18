/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * mt_dev_create() starts each port before it waits for a link: on a cable from port P
 * to port R, port P gets no link while port R is stopped.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='MtDevCreateTest.*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "dev/mt_dev_harness.h"

namespace {

class MtDevCreateTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
    ut_dev_use_non_igc_driver(ctx_);
    ut_dev_add_port_r(ctx_);
    ut_dev_set_link(ctx_, false, -EIO);
  }
  void TearDown() override {
    ut_dev_destroy_ctx(ctx_);
  }

  int EventsBeforeFirstLinkRead(ut_dev_event wanted) {
    int count = 0;
    for (int i = 0; i < ut_dev_event_count(ctx_); i++) {
      ut_dev_event event = ut_dev_event_at(ctx_, i);
      if (event == UT_DEV_EVENT_LINK_READ) return count;
      if (event == wanted) count++;
    }
    return -1;
  }

  int Events(ut_dev_event wanted) {
    int count = 0;
    for (int i = 0; i < ut_dev_event_count(ctx_); i++)
      if (ut_dev_event_at(ctx_, i) == wanted) count++;
    return count;
  }

  ut_dev_ctx* ctx_ = nullptr;
};

TEST_F(MtDevCreateTest, BothPortsStartBeforeTheFirstLinkRead) {
  EXPECT_EQ(ut_dev_create_ports(ctx_), -EIO);
  EXPECT_EQ(EventsBeforeFirstLinkRead(UT_DEV_EVENT_PORT_START), 2);
}

TEST_F(MtDevCreateTest, ALinkFailureStopsBothStartedPorts) {
  EXPECT_EQ(ut_dev_create_ports(ctx_), -EIO);
  EXPECT_EQ(Events(UT_DEV_EVENT_PORT_STOP), 2);
}

/* an RL commit restarts an ice PF: an E830 PF link is then down 16-24 s */
class MtDevCreateRlTest : public MtDevCreateTest {
 protected:
  void SetUp() override {
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
  }
  void TwoPorts(enum st21_tx_pacing_way pacing) {
    ut_dev_set_pacing_port(ctx_, false, pacing);
    ut_dev_add_port_r(ctx_);
    ut_dev_drop_link_at_port_restart(ctx_, 20000);
  }
};

TEST_F(MtDevCreateRlTest, TheRlCommitOfEachPortComesBeforeTheFirstLinkRead) {
  TwoPorts(ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_create_ports(ctx_), 0);
  EXPECT_EQ(EventsBeforeFirstLinkRead(UT_DEV_EVENT_TM_COMMIT), 2);
}

TEST_F(MtDevCreateRlTest, TheLinkIsUpWhenCreateReturns) {
  TwoPorts(ST21_TX_PACING_WAY_RL);
  ASSERT_EQ(ut_dev_create_ports(ctx_), 0);
  EXPECT_EQ(ut_dev_link_down_ms_left(ctx_), 0u);
}

TEST_F(MtDevCreateRlTest, TwoPortsWaitOnceForTheirLinksTogether) {
  TwoPorts(ST21_TX_PACING_WAY_RL);
  const uint64_t one_link_poll_ms = 100;
  ASSERT_EQ(ut_dev_create_ports(ctx_), 0);
  EXPECT_LE(ut_dev_slept_ms(ctx_), 20000u + one_link_poll_ms);
}

TEST_F(MtDevCreateRlTest, TheAutoRlFallbackRestartComesBeforeTheFirstLinkRead) {
  TwoPorts(ST21_TX_PACING_WAY_AUTO);
  ut_dev_fail_tm_commit(ctx_, -EIO);
  ASSERT_EQ(ut_dev_create_ports(ctx_), 0);
  EXPECT_EQ(ut_dev_pacing_way(ctx_), ST21_TX_PACING_WAY_TSC);
  EXPECT_EQ(EventsBeforeFirstLinkRead(UT_DEV_EVENT_PORT_START), 3);
}

TEST_F(MtDevCreateRlTest, APortWithNoLinkAfterTheRlCommitFailsCreate) {
  TwoPorts(ST21_TX_PACING_WAY_RL);
  ut_dev_set_no_link(ctx_, MTL_PORT_R);
  EXPECT_EQ(ut_dev_create_ports(ctx_), -EIO);
}

TEST_F(MtDevCreateRlTest, APortAllowedDownWithNoLinkKeepsItsRlAndIsDown) {
  TwoPorts(ST21_TX_PACING_WAY_RL);
  ut_dev_allow_port_down(ctx_, MTL_PORT_R);
  ut_dev_set_no_link(ctx_, MTL_PORT_R);
  ASSERT_EQ(ut_dev_create_ports(ctx_), 0);
  EXPECT_TRUE(ut_dev_port_is_down(ctx_, MTL_PORT_R));
  EXPECT_FALSE(ut_dev_port_is_down(ctx_, MTL_PORT_P));
  EXPECT_EQ(ut_dev_tm_commit_count(ctx_), 2);
}

TEST_F(MtDevCreateRlTest, APacingInitErrorOfAPortAllowedDownFailsCreate) {
  TwoPorts(ST21_TX_PACING_WAY_RL);
  ut_dev_allow_port_down(ctx_, MTL_PORT_R);
  ut_dev_set_no_link(ctx_, MTL_PORT_R);
  ut_dev_fail_port_r_tm_node_add(ctx_, -EIO);
  EXPECT_LT(ut_dev_create_ports(ctx_), 0);
  EXPECT_EQ(Events(UT_DEV_EVENT_PORT_STOP), 2);
}

}  // namespace
