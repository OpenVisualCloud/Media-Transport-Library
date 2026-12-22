/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*MtDevRxTimestamp*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "dev/mt_dev_harness.h"

namespace {

struct RxTimestampCase {
  const char* name;
  const char* driver;
  enum mtl_port port;
  bool ptp;
  bool hw_timestamp;
  bool capa;
  int requested;
  bool sessions_hw;
  bool ptp_hw;
};

void PrintTo(const RxTimestampCase& c, std::ostream* os) {
  *os << c.name;
}

class MtDevRxTimestampTest : public testing::TestWithParam<RxTimestampCase> {
 protected:
  void SetUp() override {
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
  }

  void TearDown() override {
    ut_dev_destroy_ctx(ctx_);
  }

  ut_dev_ctx* ctx_ = nullptr;
};

class MtDevRxTimestampRegisterTest : public testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
    ut_dev_set_driver(ctx_, "net_ice");
    ut_dev_set_ptp_enabled(ctx_, true);
    ut_dev_set_rx_timestamp_capa(ctx_, true);
  }

  void TearDown() override {
    ut_dev_destroy_ctx(ctx_);
  }

  ut_dev_ctx* ctx_ = nullptr;
};

/* ice writes the t2 of an L4 sync only into the mbuf, and only with the offload on. */
TEST_P(MtDevRxTimestampTest, OffloadOnlyWhereThePtpOrTheUserNeedsIt) {
  const RxTimestampCase& c = GetParam();
  ut_dev_set_driver(ctx_, c.driver);
  ut_dev_set_ptp_enabled(ctx_, c.ptp);
  ut_dev_set_hw_timestamp(ctx_, c.hw_timestamp);
  ut_dev_set_rx_timestamp_capa(ctx_, c.capa);

  EXPECT_EQ(ut_dev_config_port_rx_timestamp(ctx_, c.port), c.requested);
  EXPECT_EQ(ut_dev_sessions_hw_timestamp(ctx_), c.sessions_hw);
  EXPECT_EQ(ut_dev_ptp_hw_timestamp(ctx_), c.ptp_hw);
}

INSTANTIATE_TEST_SUITE_P(
    Cases, MtDevRxTimestampTest,
    testing::Values(
        RxTimestampCase{"PtpIcePf", "net_ice", MTL_PORT_P, true, false, true, 1, false,
                        true},
        RxTimestampCase{"PtpIcePfPortR", "net_ice", MTL_PORT_R, true, false, true, 0,
                        false, false},
        RxTimestampCase{"PtpIcePfNoCapa", "net_ice", MTL_PORT_P, true, false, false, 0,
                        false, false},
        RxTimestampCase{"PtpIavfVf", "net_iavf", MTL_PORT_P, true, false, true, 0, false,
                        false},
        RxTimestampCase{"PtpIgcPf", "net_igc", MTL_PORT_P, true, false, true, 0, false,
                        false},
        RxTimestampCase{"PtpMlx5Pf", "mlx5_pci", MTL_PORT_P, true, false, true, 0, false,
                        false},
        RxTimestampCase{"NoPtpIcePf", "net_ice", MTL_PORT_P, false, false, true, 0, false,
                        false},
        RxTimestampCase{"UserFlagIcePf", "net_ice", MTL_PORT_P, false, true, true, 1,
                        true, false},
        RxTimestampCase{"UserFlagPtpIcePf", "net_ice", MTL_PORT_P, true, true, true, 1,
                        true, true},
        /* the igc API read subtracts the RX PHY latency, the mbuf stamp does not */
        RxTimestampCase{"UserFlagPtpIgcPf", "net_igc", MTL_PORT_P, true, true, true, 1,
                        true, false},
        RxTimestampCase{"UserFlagIavfVf", "net_iavf", MTL_PORT_P, false, true, true, 1,
                        true, false}),
    [](const testing::TestParamInfo<RxTimestampCase>& info) { return info.param.name; });

TEST_F(MtDevRxTimestampRegisterTest, PtpOnlyRunsWithoutTheOffloadWhenTheFieldFails) {
  ut_dev_set_hw_timestamp(ctx_, false);
  ut_dev_fail_rx_timestamp_register(ctx_, ENOSPC);

  EXPECT_EQ(ut_dev_config_port_rx_timestamp(ctx_, MTL_PORT_P), 0);
}

/* ptp_init() starts no PTP without the system RX queues */
TEST_F(MtDevRxTimestampRegisterTest, PtpWithoutSystemRxQueuesGetsNoOffload) {
  ut_dev_set_no_system_rxq(ctx_);

  EXPECT_EQ(ut_dev_config_port_rx_timestamp(ctx_, MTL_PORT_P), 0);
  EXPECT_FALSE(ut_dev_ptp_hw_timestamp(ctx_));
}

TEST_F(MtDevRxTimestampRegisterTest, UserFlagFailsWhenTheFieldFails) {
  ut_dev_set_hw_timestamp(ctx_, true);
  ut_dev_fail_rx_timestamp_register(ctx_, ENOSPC);

  EXPECT_LT(ut_dev_config_port_rx_timestamp(ctx_, MTL_PORT_P), 0);
}

}  // namespace
