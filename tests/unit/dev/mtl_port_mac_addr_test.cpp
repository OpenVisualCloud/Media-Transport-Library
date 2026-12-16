/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <array>
#include <cerrno>

#include "dev/mt_dev_harness.h"

using Mac = std::array<uint8_t, MTL_MAC_ADDR_LEN>;

class MtlPortMacAddrTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_dev_create_ctx();
    ASSERT_NE(ctx_, nullptr);
  }

  void TearDown() override {
    ut_dev_destroy_ctx(ctx_);
  }

  ut_dev_ctx* ctx_ = nullptr;
};

TEST_F(MtlPortMacAddrTest, DpdkPortGivesTheEthdevMac) {
  const Mac want = {0x02, 0x00, 0x5e, 0x10, 0x00, 0x01};
  int ret = ut_dev_set_null_port(ctx_, want.data());
  if (ret == -ENOENT) GTEST_SKIP() << "no net_null driver in this DPDK";
  ASSERT_EQ(ret, 0);

  Mac mac = {};
  ASSERT_EQ(ut_dev_port_mac_addr(ctx_, MTL_PORT_P, mac.data()), 0);
  EXPECT_EQ(mac, want);
}

TEST_F(MtlPortMacAddrTest, DpdkPortWithoutAnEthdevGivesAnError) {
  ut_dev_set_gone_port(ctx_);

  Mac mac = {};
  EXPECT_LT(ut_dev_port_mac_addr(ctx_, MTL_PORT_P, mac.data()), 0);
}

TEST_F(MtlPortMacAddrTest, KernelPortGivesTheInterfaceMac) {
  const Mac want = {0x02, 0x00, 0x5e, 0x10, 0x00, 0x02};
  ut_dev_set_kernel_mac(ctx_, want.data());

  Mac mac = {};
  ASSERT_EQ(ut_dev_port_mac_addr(ctx_, MTL_PORT_P, mac.data()), 0);
  EXPECT_EQ(mac, want);
}

TEST_F(MtlPortMacAddrTest, KernelPortWithoutAMacGivesAllZero) {
  const Mac none = {};
  ut_dev_set_kernel_mac(ctx_, none.data());

  Mac mac = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  ASSERT_EQ(ut_dev_port_mac_addr(ctx_, MTL_PORT_P, mac.data()), 0);
  EXPECT_EQ(mac, none);
}

TEST_F(MtlPortMacAddrTest, NullHandleRejected) {
  Mac mac = {};
  EXPECT_EQ(mtl_port_mac_addr(nullptr, MTL_PORT_P, mac.data()), -EINVAL);
}

TEST_F(MtlPortMacAddrTest, HandleThatIsNotAnInstanceRejected) {
  Mac mac = {};
  EXPECT_EQ(ut_dev_port_mac_addr_not_instance(ctx_, mac.data()), -EINVAL);
}

TEST_F(MtlPortMacAddrTest, PortOutsideTheInstanceRejected) {
  Mac mac = {};
  EXPECT_EQ(ut_dev_port_mac_addr(ctx_, MTL_PORT_R, mac.data()), -EINVAL)
      << "the instance has port P only";
}

TEST_F(MtlPortMacAddrTest, NullMacRejected) {
  EXPECT_EQ(ut_dev_port_mac_addr(ctx_, MTL_PORT_P, nullptr), -EINVAL);
}

/* each port reads its own MAC, not the MAC of port P */
TEST_F(MtlPortMacAddrTest, EachPortGivesItsOwnMac) {
  const Mac p = {0x02, 0x00, 0x5e, 0x10, 0x00, 0x0a};
  const Mac r = {0x02, 0x00, 0x5e, 0x10, 0x00, 0x0b};
  ut_dev_set_kernel_mac(ctx_, p.data());
  ut_dev_add_kernel_port_r(ctx_, r.data());

  Mac mac = {};
  ASSERT_EQ(ut_dev_port_mac_addr(ctx_, MTL_PORT_R, mac.data()), 0);
  EXPECT_EQ(mac, r);
  ASSERT_EQ(ut_dev_port_mac_addr(ctx_, MTL_PORT_P, mac.data()), 0);
  EXPECT_EQ(mac, p);
}
