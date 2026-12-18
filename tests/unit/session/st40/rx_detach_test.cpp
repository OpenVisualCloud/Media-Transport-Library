/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st40_rx_update_source() refuses st_rx_source_info.detach: st40 has no detach.
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>

#include "session/st40/st40_rx_test_base.h"

class St40RxDetachTest : public St40RxBaseTest,
                         public ::testing::WithParamInterface<mtl_session_port> {};

TEST_P(St40RxDetachTest, DetachOfAPortIsNotSupported) {
  struct st_rx_source_info src = {};
  const uint8_t group[MTL_IP_ADDR_LEN] = {239, 1, 1, 1};
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    memcpy(src.ip_addr[i], group, MTL_IP_ADDR_LEN);
  src.detach[GetParam()] = true;

  EXPECT_EQ(ut40_update_source(ctx_, &src), -ENOTSUP);
}

INSTANTIATE_TEST_SUITE_P(Ports, St40RxDetachTest,
                         ::testing::Values(MTL_SESSION_PORT_P, MTL_SESSION_PORT_R));
