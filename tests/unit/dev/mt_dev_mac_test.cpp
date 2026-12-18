/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <cstring>

#include "dev/mt_dev_harness.h"

class MtDevMacTest : public testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
  }

  void TearDown() override {
    ut_dev_log_stop();
    ut_dev_destroy_ctx(ctx_);
  }

  bool MacSet() {
    for (int i = 0; i < ut_dev_event_count(ctx_); i++) {
      if (ut_dev_event_at(ctx_, i) == UT_DEV_EVENT_MAC_SET) return true;
    }
    return false;
  }

  ut_dev_ctx* ctx_ = nullptr;
};

TEST_F(MtDevMacTest, ThePortKeepsTheNicMacWithNoUserMac) {
  ASSERT_EQ(ut_dev_start_port(ctx_), 0);
  EXPECT_FALSE(MacSet());
}

TEST_F(MtDevMacTest, ThePortTakesTheUserMacAtStart) {
  const uint8_t mac[6] = {0x02, 0x4d, 0x39, 0x00, 0x01, 0x05};
  ut_dev_set_user_mac(ctx_, mac);
  ASSERT_EQ(ut_dev_start_port(ctx_), 0);
  ASSERT_TRUE(MacSet());
  uint8_t set[6];
  ut_dev_mac_set_addr(ctx_, set);
  EXPECT_EQ(memcmp(set, mac, sizeof(mac)), 0);
  EXPECT_TRUE(ut_dev_port_started(ctx_));
}

TEST_F(MtDevMacTest, AFailedMacSetWarnsAndThePortRuns) {
  const uint8_t mac[6] = {0x02, 0x4d, 0x39, 0x00, 0x01, 0x05};
  ut_dev_set_user_mac(ctx_, mac);
  ut_dev_fail_mac_set(ctx_, -ENOTSUP);
  ut_dev_log_start();
  ASSERT_EQ(ut_dev_start_port(ctx_), 0);
  ut_dev_log_stop();
  EXPECT_TRUE(MacSet());
  EXPECT_EQ(ut_dev_warn_lines(), 1);
  EXPECT_TRUE(ut_dev_port_started(ctx_));
}

/* af_packet sets the MAC of the host netdev, and the netdev keeps it after the exit */
TEST_F(MtDevMacTest, AnAfPacketPortMakesNoMacSet) {
  const uint8_t mac[6] = {0x02, 0x4d, 0x39, 0x00, 0x01, 0x05};
  ut_dev_set_user_mac(ctx_, mac);
  ut_dev_set_pmd(ctx_, MTL_PMD_DPDK_AF_PACKET);
  ASSERT_EQ(ut_dev_start_port(ctx_), 0);
  EXPECT_FALSE(MacSet());
}

TEST_F(MtDevMacTest, AnAfXdpPortMakesNoMacSet) {
  const uint8_t mac[6] = {0x02, 0x4d, 0x39, 0x00, 0x01, 0x06};
  ut_dev_set_user_mac(ctx_, mac);
  ut_dev_set_pmd(ctx_, MTL_PMD_DPDK_AF_XDP);
  ASSERT_EQ(ut_dev_start_port(ctx_), 0);
  EXPECT_FALSE(MacSet());
}

/* the kernel netdev of the port carries its ARP and other kernel traffic */
TEST_F(MtDevMacTest, TheVirtioUserNetdevTakesTheUserMac) {
#ifdef _WIN32
  GTEST_SKIP() << "no virtio_user on Windows";
#endif
  const uint8_t mac[6] = {0x02, 0x4d, 0x39, 0x00, 0x01, 0x05};
  ut_dev_set_user_mac(ctx_, mac);
  EXPECT_NE(std::strstr(ut_dev_virtio_user_args(ctx_), "mac=02:4D:39:00:01:05"), nullptr)
      << ut_dev_virtio_user_args(ctx_);
}

TEST_F(MtDevMacTest, TheVirtioUserNetdevKeepsTheNicMacWithNoUserMac) {
#ifdef _WIN32
  GTEST_SKIP() << "no virtio_user on Windows";
#endif
  EXPECT_NE(std::strstr(ut_dev_virtio_user_args(ctx_), "mac=AA:BB:CC:00:00:01"), nullptr)
      << ut_dev_virtio_user_args(ctx_);
}
