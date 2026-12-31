/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * A session that waits for ARP, in its create or in a change of its address, does not
 * stop the other sessions, nor itself.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*ArpWait*'
 */

#include <gtest/gtest.h>

#include <string>

#include "session/arp_wait_harness.h"

namespace {

class ArpWaitTest : public ::testing::TestWithParam<ut_arp_session> {
 protected:
  void ExpectTheFullWait(const ut_arp_result& r) {
    EXPECT_TRUE(r.failed);
    EXPECT_GE(r.ms, UT_ARP_TIMEOUT_MS) << "it did not wait for ARP";
    EXPECT_LT(r.ms, 3 * UT_ARP_TIMEOUT_MS);
  }
};

TEST_P(ArpWaitTest, ACreateDoesNotBlockTheOtherSessions) {
  ut_arp_result r = {};

  ASSERT_EQ(0, ut_arp_create(GetParam(), &r));
  ExpectTheFullWait(r);
  EXPECT_TRUE(r.lock_free) << "no other session can be created or freed";
}

TEST_P(ArpWaitTest, AnUpdateDoesNotStopTheSession) {
  ut_arp_result r = {};

  ASSERT_EQ(0, ut_arp_update(GetParam(), &r));
  ExpectTheFullWait(r);
  EXPECT_TRUE(r.lock_free);
  EXPECT_TRUE(r.tasklet_runs) << "the session sends or receives nothing in the wait";
  EXPECT_TRUE(r.address_kept) << "the session is lost after an update that failed";
}

std::string SessionName(const ::testing::TestParamInfo<ut_arp_session>& info) {
  const char* const names[] = {"TxSt20", "TxSt22", "TxSt30",
                               "TxSt40", "RxSt20", "RxSt22"};
  return names[info.param];
}

INSTANTIATE_TEST_SUITE_P(, ArpWaitTest,
                         ::testing::Values(UT_ARP_TX_ST20, UT_ARP_TX_ST22, UT_ARP_TX_ST30,
                                           UT_ARP_TX_ST40, UT_ARP_RX_ST20,
                                           UT_ARP_RX_ST22),
                         SessionName);

}  // namespace
