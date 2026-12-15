/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20p/st22p/st30p_rx_update_source() hand st_rx_source_info.detach to their transport
 * session: the detached port leaves its group, the other stays in it.
 */

#include <gtest/gtest.h>

#include <cstring>

#include "common/ut_rx_wire.h"
#include "pipeline/st20p_harness.h"
#include "pipeline/st22p_harness.h"
#include "pipeline/st30p_harness.h"
#include "session/st20_harness.h"
#include "session/st30_harness.h"

namespace {

constexpr enum mtl_session_port kP = MTL_SESSION_PORT_P;
constexpr enum mtl_session_port kR = MTL_SESSION_PORT_R;
constexpr uint8_t kGroup[MTL_IP_ADDR_LEN] = {239, 1, 1, 1};

struct st_rx_source_info source(bool detach_r) {
  struct st_rx_source_info src = {};
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    memcpy(src.ip_addr[i], kGroup, MTL_IP_ADDR_LEN);
    src.udp_port[i] = 20000;
  }
  src.detach[kR] = detach_r;
  return src;
}

}  // namespace

TEST(St20pRxDetachTest, DetachLeavesTheGroupOfThePortOnly) {
  ASSERT_EQ(ut20_init(), 0);
  ASSERT_EQ(ut20p_init(), 0);
  ut20_test_ctx* session = ut20_ctx_create_geom(2, 2);
  ASSERT_NE(session, nullptr);
  ut20p_ctx* pipe = ut20p_ctx_create(2);
  ASSERT_NE(pipe, nullptr);
  ut20p_set_transport(pipe, ut20_handle(session));
  struct st_rx_source_info attach = source(false), detach = source(true);
  ASSERT_EQ(st20p_rx_update_source(ut20p_handle(pipe), &attach), 0);

  EXPECT_EQ(st20p_rx_update_source(ut20p_handle(pipe), &detach), 0);

  EXPECT_EQ(ut_rxw_members(kR), 0);
  EXPECT_EQ(ut_rxw_members(kP), 1);
  ut20p_ctx_destroy(pipe);
  ut20_ctx_destroy(session);
}

TEST(St22pRxDetachTest, DetachLeavesTheGroupOfThePortOnly) {
  ASSERT_EQ(ut20_init(), 0);
  ASSERT_EQ(ut22p_init(), 0);
  ut20_test_ctx* session = ut20_ctx_create_geom(2, 2);
  ASSERT_NE(session, nullptr);
  ut20_ctx_enable_st22(session);
  ut22p_ctx* pipe = ut22p_ctx_create(2);
  ASSERT_NE(pipe, nullptr);
  ut22p_set_transport(pipe, ut20_handle22(session));
  struct st_rx_source_info attach = source(false), detach = source(true);
  ASSERT_EQ(st22p_rx_update_source(ut22p_handle(pipe), &attach), 0);

  EXPECT_EQ(st22p_rx_update_source(ut22p_handle(pipe), &detach), 0);

  EXPECT_EQ(ut_rxw_members(kR), 0);
  EXPECT_EQ(ut_rxw_members(kP), 1);
  ut22p_ctx_destroy(pipe);
  ut20_ctx_destroy(session);
}

TEST(St30pRxDetachTest, DetachLeavesTheGroupOfThePortOnly) {
  ASSERT_EQ(ut30_init(), 0);
  ASSERT_EQ(ut30p_init(), 0);
  ut30_test_ctx* session = ut30_ctx_create(2);
  ASSERT_NE(session, nullptr);
  ut30p_ctx* pipe = ut30p_ctx_create(2);
  ASSERT_NE(pipe, nullptr);
  ut30p_set_transport(pipe, ut30_handle(session));
  struct st_rx_source_info attach = source(false), detach = source(true);
  ASSERT_EQ(st30p_rx_update_source(ut30p_handle(pipe), &attach), 0);

  EXPECT_EQ(st30p_rx_update_source(ut30p_handle(pipe), &detach), 0);

  EXPECT_EQ(ut_rxw_members(kR), 0);
  EXPECT_EQ(ut_rxw_members(kP), 1);
  ut30p_ctx_destroy(pipe);
  ut30_ctx_destroy(session);
}
