/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>
#include <mtl_api.h>

#include "main/tsc_calibrate_harness.h"
#include "session/stderr_capture.h"

/* mtl_init() reads socket[MTL_PORT_P] after its per-port loop, so that loop must run. */
TEST(MtlInitParams, NoPortIsRejected) {
  EXPECT_TRUE(ut_mtl_init_fails_with_num_ports(0));
}

/* MTL_PORT_MAX sizes every per-port array of the parameters and of the instance. */
TEST(MtlInitParams, MorePortsThanMtlPortMaxAreRejected) {
  EXPECT_TRUE(ut_mtl_init_fails_with_num_ports(MTL_PORT_MAX + 1));
}

TEST(MtlInitParams, BothSprTuningFlagsAreRejected) {
  EXPECT_LT(ut_mtl_params_check_flags(MTL_FLAG_SPR_TUNING_ON | MTL_FLAG_SPR_TUNING_OFF),
            0);
}

TEST(MtlInitParams, EitherSprTuningFlagAloneIsAccepted) {
  EXPECT_EQ(ut_mtl_params_check_flags(0), 0);
  EXPECT_EQ(ut_mtl_params_check_flags(MTL_FLAG_SPR_TUNING_ON), 0);
  EXPECT_EQ(ut_mtl_params_check_flags(MTL_FLAG_SPR_TUNING_OFF), 0);
}

/* Requesting TSN pacing when no port requests any TX queue must fail parameter check,
 * instead of silently turning every port into TSC. */
TEST(MtlInitParams, TsnWithNoTxQueuesOnAnyPortIsRejected) {
  const uint16_t no_txq[2] = {0, 0};
  EXPECT_LT(ut_mtl_params_check_pacing(2, ST21_TX_PACING_WAY_TSN, no_txq), 0);
}

TEST(MtlInitParams, TsnWithATxQueueOnOnePortIsAccepted) {
  const uint16_t one_txq[2] = {0, 1};
  EXPECT_EQ(ut_mtl_params_check_pacing(2, ST21_TX_PACING_WAY_TSN, one_txq), 0);
}

TEST(MtlInitParams, TsnWithDeprecatedTxSessionsMaxIsAccepted) {
  EXPECT_EQ(ut_mtl_params_check_tsn_sessions_max(1), 0);
}

/* mt_user_params_check() asks only tsn for a tx queue on some port */
TEST(MtlInitParams, OnlyTsnNeedsATxQueue) {
  const uint16_t no_txq[2] = {0, 0};

  for (int w = ST21_TX_PACING_WAY_AUTO; w < ST21_TX_PACING_WAY_MAX; w++) {
    if (w == ST21_TX_PACING_WAY_TSN) continue;
    SCOPED_TRACE(w);
    EXPECT_EQ(ut_mtl_params_check_pacing(2, w, no_txq), 0);
  }
}

TEST(MtlInitParams, OutOfRangePacingIsRejected) {
  EXPECT_LT(ut_mtl_params_check_pacing(1, ST21_TX_PACING_WAY_MAX, nullptr), 0);
  EXPECT_LT(ut_mtl_params_check_pacing(1, -1, nullptr), 0);
}

/* Only the DPDK PMD sets the port MAC, so a mac_addr on another PMD must not pass
 * silently. */
TEST(MtlInitParams, MacAddrOnAKernelSocketPortWarns) {
  std::string log = ut_session::capture_stderr(
      [&] { ut_mtl_params_check_mac(MTL_PMD_KERNEL_SOCKET, "kernel:lo"); });

  EXPECT_NE(log.find("mac_addr"), std::string::npos);
}

TEST(MtlInitParams, MacAddrOnANativeAfXdpPortWarns) {
  std::string log = ut_session::capture_stderr(
      [&] { ut_mtl_params_check_mac(MTL_PMD_NATIVE_AF_XDP, "native_af_xdp:eth0"); });

  EXPECT_NE(log.find("mac_addr"), std::string::npos);
}

TEST(MtlInitParams, MacAddrOnADpdkAfXdpPortWarns) {
  std::string log = ut_session::capture_stderr(
      [&] { ut_mtl_params_check_mac(MTL_PMD_DPDK_AF_XDP, "dpdk_af_xdp:eth0"); });

  EXPECT_NE(log.find("mac_addr"), std::string::npos);
}

TEST(MtlInitParams, MacAddrOnADpdkAfPacketPortWarns) {
  std::string log = ut_session::capture_stderr(
      [&] { ut_mtl_params_check_mac(MTL_PMD_DPDK_AF_PACKET, "dpdk_af_packet:eth0"); });

  EXPECT_NE(log.find("mac_addr"), std::string::npos);
}

TEST(MtlInitParams, MacAddrOnADpdkPortDoesNotWarn) {
  int ret = -1;
  std::string log = ut_session::capture_stderr(
      [&] { ret = ut_mtl_params_check_mac(MTL_PMD_DPDK_USER, "0000:af:01.0"); });

  EXPECT_EQ(ret, 0);
  EXPECT_EQ(log.find("mac_addr"), std::string::npos);
}
