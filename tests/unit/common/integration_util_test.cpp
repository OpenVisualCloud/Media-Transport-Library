/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The address ranges and the test data of KahawaiTest (test_util.h).
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='IntegrationUtilTest.*'
 */

#include <gtest/gtest.h>

#include <array>
#include <thread>

#include "../../integration_tests/test_util.h"

namespace {

using Ip = std::array<uint8_t, 4>;

TEST(IntegrationUtilTest, RangeGivesItsAddresses) {
  Ip ip = {};
  ASSERT_TRUE(st_test_range_ip("192.168.11.0/25", false, 1, ip.data()));
  EXPECT_EQ(ip, (Ip{192, 168, 11, 1}));
  ASSERT_TRUE(st_test_range_ip("239.1.11.128/25", true, 126, ip.data()));
  EXPECT_EQ(ip, (Ip{239, 1, 11, 254}));
}

TEST(IntegrationUtilTest, RangeRefusesItsFirstAndLastAddress) {
  Ip ip = {};
  EXPECT_FALSE(st_test_range_ip("192.168.11.0/25", false, 0, ip.data()));
  EXPECT_FALSE(st_test_range_ip("192.168.11.0/25", false, 127, ip.data()));
  EXPECT_TRUE(st_test_range_ip("192.168.11.0/30", false, 2, ip.data()));
  EXPECT_FALSE(st_test_range_ip("192.168.11.0/30", false, 3, ip.data()));
  EXPECT_FALSE(st_test_range_ip("192.168.11.0/32", false, 1, ip.data()));
}

TEST(IntegrationUtilTest, RangeRefusesInvalidText) {
  Ip ip = {};
  for (const char* range :
       {"", "192.168.11.0", "192.168.11.0/", "192.168.11/25", "192.168.256.0/25",
        "192.168.11.0/0", "192.168.11.0/33", "192.168.11.0/250", "192.168.11.0/25 ",
        "192.168.11.0/-7", "192.168.11.1/25", "a.b.c.d/25"})
    EXPECT_FALSE(st_test_range_ip(range, false, 1, ip.data())) << range;
}

TEST(IntegrationUtilTest, RangeRefusesTheOtherKindOfAddress) {
  Ip ip = {};
  EXPECT_FALSE(st_test_range_ip("239.1.11.0/25", false, 1, ip.data()));
  EXPECT_FALSE(st_test_range_ip("192.168.11.0/25", true, 1, ip.data()));
}

TEST(IntegrationUtilTest, EachThreadGetsTheSameTestData) {
  std::array<uint8_t, 100> outer = {}, inner = {};
  std::thread([&] {
    std::thread([&] { st_test_rand_data(inner.data(), inner.size(), 0); }).join();
    st_test_rand_data(outer.data(), outer.size(), 0);
  }).join();
  EXPECT_EQ(outer, inner);
}

}  // namespace
