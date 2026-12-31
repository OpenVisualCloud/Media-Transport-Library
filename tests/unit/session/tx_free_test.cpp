/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20_tx_free(), st22_tx_free(), st30_tx_free() and st40_tx_free() send the pkts of the
 * frames that the session took before they take it from its scheduler.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*TxFree*'
 */

#include <gtest/gtest.h>
#include <mtl_api.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <tuple>

#include "session/tx_free_harness.h"

namespace {

constexpr int kSentAfterMs = 30;
constexpr uint64_t kShortMs = 300;

std::string MediumName(enum ut_tx_medium medium) {
  const char* const names[] = {"St20", "St22", "St30", "St40"};
  return names[medium];
}

ut_tx_free_case Case(ut_tx_medium medium, ut_tx_left left, int sent_after_ms = 0) {
  ut_tx_free_case c = {};
  c.medium = medium;
  c.left = left;
  c.sent_after_ms = sent_after_ms;
  return c;
}

ut_tx_free_result Free(const ut_tx_free_case& c) {
  ut_tx_free_result r = {};
  EXPECT_EQ(0, ut_tx_free_with_pkts_left(&c, &r));
  EXPECT_EQ(0, r.ret);
  return r;
}

class TxFreeTest : public ::testing::TestWithParam<std::tuple<ut_tx_medium, ut_tx_left>> {
};

TEST_P(TxFreeTest, SendsThePktsLeft) {
  const auto [medium, left] = GetParam();
  const ut_tx_free_result r = Free(Case(medium, left, kSentAfterMs));

  EXPECT_TRUE(r.sent);
  EXPECT_EQ(0, r.app_calls) << "the free lets no new frame start";
}

std::string CaseName(const ::testing::TestParamInfo<TxFreeTest::ParamType>& info) {
  const char* const left[] = {"None",   "Build", "Inflight", "Ring", "Paced",
                              "Paced2", "Rtp",   "RtpNone",  "Slice"};
  return MediumName(std::get<0>(info.param)) + left[std::get<1>(info.param)];
}

INSTANTIATE_TEST_SUITE_P(
    , TxFreeTest,
    ::testing::Combine(::testing::Values(UT_TX_ST20, UT_TX_ST22, UT_TX_ST30, UT_TX_ST40),
                       ::testing::Values(UT_TX_LEFT_BUILD, UT_TX_LEFT_INFLIGHT,
                                         UT_TX_LEFT_RTP)),
    CaseName);
INSTANTIATE_TEST_SUITE_P(
    Rings, TxFreeTest,
    ::testing::Combine(::testing::Values(UT_TX_ST20, UT_TX_ST22, UT_TX_ST30),
                       ::testing::Values(UT_TX_LEFT_RING, UT_TX_LEFT_PACED)),
    CaseName);
INSTANTIATE_TEST_SUITE_P(Video, TxFreeTest,
                         ::testing::Combine(::testing::Values(UT_TX_ST20),
                                            ::testing::Values(UT_TX_LEFT_PACED2,
                                                              UT_TX_LEFT_SLICE)),
                         CaseName);

class TxFreeMediumTest : public ::testing::TestWithParam<ut_tx_medium> {};

TEST_P(TxFreeMediumTest, IsShortWithNothingLeft) {
  EXPECT_LT(Free(Case(GetParam(), UT_TX_LEFT_NONE)).free_ms, kShortMs);
}

TEST_P(TxFreeMediumTest, DoesNotWaitWhenMtlIsNotStarted) {
  ut_tx_free_case c = Case(GetParam(), UT_TX_LEFT_BUILD);
  c.not_started = true;
  EXPECT_LT(Free(c).free_ms, kShortMs);
}

TEST_P(TxFreeMediumTest, EndsWhenMtlStops) {
  ut_tx_free_case c = Case(GetParam(), UT_TX_LEFT_BUILD);
  c.stop_after_ms = kSentAfterMs;
  EXPECT_LT(Free(c).free_ms, kShortMs);
}

TEST_P(TxFreeMediumTest, EndsWhenThePortTakesNoPkt) {
  const ut_tx_free_result r = Free(Case(GetParam(), UT_TX_LEFT_INFLIGHT));
  EXPECT_GE(r.free_ms, 1000U) << "a frame may start 1 s ahead";
  EXPECT_LT(r.free_ms, 2000U);
}

TEST_P(TxFreeMediumTest, EndsWhenMtlIsAborted) {
  ut_tx_free_case c = Case(GetParam(), UT_TX_LEFT_BUILD);
  c.stop_after_ms = kSentAfterMs;
  c.aborts = true;
  EXPECT_LT(Free(c).free_ms, kShortMs);
}

TEST_P(TxFreeMediumTest, SendsEverythingAfterASessionWithADeadLeg) {
  const ut_tx_free_case c = Case(GetParam(), UT_TX_LEFT_BUILD, 500);
  ut_tx_free_result r = {};

  EXPECT_EQ(0, ut_tx_free_after_a_dead_leg(&c, &r));
  EXPECT_EQ(0, r.ret);
  EXPECT_TRUE(r.sent) << "the port of this session works";
}

TEST_P(TxFreeMediumTest, ThePipelineIsIdleWhenThePortHasAllPkts) {
  for (const auto left :
       {UT_TX_LEFT_NONE, UT_TX_LEFT_BUILD, UT_TX_LEFT_INFLIGHT, UT_TX_LEFT_RING}) {
    if (left == UT_TX_LEFT_RING && GetParam() == UT_TX_ST40) continue;
    ut_tx_free_case c = Case(GetParam(), left);
    c.pipeline = true;
    c.drops_all = true;
    EXPECT_EQ(left == UT_TX_LEFT_NONE, Free(c).idle) << left;
  }
}

TEST_P(TxFreeMediumTest, WaitsForTheEndOfALongFrame) {
  ut_tx_free_case c = Case(GetParam(), UT_TX_LEFT_BUILD, 1300);
  c.frame_ms = 500;
  EXPECT_TRUE(Free(c).sent);
}

TEST_P(TxFreeMediumTest, RefusesThePktsOfAnRtpAppThatGoesOn) {
  const ut_tx_free_result r = Free(Case(GetParam(), UT_TX_LEFT_RTP, kSentAfterMs));
  EXPECT_EQ(-EIO, r.put_ret);
  EXPECT_LT(r.free_ms, kShortMs);
}

INSTANTIATE_TEST_SUITE_P(, TxFreeMediumTest,
                         ::testing::Values(UT_TX_ST20, UT_TX_ST22, UT_TX_ST30,
                                           UT_TX_ST40),
                         [](const auto& info) { return MediumName(info.param); });

/* what the library logs while it is alive */
class TxFreeLog {
 public:
  TxFreeLog() {
    text_.clear();
    mtl_set_log_printer(Keep);
  }
  ~TxFreeLog() {
    mtl_set_log_printer(nullptr);
  }
  const std::string& text() const {
    return text_;
  }

