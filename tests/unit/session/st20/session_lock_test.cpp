/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The RX video tasklet holds a session's spinlock while it polls the session and runs
 * its callbacks. Pins what the public calls on that session do from there, from another
 * session's callback on that scheduler, and from another thread.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20RxSessionLock*'
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <string>

#include "session/st20_harness.h"

namespace {

class St20RxSessionLockTest : public ::testing::TestWithParam<ut20_cb_api> {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, ut20_init());
    ctx_ = ut20_cb_create();
    ASSERT_NE(nullptr, ctx_);
  }
  void TearDown() override {
    ut20_cb_destroy(ctx_);
  }
  ut20_cb_ctx* ctx_ = nullptr;
};

using St20RxSessionLockOwnStatsTest = St20RxSessionLockTest;
using St20RxSessionLockOwnControlTest = St20RxSessionLockTest;
using St20RxSessionLockPeerStatsTest = St20RxSessionLockTest;
using St20RxSessionLockPeerControlTest = St20RxSessionLockTest;
using St20RxSessionLockOtherThreadTest = St20RxSessionLockTest;
using St20RxSessionLockMigrateTest = St20RxSessionLockTest;

/* The scheduler thread already holds the lock there, and keeps it for the rest of the
 * poll. */
TEST_P(St20RxSessionLockOwnStatsTest, WorkFromTheSessionsOwnCallback) {
  EXPECT_EQ(0, ut20_cb_call_in_poll(ctx_, GetParam(), 0));
  EXPECT_TRUE(ut20_cb_took_effect(ctx_, GetParam()));
  EXPECT_TRUE(ut20_cb_poll_kept_lock(ctx_));
  EXPECT_FALSE(ut20_cb_polling(ctx_)); /* later callers on that thread lock again */
}

/* The tasklet still uses the session after the callback returns. */
TEST_P(St20RxSessionLockOwnControlTest, LeavesTheSessionWorking) {
  ASSERT_EQ(-EBUSY, ut20_cb_call_in_poll(ctx_, GetParam(), 0));
  EXPECT_FALSE(ut20_cb_took_effect(ctx_, GetParam()));

  ut20_cb_run_pass(ctx_);
  EXPECT_EQ(2, ut20_cb_polls(ctx_, 0));
  EXPECT_EQ(0, ut20_cb_call(ctx_, GetParam()));
  EXPECT_TRUE(ut20_cb_took_effect(ctx_, GetParam()));
}

/* Only the polled session's lock is held there. */
TEST_P(St20RxSessionLockPeerStatsTest, WorkFromAnotherSessionsCallback) {
  EXPECT_EQ(0, ut20_cb_call_in_poll(ctx_, GetParam(), 1));
  EXPECT_TRUE(ut20_cb_took_effect(ctx_, GetParam()));
  EXPECT_TRUE(ut20_cb_poll_kept_lock(ctx_));
}

/* Waiting would stall the scheduler for as long as the other thread holds it. */
TEST_P(St20RxSessionLockPeerStatsTest, ReturnBusyWhileAnotherThreadHoldsTheLock) {
  bool returned_while_held = false;

  EXPECT_EQ(-EBUSY,
            ut20_cb_call_in_poll_while_held(ctx_, GetParam(), 1, &returned_while_held));
  EXPECT_TRUE(returned_while_held);
  EXPECT_FALSE(ut20_cb_took_effect(ctx_, GetParam()));
}

/* Refused by thread, not by lock state, which other threads change. */
TEST_P(St20RxSessionLockPeerControlTest, ReturnsBusyFromAnotherSessionsCallback) {
  EXPECT_EQ(-EBUSY, ut20_cb_call_in_poll(ctx_, GetParam(), 1));
  EXPECT_FALSE(ut20_cb_took_effect(ctx_, GetParam()));
}

TEST_P(St20RxSessionLockOtherThreadTest, WaitsForThePollThenTakesEffect) {
  bool returned_during_poll = true;

  EXPECT_EQ(0, ut20_cb_call_during_poll(ctx_, GetParam(), &returned_during_poll));
  EXPECT_FALSE(returned_during_poll);
  EXPECT_TRUE(ut20_cb_took_effect(ctx_, GetParam()));
}

/* A call that waited out the move releases the old slot and works under the new one. */
TEST_P(St20RxSessionLockMigrateTest, TakesTheSlotTheSessionMovedTo) {
  bool old_slot_free = false, waited_for_new_slot = false;

  EXPECT_EQ(0, ut20_cb_call_during_migrate(ctx_, GetParam(), &old_slot_free,
                                           &waited_for_new_slot));
  EXPECT_TRUE(old_slot_free);
  EXPECT_TRUE(waited_for_new_slot);
  EXPECT_TRUE(ut20_cb_took_effect(ctx_, GetParam()));
}

std::string CallName(const ::testing::TestParamInfo<ut20_cb_api>& info) {
  switch (info.param) {
    case UT20_CB_STATS_GET:
      return "StatsGet";
    case UT20_CB_STATS_RESET:
      return "StatsReset";
    case UT20_CB_UPDATE_SRC:
      return "UpdateSource";
    case UT20_CB_FREE:
      return "Free";
    case UT20_CB_ST22_UPDATE_SRC:
      return "St22UpdateSource";
    case UT20_CB_ST22_FREE:
      return "St22Free";
  }
  return std::to_string(info.param);
}

INSTANTIATE_TEST_SUITE_P(Calls, St20RxSessionLockOwnStatsTest,
                         ::testing::Values(UT20_CB_STATS_GET, UT20_CB_STATS_RESET),
                         CallName);
INSTANTIATE_TEST_SUITE_P(Calls, St20RxSessionLockOwnControlTest,
                         ::testing::Values(UT20_CB_UPDATE_SRC, UT20_CB_FREE,
                                           UT20_CB_ST22_UPDATE_SRC, UT20_CB_ST22_FREE),
                         CallName);
INSTANTIATE_TEST_SUITE_P(Calls, St20RxSessionLockPeerStatsTest,
                         ::testing::Values(UT20_CB_STATS_GET, UT20_CB_STATS_RESET),
                         CallName);
INSTANTIATE_TEST_SUITE_P(Calls, St20RxSessionLockPeerControlTest,
                         ::testing::Values(UT20_CB_UPDATE_SRC, UT20_CB_FREE,
                                           UT20_CB_ST22_UPDATE_SRC, UT20_CB_ST22_FREE),
                         CallName);
INSTANTIATE_TEST_SUITE_P(Calls, St20RxSessionLockOtherThreadTest,
                         ::testing::Values(UT20_CB_STATS_GET, UT20_CB_FREE), CallName);
INSTANTIATE_TEST_SUITE_P(Calls, St20RxSessionLockMigrateTest,
                         ::testing::Values(UT20_CB_STATS_GET, UT20_CB_STATS_RESET),
                         CallName);

}  // namespace
