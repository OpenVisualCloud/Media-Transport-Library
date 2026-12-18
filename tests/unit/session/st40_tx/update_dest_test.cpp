/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st40_tx_update_destination() changes the destinations of a call together, and looks
 * them up without the session lock.
 */

#include <gtest/gtest.h>

#include <array>
#include <cstring>

#include "session/st40_tx_harness.h"

namespace {

constexpr uint8_t kGroup[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{239, 1, 1, 1},
                                                                   {239, 1, 1, 2}};
constexpr uint32_t kGroupPU32 = 0xEF010101;
using Mac = std::array<uint8_t, 6>;
constexpr Mac kGroupMacP = {0x01, 0x00, 0x5e, 0x01, 0x01, 0x01};
constexpr Mac kNewGroupMac = {0x01, 0x00, 0x5e, 0x09, 0x09, 0x09};
constexpr uint8_t kNewGroup[MTL_IP_ADDR_LEN] = {239, 9, 9, 9};
/* not on the /24 of the port, which has no gateway */
constexpr uint8_t kNoRoute[MTL_IP_ADDR_LEN] = {10, 0, 0, 1};
/* on the /24 of the port; ARP gets no reply */
constexpr uint8_t kUnicast[MTL_IP_ADDR_LEN] = {192, 168, 0, 2};

}  // namespace

TEST(St40TxUpdateDestTest, UpdateThatFailsAtRLeavesTheDestinationOfP) {
  ASSERT_EQ(ut_txa_init(), 0);
  ut_txa_ctx* ctx = ut_txa_create();
  ASSERT_NE(ctx, nullptr);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr, kGroup, sizeof(kGroup));
  ASSERT_EQ(ut_txa_update_dest_held(ctx, &dst), 0);
  ASSERT_EQ(ut_txa_hdr_dip(ctx, MTL_SESSION_PORT_P), kGroupPU32);
  memcpy(dst.dip_addr[MTL_SESSION_PORT_P], kNewGroup, MTL_IP_ADDR_LEN);
  memcpy(dst.dip_addr[MTL_SESSION_PORT_R], kNoRoute, MTL_IP_ADDR_LEN);

  EXPECT_LT(ut_txa_update_dest_held(ctx, &dst), 0);

  EXPECT_EQ(ut_txa_hdr_dip(ctx, MTL_SESSION_PORT_P), kGroupPU32);
  ut_txa_destroy(ctx);
}

TEST(St40TxUpdateDestTest, UpdateSetsEachPortToTheMacOfItsDestination) {
  ASSERT_EQ(ut_txa_init(), 0);
  ut_txa_ctx* ctx = ut_txa_create();
  ASSERT_NE(ctx, nullptr);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr, kGroup, sizeof(kGroup));
  ASSERT_EQ(ut_txa_update_dest_held(ctx, &dst), 0);
  memcpy(dst.dip_addr[MTL_SESSION_PORT_R], kNewGroup, MTL_IP_ADDR_LEN);

  ASSERT_EQ(ut_txa_update_dest_held(ctx, &dst), 0);

  Mac mac_p, mac_r;
  ut_txa_hdr_dmac(ctx, MTL_SESSION_PORT_P, mac_p.data());
  ut_txa_hdr_dmac(ctx, MTL_SESSION_PORT_R, mac_r.data());
  EXPECT_EQ(mac_p, kGroupMacP);
  EXPECT_EQ(mac_r, kNewGroupMac);
  ut_txa_destroy(ctx);
}

/* the tasklet skips a session whose lock is held: none while ARP waits */
TEST(St40TxUpdateDestTest, ArpWaitForANewDestinationHoldsNoSessionLock) {
  ASSERT_EQ(ut_txa_init(), 0);
  ut_txa_ctx* ctx = ut_txa_create();
  ASSERT_NE(ctx, nullptr);
  ut_txa_arp_wait(ctx, kUnicast);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[MTL_SESSION_PORT_P], kUnicast, MTL_IP_ADDR_LEN);
  memcpy(dst.dip_addr[MTL_SESSION_PORT_R], kGroup[MTL_SESSION_PORT_R], MTL_IP_ADDR_LEN);

  EXPECT_LT(ut_txa_update_dest_held(ctx, &dst), 0);

  EXPECT_EQ(ut_txa_arp_waits(ctx, false), 1);
  EXPECT_EQ(ut_txa_arp_waits(ctx, true), 0);
  ut_txa_destroy(ctx);
}