 private:
  static void Keep(enum mtl_log_level level, const char* format, ...) {
    char line[256];
    va_list args;

    (void)level;
    va_start(args, format);
    (void)vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    text_ += line;
  }

  static std::string text_;
};

std::string TxFreeLog::text_;

/* the frames of a pipeline session that its transport did not take when the free starts
 */
class TxFreeWaitingTest : public ::testing::TestWithParam<ut_tx_medium> {
 protected:
  void SetUp() override {
    c_ = Case(GetParam(), UT_TX_LEFT_NONE);
    c_.pipeline = true;
    c_.waiting = 8;
  }

  ut_tx_free_case c_ = {};
};

TEST_P(TxFreeWaitingTest, HaveOneLimitOnADeadPort) {
  c_.left = UT_TX_LEFT_INFLIGHT;
  const ut_tx_free_result r = Free(c_);
  EXPECT_GE(r.free_ms, 1000U) << "a frame may start 1 s ahead";
  EXPECT_LT(r.free_ms, 1500U) << "one limit for the frames and for the last pkts";
}

TEST_P(TxFreeWaitingTest, AreAllTakenWhenThatIsLongerThanTheLimit) {
  c_.taken_each_ms = 300;
  const ut_tx_free_result r = Free(c_);
  EXPECT_EQ(0, r.not_taken);
  EXPECT_LT(r.free_ms, 3000U) << "it ends with the last one";
}

TEST_P(TxFreeWaitingTest, MayBeAFrameTimeAndASecondApart) {
  c_.waiting = 2;
  c_.frame_ms = 500;
  c_.taken_each_ms = 1300;
  EXPECT_EQ(0, Free(c_).not_taken);
}

TEST_P(TxFreeWaitingTest, GiveTheLastOneAWholeLimitToBeSent) {
  c_.left = UT_TX_LEFT_INFLIGHT;
  c_.waiting = 1;
  c_.taken_each_ms = 900;
  c_.sent_after_ms = 1700;
  const ut_tx_free_result r = Free(c_);
  EXPECT_EQ(0, r.not_taken);
  EXPECT_TRUE(r.sent);
}

TEST_P(TxFreeWaitingTest, AreDroppedAtAnAbort) {
  c_.left = UT_TX_LEFT_INFLIGHT;
  c_.stop_after_ms = kSentAfterMs;
  c_.aborts = true;
  TxFreeLog log;
  EXPECT_LT(Free(c_).free_ms, kShortMs);
  EXPECT_NE(log.text().find("8 frames are dropped"), std::string::npos) << log.text();
  EXPECT_EQ(log.text().find("timeout"), std::string::npos) << log.text();
}

/* the last pkts of the frame that is leaving still have a moment */
TEST_P(TxFreeWaitingTest, AreDroppedAtOnceWhenTheCallerWantsIt) {
  c_.left = UT_TX_LEFT_INFLIGHT;
  c_.drops_all = true;
  c_.sent_after_ms = kSentAfterMs;
  TxFreeLog log;
  const ut_tx_free_result r = Free(c_);
  EXPECT_LT(r.free_ms, kShortMs);
  EXPECT_TRUE(r.sent);
  EXPECT_EQ(8, r.dropped);
  EXPECT_NE(log.text().find("8 frames are dropped"), std::string::npos) << log.text();
  EXPECT_EQ(log.text().find("timeout"), std::string::npos) << log.text();
}

TEST_P(TxFreeWaitingTest, AreDroppedAtOnceOnADeadPortWhenTheCallerWantsIt) {
  c_.left = UT_TX_LEFT_INFLIGHT;
  c_.drops_all = true;
  TxFreeLog log;
  EXPECT_LT(Free(c_).free_ms, kShortMs);
  EXPECT_EQ(log.text().find("timeout"), std::string::npos) << log.text();
}

TEST_P(TxFreeWaitingTest, KeepThePipelineBusy) {
  c_.drops_all = true;
  EXPECT_FALSE(Free(c_).idle);
}

INSTANTIATE_TEST_SUITE_P(, TxFreeWaitingTest,
                         ::testing::Values(UT_TX_ST20, UT_TX_ST22, UT_TX_ST30,
                                           UT_TX_ST40),
                         [](const auto& info) { return MediumName(info.param); });

/* who may use the handle of a session or pipeline session while it is freed */
class TxFreeHandleTest : public ::testing::TestWithParam<std::tuple<ut_tx_medium, bool>> {
 protected:
  void SetUp() override {
    c_ = Case(std::get<0>(GetParam()), UT_TX_LEFT_INFLIGHT, kSentAfterMs);
    c_.pipeline = std::get<1>(GetParam());
  }

