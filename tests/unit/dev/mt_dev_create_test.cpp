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

}  // namespace
