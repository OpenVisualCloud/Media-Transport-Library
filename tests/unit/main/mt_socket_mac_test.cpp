/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The ARP lookup of a kernel port ends, whether the kernel can send the request or not.
 * Each case runs in its own process, which an alarm ends if the lookup does not.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='MtSocketMac*'
 */

#include <gtest/gtest.h>
#include <unistd.h>

#include "main/mt_socket_mac_harness.h"

namespace {

constexpr int kTimeoutMs = 300;
constexpr int kLongTimeoutMs = 60 * 1000;
constexpr unsigned int kAlarmS = 5;

/* the kernel refuses a send to it without SO_BROADCAST */
constexpr uint8_t kNoSend[4] = {127, 255, 255, 255};
/* lo sends to it, and nobody answers */
constexpr uint8_t kNoAnswer[4] = {127, 0, 0, 77};

void LookUpAndExit(const uint8_t ip[4], int timeout_ms, bool aborted) {
  alarm(kAlarmS);
  _exit(ut_socket_get_mac(ip, timeout_ms, aborted) < 0 ? 0 : 1);
}

TEST(MtSocketMacTest, EndsWhenTheRequestCannotBeSent) {
  EXPECT_EXIT(LookUpAndExit(kNoSend, kTimeoutMs, false), ::testing::ExitedWithCode(0),
              "no ARP answer from 127.255.255.255 on lo in 300 ms: Permission denied");
}

TEST(MtSocketMacTest, EndsWhenNobodyAnswers) {
  EXPECT_EXIT(LookUpAndExit(kNoAnswer, kTimeoutMs, false), ::testing::ExitedWithCode(0),
              "no ARP answer from 127.0.0.77 on lo in 300 ms\n");
}

TEST(MtSocketMacTest, EndsAtAnAbort) {
  for (const auto* ip : {kNoSend, kNoAnswer})
    EXPECT_EXIT(LookUpAndExit(ip, kLongTimeoutMs, true), ::testing::ExitedWithCode(0),
                "aborted");
}

}  // namespace