  ut_tx_free_case c_ = {};
};

TEST_P(TxFreeHandleTest, ACallbackUsesItUntilTheSessionIsGone) {
  c_.app_calls_back = true;
  const ut_tx_free_result r = Free(c_);
  EXPECT_GT(r.callbacks, 10);
  EXPECT_EQ(0, r.bad_reads) << "of " << r.callbacks;
}

TEST_P(TxFreeHandleTest, AThreadOfTheAppThatPollsIsRefusedAtOnce) {
  c_.app_polls = true;
  for (int i = 0; i < 20; i++) {
    const ut_tx_free_result r = Free(c_);
    ASSERT_TRUE(r.poll_refused) << "it polls until the memory is gone, free " << i;
    ASSERT_EQ(0, r.bad_reads);
  }
}

/* with a shared queue a callback can run on another scheduler, without the lock */
TEST_P(TxFreeHandleTest, TheFramesStayUntilTheLastCallReturns) {
  c_.call_runs = true;
  const ut_tx_free_result r = Free(c_);
  EXPECT_TRUE(r.frames_kept);
  EXPECT_EQ(0, r.bad_reads);
}

/* a video pkt that the detach gives back calls notify_frame_done */
TEST_P(TxFreeHandleTest, ACallbackOfTheDetachUsesIt) {
  if (c_.medium == UT_TX_ST30 || c_.medium == UT_TX_ST40)
    GTEST_SKIP() << "only a video pkt has a callback";
  c_.app_calls_back = true;
  for (const auto left : {UT_TX_LEFT_INFLIGHT, UT_TX_LEFT_RING}) {
    c_.left = left;
    const ut_tx_free_result r = Free(c_);
    EXPECT_EQ(1, r.frames_done) << left;
    EXPECT_EQ(0, r.bad_reads) << left;
  }
}

/* there the tasklet holds the lock that the free takes, and cannot send the last pkts */
TEST_P(TxFreeHandleTest, IsRefusedInACallbackAndWorksAfterIt) {
  c_.own_thread = true;
  const ut_tx_free_result r = Free(c_);
  EXPECT_EQ(-EBUSY, r.own_thread_ret);
  EXPECT_TRUE(r.sent);
}

/* with a shared queue any thread that sends may free the last pkt of the session */
TEST_P(TxFreeHandleTest, ACallbackOnAForeignThreadUsesIt) {
  if (c_.medium == UT_TX_ST30 || c_.medium == UT_TX_ST40)
    GTEST_SKIP() << "only a video pkt has a callback";
  c_.foreign_thread = true;
  const ut_tx_free_result r = Free(c_);
  EXPECT_EQ(1, r.frames_done);
  EXPECT_EQ(0, r.bad_reads);
}

INSTANTIATE_TEST_SUITE_P(, TxFreeHandleTest,
                         ::testing::Combine(::testing::Values(UT_TX_ST20, UT_TX_ST22,
                                                              UT_TX_ST30, UT_TX_ST40),
                                            ::testing::Bool()),
                         [](const auto& info) {
                           return MediumName(std::get<0>(info.param)) +
                                  (std::get<1>(info.param) ? "p" : "");
                         });

TEST(TxFreeVideoTest, DoesNotWaitForLinesThatTheAppNeverGives) {
  ut_tx_free_case c = Case(UT_TX_ST20, UT_TX_LEFT_SLICE, kSentAfterMs);
  c.lines_never_come = true;
  EXPECT_LT(Free(c).free_ms, kShortMs);
}

TEST(TxFreeVideoTest, FollowsASessionThatMovesToAnotherScheduler) {
  for (const auto medium : {UT_TX_ST20, UT_TX_ST22}) {
    ut_tx_free_case c = Case(medium, UT_TX_LEFT_INFLIGHT, kSentAfterMs);
    c.migrates = true;
    const ut_tx_free_result r = Free(c);
    EXPECT_TRUE(r.sent) << MediumName(medium);
    EXPECT_EQ(0, r.app_calls) << MediumName(medium);
    EXPECT_LT(r.free_ms, kShortMs) << MediumName(medium);
  }
}

TEST(TxFreeVideoTest, DoesNotWaitForAnRtpAppThatGivesNoPkt) {
  EXPECT_LT(Free(Case(UT_TX_ST20, UT_TX_LEFT_RTP_NONE)).free_ms, kShortMs);
}

TEST(TxFreeDeadTest, DoesNotWaitForASessionThatLostItsQueue) {
  for (const auto medium : {UT_TX_ST20, UT_TX_ST22, UT_TX_ST30}) {
    ut_tx_free_case c = Case(medium, UT_TX_LEFT_BUILD);
    c.dead = true;
    EXPECT_LT(Free(c).free_ms, kShortMs) << MediumName(medium);
  }
}

class TxFreeSharedTest : public ::testing::TestWithParam<ut_tx_medium> {
 protected:
  void SetUp() override {
    c_.medium = GetParam();
    c_.nb_tx_desc = 8;
  }

