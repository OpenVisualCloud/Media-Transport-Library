/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st40_tx_update_destination() refuses st_tx_dest_info.mute: st40 has no mute.
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>

#include "session/st40_tx_harness.h"

class St40TxMuteTest : public ::testing::TestWithParam<mtl_session_port> {};

TEST_P(St40TxMuteTest, MuteOfAPortIsNotSupported) {
  ASSERT_EQ(ut_txa_init(), 0);
  ut_txa_ctx* ctx = ut_txa_create();
  ASSERT_NE(ctx, nullptr);
  struct st_tx_dest_info dst = {};
  const uint8_t group[MTL_IP_ADDR_LEN] = {239, 1, 1, 1};
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    memcpy(dst.dip_addr[i], group, MTL_IP_ADDR_LEN);
  dst.mute[GetParam()] = true;

  EXPECT_EQ(ut_txa_update_dest(ctx, &dst), -ENOTSUP);
  ut_txa_destroy(ctx);
}

INSTANTIATE_TEST_SUITE_P(Ports, St40TxMuteTest,
                         ::testing::Values(MTL_SESSION_PORT_P, MTL_SESSION_PORT_R));
