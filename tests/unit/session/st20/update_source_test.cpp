/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20_rx_update_source(): the frames of the new source, whose media clock is
 * not the one of the old source, as when an IS-05 activation switches senders.
 */

#include <gtest/gtest.h>

#include <cstring>

#include "session/st20/st20_rx_test_base.h"

namespace {

constexpr uint32_t kFrameTicks = 3003;
constexpr uint32_t kOldTs = 900000000;
/* behind kOldTs by 10000 s of 90 kHz ticks, as an unsynced sender can be */
constexpr uint32_t kNewTs = 100000;
constexpr int kNewFrames = 3;

/* port i from 192.168.1.(i + 1) */
int update_source(ut20_test_ctx* ctx, int num_port) {
  struct st_rx_source_info src = {};
  for (int i = 0; i < num_port; i++) {
    const uint8_t ip[MTL_IP_ADDR_LEN] = {192, 168, 1, static_cast<uint8_t>(i + 1)};
    memcpy(src.ip_addr[i], ip, MTL_IP_ADDR_LEN);
    src.udp_port[i] = 20000;
  }
  return ut20_update_source(ctx, &src);
}

}  // namespace

class St20RxUpdateSourceRedundantTest : public St20RxBaseTest {};

TEST_F(St20RxUpdateSourceRedundantTest,
       NewSourceBehindOnOnePortIsDeliveredWithTheOtherDetached) {
  ASSERT_EQ(update_source(ctx_, num_port()), 0);
  for (uint32_t f = 0; f < 3; f++)
    feed_full(kOldTs + f * kFrameTicks, MTL_SESSION_PORT_P);
  struct st_rx_source_info src = {};
  src.detach[MTL_SESSION_PORT_P] = true;
  const uint8_t ip[MTL_IP_ADDR_LEN] = {192, 168, 1, 2};
  memcpy(src.ip_addr[MTL_SESSION_PORT_R], ip, MTL_IP_ADDR_LEN);
  src.udp_port[MTL_SESSION_PORT_R] = 20000;
  ASSERT_EQ(ut20_update_source(ctx_, &src), 0);
  src.ip_addr[MTL_SESSION_PORT_R][3] = 9;
  ASSERT_EQ(ut20_update_source(ctx_, &src), 0);
  int before = frames_received();
  uint32_t new_ts = kNewTs;
  for (int f = 1; f < ut20_redundant_error_threshold(); f++, new_ts += kFrameTicks)
    feed_full(new_ts, MTL_SESSION_PORT_R);
  ASSERT_EQ(frames_received(), before) << "a frame behind before the threshold";

  for (int f = 0; f < kNewFrames; f++, new_ts += kFrameTicks)
    feed_full(new_ts, MTL_SESSION_PORT_R);

  EXPECT_EQ(frames_received() - before, kNewFrames);
}
