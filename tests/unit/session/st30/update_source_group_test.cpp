/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st30_rx_update_source(): the session leaves the multicast groups it joined, and no
 * other, as another session of the port may hold the group. A port whose source is the
 * same keeps its queue, flow and group.
 */

#include <gtest/gtest.h>

#include <cstring>

#include "common/ut_rx_wire.h"
#include "session/st30/st30_rx_test_base.h"

namespace {

constexpr uint32_t kTs = 900000000;
constexpr uint16_t kUdp = 20000;
constexpr uint16_t kNewUdp = 20002;
constexpr enum mtl_session_port kP = MTL_SESSION_PORT_P;
constexpr enum mtl_session_port kR = MTL_SESSION_PORT_R;
constexpr uint8_t kGroup[MTL_IP_ADDR_LEN] = {239, 1, 1, 1};
constexpr uint8_t kNewGroup[MTL_IP_ADDR_LEN] = {239, 1, 1, 2};
constexpr uint8_t kNewSource[MTL_IP_ADDR_LEN] = {10, 0, 0, 99};
constexpr uint32_t kNewSourceU32 = 0x0A000063;
constexpr uint8_t kUnicast[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{10, 0, 0, 1},
                                                                     {10, 0, 0, 2}};

}  // namespace

class St30RxUpdateSourceGroupTest : public St30RxBaseTest {
 protected:
  void SetUp() override {
    St30RxBaseTest::SetUp();
    ASSERT_EQ(update(kGroup, kGroup), 0);
  }

  int update(const uint8_t* ip_p, const uint8_t* ip_r, uint16_t udp_r = kUdp,
             const uint8_t* sip_r = nullptr) {
    struct st_rx_source_info src = {};
    memcpy(src.ip_addr[MTL_SESSION_PORT_P], ip_p, MTL_IP_ADDR_LEN);
    memcpy(src.ip_addr[MTL_SESSION_PORT_R], ip_r, MTL_IP_ADDR_LEN);
    if (sip_r) memcpy(src.mcast_sip_addr[MTL_SESSION_PORT_R], sip_r, MTL_IP_ADDR_LEN);
    src.udp_port[MTL_SESSION_PORT_P] = kUdp;
    src.udp_port[MTL_SESSION_PORT_R] = udp_r;
    return ut30_update_source(ctx_, &src);
  }
};

/* the session did not join the group of an update whose queue setup failed */
TEST_F(St30RxUpdateSourceGroupTest, UpdateAfterAFailedOneLeavesNoGroupItDidNotJoin) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(kNewGroup, kNewGroup), 0);
  ut_rxw_fail_get(false);

  ASSERT_EQ(update(kGroup, kGroup), 0);

  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
  EXPECT_EQ(ut_rxw_members(kP), 1);
}

TEST_F(St30RxUpdateSourceGroupTest, UpdateAfterAUnicastSourceLeavesNoGroup) {
  ASSERT_EQ(update(kUnicast[0], kUnicast[1]), 0);

  ASSERT_EQ(update(kUnicast[0], kUnicast[1]), 0);

  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
  EXPECT_EQ(ut_rxw_leaves(kP), 1);
}

TEST_F(St30RxUpdateSourceGroupTest, UpdateOfOnePortLeavesTheOtherInItsGroup) {
  ASSERT_EQ(update(kGroup, kNewGroup), 0);

  EXPECT_EQ(ut_rxw_leaves(kP), 0);
}

/* a pkt queued on P while R moves to a new group still makes its frame */
TEST_F(St30RxUpdateSourceGroupTest, UpdateOfOnePortLosesNoPacketOfTheOther) {
  ut30_wire_send_pkt(ctx_, 0, kTs, kP, kGroup, kUdp);
  ASSERT_EQ(update(kGroup, kNewGroup), 0);
  for (int i = 1; i < ppf(); i++) {
    ut30_wire_send_pkt(ctx_, static_cast<uint16_t>(i), kTs + i * spp(), kP, kGroup, kUdp);
    ut30_wire_poll(ctx_);
  }

  EXPECT_EQ(frames_done(), 1);
}

/* the failed update held nothing, so the same source again gets all of it anew */
TEST_F(St30RxUpdateSourceGroupTest, UpdateAfterAFailedOneReceives) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(kNewGroup, kNewGroup), 0);
  ut_rxw_fail_get(false);

  ASSERT_EQ(update(kNewGroup, kNewGroup), 0);
  ut30_wire_send_frame(ctx_, 0, kTs, kP, kNewGroup, kUdp);

  EXPECT_EQ(frames_done(), 1);
}

/* the failed update tore down P too, so the same update again starts the seq of each
 * port: the pkts P sent while it had no queue are no loss of P */
TEST_F(St30RxUpdateSourceGroupTest, UpdateAfterAFailedOneChargesNoLossOfTheTimeBetween) {
  uint16_t seq = 0;
  uint32_t ts = kTs;
  auto frame = [&]() {
    ut30_wire_send_frame(ctx_, seq, ts, kP, kGroup, kUdp);
    seq += ppf();
    ts += ppf() * spp();
  };
  frame();
  ut_rxw_fail_get(true);
  ASSERT_LT(update(kGroup, kNewGroup), 0);
  ut_rxw_fail_get(false);
  frame();
  ASSERT_EQ(update(kGroup, kNewGroup), 0);
  frame();

  EXPECT_EQ(frames_done(), 2);
  EXPECT_EQ(port_ooo(kP), 0u);
  EXPECT_EQ(unrecovered(), 0u);
}

TEST_F(St30RxUpdateSourceGroupTest, FailedUpdateOfOnePortHoldsNothing) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(kGroup, kNewGroup), 0);

  EXPECT_EQ(ut_rxw_queues_out(), 0);
  EXPECT_EQ(ut_rxw_members(kP), 0);
}

TEST_F(St30RxUpdateSourceGroupTest, UpdateOfTheUdpPortOfOnePortReceivesOnTheNewOne) {
  ASSERT_EQ(update(kGroup, kGroup, kNewUdp), 0);

  ut30_wire_send_frame(ctx_, 0, kTs, kR, kGroup, kNewUdp);

  EXPECT_EQ(frames_done(), 1);
}

TEST_F(St30RxUpdateSourceGroupTest, UpdateOfTheSourceOfOnePortJoinsTheNewSource) {
  ASSERT_EQ(update(kGroup, kGroup, kUdp, kNewSource), 0);

  EXPECT_EQ(ut_rxw_source(kR), kNewSourceU32);
}

/* another session of R holds its group, and a port takes one group, so R fails to join */
TEST_F(St30RxUpdateSourceGroupTest, FailedJoinOfOnePortHoldsNothing) {
  ASSERT_EQ(ut_rxw_join_other(kGroup, kR), 0);

  ASSERT_LT(update(kGroup, kNewGroup), 0);

  EXPECT_EQ(ut_rxw_queues_out(), 0);
  EXPECT_EQ(ut_rxw_members(kP), 0);
}

TEST_F(St30RxUpdateSourceGroupTest, UpdateAfterAFailedJoinJoinsEachPort) {
  ASSERT_EQ(ut_rxw_join_other(kGroup, kR), 0);
  ASSERT_LT(update(kGroup, kNewGroup), 0);
  ASSERT_EQ(ut_rxw_leave_other(kGroup, kR), 0);

  ASSERT_EQ(update(kGroup, kNewGroup), 0);

  EXPECT_EQ(ut_rxw_members(kP), 1);
  EXPECT_EQ(ut_rxw_members(kR), 1);
}
