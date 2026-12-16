/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The join of a multicast group sends its IGMPv3 membership report twice.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='CniMcastJoin*'
 */

#include <gtest/gtest.h>

#include "cni/mt_cni_harness.h"

namespace {

/* RFC 1071 checksum of the report that joins group with any source, RFC 3376 4.2. */
uint16_t JoinReportChecksum(const uint8_t group[4]) {
  const uint8_t report[] = {0x22, 0, 0, 0, 0,        0,        0,        1,
                            4,    0, 0, 0, group[0], group[1], group[2], group[3]};
  uint32_t sum = 0;
  for (size_t i = 0; i < sizeof(report); i += 2) sum += report[i] << 8 | report[i + 1];
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  return ~sum & 0xffff;
}

TEST(CniMcastJoin, ReportWithZeroChecksumIsSent) {
  const uint8_t group[4] = {239, 1, 234, 252};
  ASSERT_EQ(JoinReportChecksum(group), 0);
  ut_cni_ctx* ctx = ut_cni_create();
  ASSERT_NE(ctx, nullptr);
  EXPECT_EQ(ut_cni_mcast_join(ctx, group), 0);
  EXPECT_EQ(ut_cni_tx_pkts(ctx), 2);
  ut_cni_destroy(ctx);
}

}  // namespace
