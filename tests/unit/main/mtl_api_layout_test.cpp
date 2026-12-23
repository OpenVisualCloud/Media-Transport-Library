/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The x86_64 layout of the init structs that an application gives mtl_init(). A change
 * of a value here is an ABI change: CHANGELOG.md records it with an "ABI:" line.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='MtlApiLayout*'
 */

#include <gtest/gtest.h>
#include <mtl_api.h>

#include <cstddef>

#if defined(__x86_64__) || defined(_M_X64)

TEST(MtlApiLayout, PortParamsKeepTheirFieldsBeforeMacAddr) {
  EXPECT_EQ(offsetof(struct mtl_port_init_params, flags), 0u);
  EXPECT_EQ(offsetof(struct mtl_port_init_params, socket_id), 8u);
  EXPECT_EQ(offsetof(struct mtl_port_init_params, rl_burst_size), 12u);
}

TEST(MtlApiLayout, PortParamsHoldMacAddrAtTheEnd) {
  EXPECT_EQ(offsetof(struct mtl_port_init_params, mac_addr), 16u);
  EXPECT_EQ(sizeof(((struct mtl_port_init_params*)nullptr)->mac_addr),
            (size_t)MTL_MAC_ADDR_LEN);
  EXPECT_EQ(sizeof(struct mtl_port_init_params), 24u);
}

TEST(MtlApiLayout, InitParamsKeepEachFieldBeforePortParams) {
  EXPECT_EQ(offsetof(struct mtl_init_params, flags), 744u);
  EXPECT_EQ(offsetof(struct mtl_init_params, lcores), 768u);
  EXPECT_EQ(offsetof(struct mtl_init_params, ptp_get_time_fn), 2840u);
  EXPECT_EQ(offsetof(struct mtl_init_params, ki), 2936u);
  EXPECT_EQ(offsetof(struct mtl_init_params, port_params), 2944u);
}

TEST(MtlApiLayout, InitParamsMoveEachFieldAfterPortParams) {
  EXPECT_EQ(offsetof(struct mtl_init_params, main_lcore),
            offsetof(struct mtl_init_params, port_params) +
                MTL_PORT_MAX * sizeof(struct mtl_port_init_params));
  EXPECT_EQ(offsetof(struct mtl_init_params, main_lcore), 3136u);
  EXPECT_EQ(offsetof(struct mtl_init_params, hdr_split_slots), 3144u);
  EXPECT_EQ(offsetof(struct mtl_init_params, hdr_split_mode), 3148u);
  EXPECT_EQ(sizeof(struct mtl_init_params), 3152u);
}

#endif
