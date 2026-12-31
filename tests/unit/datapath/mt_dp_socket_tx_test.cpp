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
#include <cstring>
#include <string>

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

TEST(MtDpSocketTxTest, FreeEndsWhenTheSocketStaysFull) {
  int datagrams = -1;
  uint64_t put_ms = 0;

  int ret = ut_dps_put_with_pkts(8, UT_DPS_PUT_FULL, &datagrams, &put_ms);
  if (ret == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket bound to lo";
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(datagrams, 0);
  EXPECT_GE(put_ms, 100U) << "the thread had no time for the ring";
  EXPECT_LT(put_ms, 1000U);
}

/* it drops them at once, so the free does not wait for its limit */
TEST(MtDpSocketTxTest, FreeDoesNotWaitForRefusedPackets) {
  int datagrams = -1;
  uint64_t put_ms = 0;

  int ret = ut_dps_put_with_pkts(8, UT_DPS_PUT_REFUSED, &datagrams, &put_ms);
  if (ret == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket bound to lo";
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(datagrams, 0);
  EXPECT_LT(put_ms, 100U);
}

/* A kernel that will not send a pkt, as with a firewall rule, is no full socket.
 * ECONNREFUSED tells of an earlier pkt, so the pkt at hand is to be tried again. */
TEST(MtDpSocketTxTest, TellsARefusedPktFromAFullSocket) {
  for (bool gso : {false, true})
    for (int err : {EPERM, EACCES, ENETUNREACH, EHOSTUNREACH, ENETDOWN, ENODEV, EAGAIN,
                    ENOBUFS, ENOMEM, EINTR, ECONNREFUSED}) {
      SCOPED_TRACE(std::string(strerror(err)) + (gso ? " gso" : ""));
      bool again = err == EAGAIN || err == ENOBUFS || err == ENOMEM || err == EINTR ||
                   err == ECONNREFUSED;
      ut_dps_refused out;
      int ret = ut_dps_refuse(err, gso, 0, &out);
      if (ret == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket";
      ASSERT_EQ(ret, 0);
      EXPECT_EQ(out.taken, 0);
      EXPECT_EQ(out.refused, again ? 0 : err);
      EXPECT_EQ(out.again, 1);
      EXPECT_EQ(out.arrived, 1);
      EXPECT_EQ(out.held, 0);
    }
}

/* the send threads do not stand on a refused pkt, and find out when the kernel sends
 * again */
TEST(MtDpSocketTxTest, TheSendThreadsTellOfARefusedPktToo) {
  ut_dps_refused out;
  int ret = ut_dps_refuse(EPERM, false, 2, &out);
  if (ret == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket";
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(out.taken, 0);
  EXPECT_EQ(out.refused, EPERM);
  EXPECT_EQ(out.kept, 0);
  EXPECT_EQ(out.again, 1);
  EXPECT_EQ(out.arrived, 1);
  EXPECT_EQ(out.held, 0);
}

/* A thread that sent the next pkt must not hide the refused one: its frame came back as
 * sent. Nor may it do so while the burst returns: the pkt it tried left twice. */
TEST(MtDpSocketTxTest, ASentPktDoesNotHideARefusedOne) {
  ut_dps_refused out;
  int ret = ut_dps_refuse(EPERM, false, 1, &out);
  if (ret == -ENODEV) GTEST_SKIP() << "host refuses a loopback UDP socket";
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(out.taken, 0);
  EXPECT_EQ(out.refused, EPERM);
  EXPECT_EQ(out.again, 1);
  EXPECT_TRUE(out.full);
  EXPECT_EQ(out.full_refused, 0) << "of the earlier refusal";
  EXPECT_EQ(out.held, 0);
}
