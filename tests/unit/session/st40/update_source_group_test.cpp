/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st40_rx_update_source(): the session leaves the multicast groups it joined, and no
 * other, as another session of the port may hold the group.
 */

#include <gtest/gtest.h>

#include <cstring>

#include "common/ut_rx_wire.h"
#include "session/st40/st40_rx_test_base.h"

namespace {

constexpr int kP = MTL_SESSION_PORT_P;
constexpr uint8_t kGroup[MTL_IP_ADDR_LEN] = {239, 1, 1, 1};
constexpr uint8_t kNewGroup[MTL_IP_ADDR_LEN] = {239, 1, 1, 2};
constexpr uint8_t kUnicast[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{10, 0, 0, 1},
                                                                     {10, 0, 0, 2}};

}  // namespace

class St40RxUpdateSourceGroupTest : public St40RxBaseTest {
 protected:
  void SetUp() override {
    St40RxBaseTest::SetUp();
    ASSERT_EQ(update(kGroup, kGroup), 0);
  }

  int update(const uint8_t* ip_p, const uint8_t* ip_r) {
    struct st_rx_source_info src = {};
    memcpy(src.ip_addr[MTL_SESSION_PORT_P], ip_p, MTL_IP_ADDR_LEN);
    memcpy(src.ip_addr[MTL_SESSION_PORT_R], ip_r, MTL_IP_ADDR_LEN);
    src.udp_port[MTL_SESSION_PORT_P] = src.udp_port[MTL_SESSION_PORT_R] = 30000;
    return ut40_update_source(ctx_, &src);
  }
};

/* the session did not join the group of an update whose queue setup failed */
TEST_F(St40RxUpdateSourceGroupTest, UpdateAfterAFailedOneLeavesNoGroupItDidNotJoin) {
  ut_rxw_fail_get(true);
  ASSERT_LT(update(kNewGroup, kNewGroup), 0);
  ut_rxw_fail_get(false);

  ASSERT_EQ(update(kGroup, kGroup), 0);

  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
  EXPECT_EQ(ut_rxw_members(kP), 1);
}

TEST_F(St40RxUpdateSourceGroupTest, UpdateAfterAUnicastSourceLeavesNoGroup) {
  ASSERT_EQ(update(kUnicast[0], kUnicast[1]), 0);

  ASSERT_EQ(update(kUnicast[0], kUnicast[1]), 0);

  EXPECT_EQ(ut_rxw_stray_leaves(), 0);
  EXPECT_EQ(ut_rxw_leaves(kP), 1);
}