  ut_tx_free_shared_result FreeShared() {
    ut_tx_free_shared_result r = {};
    EXPECT_EQ(0, ut_tx_free_shared(&c_, &r));
    return r;
  }

  ut_tx_free_shared_case c_ = {};
};

TEST_P(TxFreeSharedTest, AKernelPortGetsNoPad) {
  c_.kernel = true;
  const ut_tx_free_shared_result r = FreeShared();
  EXPECT_EQ(1, r.ring_pkts) << "a kernel socket cannot send a pad";
  EXPECT_TRUE(r.pool_freed);
}

TEST_P(TxFreeSharedTest, ANicGetsPadsAndGivesTheLastPktBack) {
  const ut_tx_free_shared_result r = FreeShared();
  EXPECT_EQ(1 + c_.nb_tx_desc, r.ring_pkts);
  EXPECT_TRUE(r.pool_freed);
}

TEST_P(TxFreeSharedTest, TheFlushHasTimeAfterTheDrainTimedOut) {
  c_.refused = true;
  const ut_tx_free_shared_result r = FreeShared();
  EXPECT_GE(r.free_ms, 1000);
  EXPECT_TRUE(r.pool_freed) << "the port still has a pkt of the session";
}

TEST_P(TxFreeSharedTest, TheFlushAddsLittleTimeOnADeadPort) {
  c_.kernel = c_.refused = c_.no_transmitter = true;
  const ut_tx_free_shared_result r = FreeShared();
  EXPECT_GE(r.free_ms, 1000);
  EXPECT_LT(r.free_ms, 1500);
}

TEST_P(TxFreeSharedTest, EndsWhenTheRingHasNoRoomForThePads) {
  c_.no_transmitter = true;
  c_.nb_tx_desc = 128;
  EXPECT_LT(FreeShared().free_ms, 1500);
}

INSTANTIATE_TEST_SUITE_P(, TxFreeSharedTest, ::testing::Values(UT_TX_ST30, UT_TX_ST40),
                         [](const auto& info) { return MediumName(info.param); });

}  // namespace
