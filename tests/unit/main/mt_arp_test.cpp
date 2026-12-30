/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The wait for an ARP reply, as a session create or a destination update to a unicast
 * address that is not in the cache yet.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='MtArpWaitTest.*'
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <string>

#include "main/mt_arp_harness.h"
#include "session/stderr_capture.h"

namespace {

constexpr int kReplyMs = 1;
constexpr int kAbortMs = 1;
constexpr int kPollMs = 10;
constexpr int kTimeoutMs = 20000;
constexpr int kLogPeriodMs = 5000;

int count(const std::string& text, const std::string& what) {
  int n = 0;
  for (size_t pos = text.find(what); pos != std::string::npos;
       pos = text.find(what, pos + 1))
    n++;
  return n;
}

}  // namespace

TEST(MtArpWaitTest, ReplyEndsTheWaitWithinOnePoll) {
  int waited_ms = -1;

  EXPECT_EQ(ut_arp_wait(kReplyMs, -1, kTimeoutMs, &waited_ms), 0);

  EXPECT_LE(waited_ms, kPollMs);
}

TEST(MtArpWaitTest, NoReplyFailsAfterTheTimeout) {
  int waited_ms = -1;

  EXPECT_EQ(ut_arp_wait(-1, -1, kTimeoutMs, &waited_ms), -EIO);

  /* the last poll ends at most one step past the timeout */
  EXPECT_GE(waited_ms, kTimeoutMs);
  EXPECT_LE(waited_ms, kTimeoutMs + kPollMs);
}

TEST(MtArpWaitTest, WaitIsLoggedEveryFiveSeconds) {
  int waited_ms = -1;

  std::string log =
      ut_session::capture_stderr([&] { ut_arp_wait(-1, -1, kTimeoutMs, &waited_ms); });

  EXPECT_EQ(count(log, "cache waiting arp"), kTimeoutMs / kLogPeriodMs);
}

TEST(MtArpWaitTest, ZeroTimeoutDoesNotWait) {
  int waited_ms = -1;

  EXPECT_EQ(ut_arp_wait(-1, -1, 0, &waited_ms), -EIO);

  EXPECT_EQ(waited_ms, 0);
}

TEST(MtArpWaitTest, AbortEndsTheWaitWithinOnePoll) {
  int waited_ms = -1;

  EXPECT_EQ(ut_arp_wait(-1, kAbortMs, kTimeoutMs, &waited_ms), -EIO);

  EXPECT_LE(waited_ms, kPollMs);
}
