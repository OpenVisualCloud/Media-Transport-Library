/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins where the kernel-socket TX backend sends GSO-sized packets: to the
 * destination in each packet's own header, which st*_tx_update_destination()
 * rewrites, not the flow the queue was created for. Also that a freed TX socket with
 * threads sends what is in its ring.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='MtDpSocketTxTest.*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "datapath/mt_dp_socket_harness.h"

TEST(MtDpSocketTxTest, GsoPacketsGoToTheirHeaderDestination) {
  constexpr int kPackets = 4;
  int flow_port_datagrams = -1, hdr_port_datagrams = -1;

  int sent = ut_dps_gso_burst(kPackets, &flow_port_datagrams, &hdr_port_datagrams);
  if (sent == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket bound to lo";
  ASSERT_EQ(sent, kPackets);
  EXPECT_EQ(hdr_port_datagrams, kPackets);
  EXPECT_EQ(flow_port_datagrams, 0);
}

TEST(MtDpSocketTxTest, FreeSendsThePacketsOfTheRing) {
  constexpr int kPackets = 200;
  int datagrams = -1;
  uint64_t put_ms = 0;

  int ret = ut_dps_put_with_pkts(kPackets, UT_DPS_PUT_QUEUED, &datagrams, &put_ms);
  if (ret == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket bound to lo";
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(datagrams, kPackets);
}

TEST(MtDpSocketTxTest, FreeSendsPacketsThatComeJustAfterTheRingWasEmpty) {
  constexpr int kPackets = 4;
  int datagrams = -1;
  uint64_t put_ms = 0;

  int ret = ut_dps_put_with_pkts(kPackets, UT_DPS_PUT_LATE, &datagrams, &put_ms);
  if (ret == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket bound to lo";
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(datagrams, kPackets);
}

TEST(MtDpSocketTxTest, FreeEndsWhenTheKernelTakesNoPacket) {
  int datagrams = -1;
  uint64_t put_ms = 0;

  int ret = ut_dps_put_with_pkts(8, UT_DPS_PUT_REFUSED, &datagrams, &put_ms);
  if (ret == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket bound to lo";
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(datagrams, 0);
  EXPECT_GE(put_ms, 100U) << "the thread had no time for the ring";
  EXPECT_LT(put_ms, 1000U);
}
