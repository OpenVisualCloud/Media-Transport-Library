/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20_rx_update_source(): the session leaves the multicast groups it joined, and no
 * other, as another session of the port may hold the group. A port whose source is the
 * same keeps its queue, flow and group.
 */

#include <gtest/gtest.h>

#include <cstring>

#include "common/ut_rx_wire.h"
#include "session/st20/st20_rx_test_base.h"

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

class St20RxUpdateSourceGroupTest : public St20RxBaseTest {
 protected:
  void SetUp() override {
    St20RxBaseTest::SetUp();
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
    return ut20_update_source(ctx_, &src);
  }
};

/* the session did not join the group of an update whose queue setup failed */
TEST_F(St20RxUpdateSourceGroupTest, UpdateAfterAFailedOneLeavesNoGroupItDidNotJoin) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(kNewGroup, kNewGroup), 0);
  ut_rxw_fail_get(false);

  ASSERT_EQ(update(kGroup, kGroup), 0);

  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
  EXPECT_EQ(ut_rxw_members(kP), 1);
}

TEST_F(St20RxUpdateSourceGroupTest, UpdateAfterAUnicastSourceLeavesNoGroup) {
  ASSERT_EQ(update(kUnicast[0], kUnicast[1]), 0);

  ASSERT_EQ(update(kUnicast[0], kUnicast[1]), 0);

  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
  EXPECT_EQ(ut_rxw_leaves(kP), 1);
}

TEST_F(St20RxUpdateSourceGroupTest, UpdateOfOnePortLeavesTheOtherInItsGroup) {
  ASSERT_EQ(update(kGroup, kNewGroup), 0);

  EXPECT_EQ(ut_rxw_leaves(kP), 0);
}

/* a pkt queued on P while R moves to a new group still makes its frame */
TEST_F(St20RxUpdateSourceGroupTest, UpdateOfOnePortLosesNoPacketOfTheOther) {
  ut20_wire_send_pkt(ctx_, 0, kTs, kP, kGroup, kUdp);
  ASSERT_EQ(update(kGroup, kNewGroup), 0);
  ut20_wire_send_pkt(ctx_, 1, kTs, kP, kGroup, kUdp);
  ut20_wire_poll(ctx_);

  EXPECT_EQ(frames_received(), 1);
}

/* the failed update held nothing, so the same source again gets all of it anew */
TEST_F(St20RxUpdateSourceGroupTest, UpdateAfterAFailedOneReceives) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(kNewGroup, kNewGroup), 0);
  ut_rxw_fail_get(false);

  ASSERT_EQ(update(kNewGroup, kNewGroup), 0);
  ut20_wire_send_frame(ctx_, kTs, kP, kNewGroup, kUdp);

  EXPECT_EQ(frames_received(), 1);
}

TEST_F(St20RxUpdateSourceGroupTest, FailedUpdateOfOnePortHoldsNothing) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(kGroup, kNewGroup), 0);

  EXPECT_EQ(ut_rxw_queues_out(), 0);
  EXPECT_EQ(ut_rxw_members(kP), 0);
}

TEST_F(St20RxUpdateSourceGroupTest, UpdateOfTheUdpPortOfOnePortReceivesOnTheNewOne) {
  ASSERT_EQ(update(kGroup, kGroup, kNewUdp), 0);

  ut20_wire_send_frame(ctx_, kTs, kR, kGroup, kNewUdp);

  EXPECT_EQ(frames_received(), 1);
}

TEST_F(St20RxUpdateSourceGroupTest, UpdateOfTheSourceOfOnePortJoinsTheNewSource) {
  ASSERT_EQ(update(kGroup, kGroup, kUdp, kNewSource), 0);

  EXPECT_EQ(ut_rxw_source(kR), kNewSourceU32);
}

/* another session of R holds its group, and a port takes one group, so R fails to join */
TEST_F(St20RxUpdateSourceGroupTest, FailedJoinOfOnePortHoldsNothing) {
  ASSERT_EQ(ut_rxw_join_other(kGroup, kR), 0);

  ASSERT_LT(update(kGroup, kNewGroup), 0);

  EXPECT_EQ(ut_rxw_queues_out(), 0);
  EXPECT_EQ(ut_rxw_members(kP), 0);
}

TEST_F(St20RxUpdateSourceGroupTest, UpdateAfterAFailedJoinJoinsEachPort) {
  ASSERT_EQ(ut_rxw_join_other(kGroup, kR), 0);
  ASSERT_LT(update(kGroup, kNewGroup), 0);
  ASSERT_EQ(ut_rxw_leave_other(kGroup, kR), 0);

  ASSERT_EQ(update(kGroup, kNewGroup), 0);

  EXPECT_EQ(ut_rxw_members(kP), 1);
  EXPECT_EQ(ut_rxw_members(kR), 1);
}

TEST_F(St20RxUpdateSourceGroupTest, UpdateOfOnePortGivesTheOtherNoSecondRtcpReceiver) {
  ut20_ctx_enable_rtcp(ctx_);
  ASSERT_EQ(update(kNewGroup, kNewGroup), 0);

  ASSERT_EQ(update(kNewGroup, kGroup), 0);

  EXPECT_EQ(ut20_rtcp_receivers(kP), 1);
}

TEST_F(St20RxUpdateSourceGroupTest, FailedJoinOfOnePortHoldsNoRtcpReceiver) {
  ut20_ctx_enable_rtcp(ctx_);
  ASSERT_EQ(update(kNewGroup, kNewGroup), 0);
  ASSERT_EQ(ut_rxw_join_other(kNewGroup, kR), 0);

  ASSERT_LT(update(kNewGroup, kGroup), 0);

  EXPECT_EQ(ut20_rtcp_receivers(kP), 0);
}
