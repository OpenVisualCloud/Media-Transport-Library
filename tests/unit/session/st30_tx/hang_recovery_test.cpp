/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The recovery of the audio manager's shared queue after a hang: each session gets a new
 * pool, and the old one goes away only if no pkt of it is held in software. When no new
 * queue comes, the session keeps the old one and goes on once it takes pkts again.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St30TxHangRecovery*'
 */

#include <gtest/gtest.h>
#include <rte_mempool.h>

#include <cerrno>

#include "common/ut_tx_ring.h"
#include "session/st30_tx_harness.h"

namespace {

class St30TxHangRecoveryQueueTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
    ctx_ = ut_txa30_create();
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ut_txa30_shared_setup(ctx_), 0);
  }
  void TearDown() override {
    ut_txa30_shared_teardown(ctx_);
    ut_txa30_destroy(ctx_);
  }
  ut_txa30_ctx* ctx_ = nullptr;
};

class St30TxHangRecoveryTest : public St30TxHangRecoveryQueueTest,
                               public ::testing::WithParamInterface<ut_txa30_holder> {};

TEST_P(St30TxHangRecoveryTest, FreesThePktHeldAndItsPool) {
  bool pool_freed = false;

  ASSERT_EQ(ut_txa30_shared_hang(ctx_, GetParam(), true, &pool_freed), 0);
  EXPECT_TRUE(pool_freed);
}

INSTANTIATE_TEST_SUITE_P(Holders, St30TxHangRecoveryTest,
                         ::testing::Values(UT_TXA30_HELD_BY_TRS, UT_TXA30_HELD_BY_BUILDER,
                                           UT_TXA30_HELD_BY_PACING),
                         [](const ::testing::TestParamInfo<ut_txa30_holder>& info) {
                           switch (info.param) {
                             case UT_TXA30_HELD_BY_TRS:
                               return "Transmitter";
                             case UT_TXA30_HELD_BY_BUILDER:
                               return "Builder";
                             default:
                               return "Pacing";
                           }
                         });

/* the running sessions put to the ring, so the attach leaves it and asks for a queue */
TEST_F(St30TxHangRecoveryQueueTest, AnAttachAfterAFailedNewQueueKeepsTheRing) {
  bool pool_freed = false, kept = false;
  ASSERT_EQ(ut_txa30_shared_hang(ctx_, UT_TXA30_HELD_BY_TRS, false, &pool_freed), 0);

  EXPECT_EQ(ut_txa30_shared_attach(ctx_, &kept), 0);
  EXPECT_TRUE(kept);
}

constexpr int kP = 0;
constexpr int kR = 1;
constexpr uint64_t kStepNs = 1000;
constexpr uint64_t kHangNs = 1000000000;
constexpr uint64_t kFrameNs = 10000000;
constexpr uint64_t kUpNs = 50000000;
/* past the hang time, and the 64 pkts the ring takes first */
constexpr uint64_t kLostNs = kHangNs + 200000000;
constexpr uint64_t kAfterNs = 300000000;

/* A TX queue hangs with its link up, and a new one comes or not. The app hears of it
 * once, and never waits for ever. */
class St30TxQueueLostTest : public ::testing::TestWithParam<ut_txa30_pipe_pacing> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
    ctx_ = ut_txa30_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    EXPECT_EQ(ut_txa30_pipe_teardown(ctx_), 0);
    ut_txa30_destroy(ctx_);
  }
  void Start(int num_port, int frame_pkts = 10) {
    ut_txa30_pipe_case c = {};
    c.frame_pkts = frame_pkts;
    c.ptime = ST30_PTIME_1MS;
    c.pacing = GetParam();
    c.num_port = num_port;
    c.own_queue[kP] = own_p_;
    c.ring_mode = UT_TXR_FREE_ON_CLEANUP;
    c.free_thresh = 32;
    for (int i = 0; i < num_port; i++) c.nb_tx_desc[i] = 64;
    ASSERT_EQ(ut_txa30_pipe_setup(ctx_, &c), 0);
    ut_txa30_set_hang_ns(ctx_, kHangNs);
    Run(kUpNs);
  }
  /* what the app hears over ns */
  void Run(uint64_t ns) {
    ut_txa30_pipe_run(ctx_, ns, kStepNs);
    ut_txa30_pipe_get_told(ctx_, &complete_, &dropped_);
    ut_txa30_take_events(ctx_, &recovery_, &fatal_);
  }
  /* the frames leave on leg at their rate, each told as sent */
  void ExpectSending(int leg) {
    ut_txa30_pipe_mark(ctx_);
    Run(kAfterNs);
    EXPECT_NEAR(complete_, kAfterNs / kFrameNs, 1);
    EXPECT_EQ(dropped_, 0);
    EXPECT_GE(ut_txa30_pipe_accepted(ctx_, leg), kAfterNs / 1000000 - 1);
  }
  bool own_p_ = false;
  ut_txa30_ctx* ctx_ = nullptr;
  int complete_ = 0, dropped_ = 0, recovery_ = 0, fatal_ = 0;
};

/* No free queue: the app is told once, and each frame comes back as dropped at its time.
 * When the queue takes pkts again, as after a long pause of the switch, the session goes
 * on by itself and says so. */
TEST_P(St30TxQueueLostTest, AStallWithNoFreeQueueEndsByItself) {
  Start(1);
  ut_txa30_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 1);
  EXPECT_EQ(recovery_, 0);
  Run(3 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0) << "told again";
  EXPECT_NEAR(dropped_, 3 * kHangNs / kFrameNs, 2);
  EXPECT_EQ(complete_, 0);

  ut_txa30_pipe_end_stall(ctx_, kP);
  Run(2 * kFrameNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
  ExpectSending(kP);
  EXPECT_EQ(ut_txa30_pipe_queues_lost(ctx_), 0);
}

/* the next hang is told again */
TEST_P(St30TxQueueLostTest, ASecondStallIsToldToo) {
  Start(1);
  for (int i = 0; i < 2; i++) {
    ut_txa30_pipe_lose_queue(ctx_, kP, false);
    Run(kLostNs);
    EXPECT_EQ(fatal_, 1);
    ut_txa30_pipe_end_stall(ctx_, kP);
    Run(kAfterNs);
    EXPECT_EQ(recovery_, 1);
  }
}

/* one refusal after more than the hang time with no frame, or with no link */
TEST_P(St30TxQueueLostTest, OneRefusalAfterAnIdleTimeIsNoHang) {
  Start(1);
  ut_txa30_pipe_stop_frames(ctx_, true);
  Run(kHangNs + kAfterNs);
  ut_txa30_pipe_stop_frames(ctx_, false);
  ut_txa30_pipe_refuse(ctx_, 1);
  Run(kAfterNs);
  EXPECT_EQ(fatal_ + recovery_, 0);
  EXPECT_EQ(dropped_, 0);

  ut_txa30_pipe_set_flag(ctx_, kP, false);
  Run(3 * kHangNs);
  ut_txa30_pipe_set_flag(ctx_, kP, true);
  ut_txa30_pipe_refuse(ctx_, 1);
  Run(kAfterNs);
  EXPECT_EQ(fatal_ + recovery_, 0);
  EXPECT_EQ(ut_txa30_pipe_queues_lost(ctx_), 0);
  ExpectSending(kP);
}

/* the port stands: a swap of each new queue would use up the queues of the port */
TEST_P(St30TxQueueLostTest, ANewQueueThatHangsTooIsKept) {
  Start(1);
  const int queues = GetParam() == UT_TXA30_PIPE_RL ? 2 : 1;
  ut_txa30_pipe_lose_queue(ctx_, kP, true);
  ut_txa30_pipe_set_free_queues(ctx_, 8, true);
  Run(5 * kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 1);
  EXPECT_EQ(ut_txa30_pipe_queues_lost(ctx_), queues);
  ut_txa30_pipe_end_stall(ctx_, kP);
  Run(2 * kFrameNs);
  EXPECT_EQ(recovery_, 1);
  ExpectSending(kP);
}

/* a new queue that worked is swapped too when it hangs */
TEST_P(St30TxQueueLostTest, ALaterHangGetsANewQueueAgain) {
  Start(1);
  for (int i = 0; i < 2; i++) {
    ut_txa30_pipe_lose_queue(ctx_, kP, true);
    Run(kLostNs);
    EXPECT_EQ(recovery_, 1);
    EXPECT_EQ(fatal_, 0);
    ExpectSending(kP);
  }
}

TEST_P(St30TxQueueLostTest, WithoutTheFlagNoCallbackIsRead) {
  Start(1);
  ut_txa30_pipe_clear_event_flag(ctx_);
  ut_txa30_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 0);
  EXPECT_GT(dropped_, 0);
}

/* A kernel port whose send fails, as with a firewall rule: a new session would not help,
 * so the app hears of no fatal error, which ends the FFmpeg and GStreamer sinks. */
TEST_P(St30TxQueueLostTest, AKernelPortThatRefusesIsNotFatal) {
  if (GetParam() == UT_TXA30_PIPE_RL) GTEST_SKIP() << "no RL on a socket";
  Start(1);
  ut_txa30_pipe_set_kernel(ctx_);
  ut_txa30_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 0);
  EXPECT_EQ(recovery_, 1);
  Run(3 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0) << "told again";
  EXPECT_NEAR(dropped_, 3 * kHangNs / kFrameNs, 2);
  EXPECT_EQ(complete_, 0);

  ut_txa30_pipe_end_stall(ctx_, kP);
  Run(2 * kFrameNs);
  EXPECT_EQ(fatal_, 0);
  ExpectSending(kP);
}

TEST_P(St30TxQueueLostTest, TwoKernelPortsThatRefuseAreNotFatal) {
  if (GetParam() == UT_TXA30_PIPE_RL) GTEST_SKIP() << "no RL on a socket";
  Start(2);
  ut_txa30_pipe_set_kernel(ctx_);
  ut_txa30_pipe_lose_queue(ctx_, kP, false);
  ut_txa30_pipe_lose_queue(ctx_, kR, false);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 0);
  EXPECT_EQ(recovery_, 2);
  Run(3 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0) << "told again";
  EXPECT_NEAR(dropped_, 3 * kHangNs / kFrameNs, 2);
  EXPECT_EQ(complete_, 0);

  ut_txa30_pipe_end_stall(ctx_, kP);
  ut_txa30_pipe_end_stall(ctx_, kR);
  Run(2 * kFrameNs);
  EXPECT_EQ(fatal_, 0);
  ExpectSending(kP);
  ExpectSending(kR);
}

/* a new socket to the same port helps nothing: it would only take one more hang time,
 * with its frames told as sent, and one more event */
TEST_P(St30TxQueueLostTest, AKernelPortThatRefusesKeepsItsSocket) {
  if (GetParam() == UT_TXA30_PIPE_RL) GTEST_SKIP() << "no RL on a socket";
  Start(1);
  ut_txa30_pipe_set_kernel(ctx_);
  ut_txa30_pipe_lose_queue(ctx_, kP, true);
  ut_txa30_pipe_set_free_queues(ctx_, 4, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  Run(3 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0);
  EXPECT_EQ(complete_, 0);
  EXPECT_EQ(ut_txa30_pipe_queues_lost(ctx_), 0);
}

/* An interface made again has a new index, and a socket is bound to the old one. */
TEST_P(St30TxQueueLostTest, AKernelPortGetsANewSocketAfterALinkUp) {
  if (GetParam() == UT_TXA30_PIPE_RL) GTEST_SKIP() << "no RL on a socket";
  Start(1);
  ut_txa30_pipe_set_kernel(ctx_);
  ut_txa30_pipe_lose_queue(ctx_, kP, true);
  Run(kHangNs / 2); /* fills the ring, which then refuses as a socket does */
  ut_txa30_pipe_set_flag(ctx_, kP, false);
  Run(kAfterNs);
  ut_txa30_pipe_set_flag(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
  EXPECT_EQ(ut_txa30_pipe_queues_lost(ctx_), 1);
  ExpectSending(kP);
}

/* the old socket took a pkt after the link up, so it is good */
TEST_P(St30TxQueueLostTest, AKernelSocketThatOutlivesALinkUpIsKept) {
  if (GetParam() == UT_TXA30_PIPE_RL) GTEST_SKIP() << "no RL on a socket";
  Start(1);
  ut_txa30_pipe_set_kernel(ctx_);
  ut_txa30_pipe_set_flag(ctx_, kP, false);
  Run(kAfterNs);
  ut_txa30_pipe_set_flag(ctx_, kP, true);
  Run(kAfterNs);
  ut_txa30_pipe_lose_queue(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(ut_txa30_pipe_queues_lost(ctx_), 0);
}

/* a kernel socket port of its own beside a NIC port on the manager's queue */
TEST_P(St30TxQueueLostTest, EachPortOfTwoKindsHangsAndComesBackAlone) {
  if (GetParam() != UT_TXA30_PIPE_TSC_SHARED) GTEST_SKIP() << "no shared queue";
  own_p_ = true;
  Start(2);
  ExpectSending(kP);
  ExpectSending(kR);
  for (int leg : {kP, kR}) {
    SCOPED_TRACE(leg);
    ut_txa30_pipe_lose_queue(ctx_, leg, false);
    Run(kLostNs);
    EXPECT_EQ(recovery_, 1);
    EXPECT_EQ(fatal_, 0);
    ExpectSending(leg == kP ? kR : kP);
    ut_txa30_pipe_end_stall(ctx_, leg);
    Run(2 * kFrameNs);
    ExpectSending(leg);
  }
}

/* what the kernel refuses for good, as with a firewall rule, never holds up a leg */
TEST_P(St30TxQueueLostTest, TheOtherLegDoesNotNoticeARefusedOne) {
  if (GetParam() == UT_TXA30_PIPE_RL) GTEST_SKIP() << "no RL on a socket";
  Start(2);
  ut_txa30_pipe_set_kernel(ctx_);
  ut_txa30_pipe_refuse_leg(ctx_, kP, EPERM);
  ExpectSending(kR);
  EXPECT_EQ(recovery_, 1);
  Run(2 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0);

  ut_txa30_pipe_refuse_leg(ctx_, kP, 0);
  Run(2 * kFrameNs);
  ExpectSending(kP);
  EXPECT_EQ(fatal_ + recovery_, 0);
}

TEST_P(St30TxQueueLostTest, ARefusedFrameIsToldAsDroppedFromTheStart) {
  if (GetParam() == UT_TXA30_PIPE_RL) GTEST_SKIP() << "no RL on a socket";
  Start(1);
  ut_txa30_pipe_set_kernel(ctx_);
  ut_txa30_pipe_refuse_leg(ctx_, kP, EPERM);
  Run(20 * kFrameNs);
  EXPECT_LE(complete_, 2);
  EXPECT_NEAR(dropped_, 20, 2);
}

/* Pkts are built ahead of their time, so the frame in build is not the one that lost a
 * pkt, unless it is longer than what waits. */
TEST_P(St30TxQueueLostTest, AFrameThatLostNoPktIsNotToldAsDropped) {
  if (GetParam() != UT_TXA30_PIPE_TSC_DEDICATED) GTEST_SKIP() << "a socket is not shared";
  for (int pkts : {1, 10, 40}) {
    SCOPED_TRACE(pkts);
    if (pkts != 1) {
      TearDown();
      SetUp();
    }
    Start(1, pkts);
    ut_txa30_pipe_set_kernel(ctx_);
    ut_txa30_pipe_refuse_every(ctx_, 121);
    Run(2 * kHangNs);
    int lost = 0;
    EXPECT_EQ(ut_txa30_pipe_wrong_drops(ctx_, &lost), 0);
    EXPECT_GT(lost, pkts == 1 ? 1 : 8);
    if (pkts == 40) {
      EXPECT_GT(dropped_, lost / 2);
    }
  }
}

/* no pkt is tried then, so no burst tells of it */
TEST_P(St30TxQueueLostTest, AKernelPortWithNoLinkDropsItsFrames) {
  if (GetParam() != UT_TXA30_PIPE_TSC_DEDICATED) GTEST_SKIP() << "a socket is not shared";
  Start(1);
  ut_txa30_pipe_set_kernel(ctx_);
  ut_txa30_pipe_set_flag(ctx_, kP, false);
  Run(5 * kFrameNs);
  Run(20 * kFrameNs);
  EXPECT_EQ(complete_, 0);
  EXPECT_NEAR(dropped_, 20, 1);
  /* and one that refused before */
  ut_txa30_pipe_set_flag(ctx_, kP, true);
  ut_txa30_pipe_refuse_leg(ctx_, kP, EPERM);
  Run(5 * kFrameNs);
  ut_txa30_pipe_set_flag(ctx_, kP, false);
  Run(20 * kFrameNs);
  EXPECT_EQ(complete_, 0);
}

/* a rule that refuses now and then is told once a second, and a lasting one after it too
 */
TEST_P(St30TxQueueLostTest, RefusalsNowAndThenAreToldOnceASecond) {
  if (GetParam() == UT_TXA30_PIPE_RL) GTEST_SKIP() << "no RL on a socket";
  Start(1);
  ut_txa30_pipe_set_kernel(ctx_);
  int told = 0;
  for (int i = 0; i < 20; i++) {
    ut_txa30_pipe_refuse_leg(ctx_, kP, i % 2 ? 0 : EPERM);
    Run(2 * kFrameNs);
    told += recovery_;
  }
  EXPECT_EQ(told, 1);
  ut_txa30_pipe_refuse_leg(ctx_, kP, EPERM);
  Run(2 * kHangNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
}

/* an RTP level app that waits for notify_rtp_done must not wait for ever */
TEST_P(St30TxQueueLostTest, RecoveryTellsAnRtpAppThatItsRingIsEmpty) {
  Start(1);
  ASSERT_EQ(ut_txa30_pipe_put_rtp(ctx_, 3), 0);
  ut_txa30_pipe_lose_queue(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(ut_txa30_take_rtp_done(ctx_), 1);
}

TEST_P(St30TxQueueLostTest, NewQueueIsARecovery) {
  Start(1);
  Run(32000000); /* a ring cleanup later: the builder then stops inside a frame */
  ut_txa30_pipe_lose_queue(ctx_, kP, true);
  Run(kHangNs / 2);
  ut_txa30_pipe_mark(ctx_);
  Run(kLostNs - kHangNs / 2);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
  if (GetParam() == UT_TXA30_PIPE_RL) {
    EXPECT_GE(ut_txa30_pipe_lead_pads(ctx_, kP), 4) << "no warm-up of the new queue";
  }
  EXPECT_GE(dropped_, 1) << "the frame the recovery cut";
  ut_txa30_pipe_mark(ctx_);
  Run(kAfterNs);
  EXPECT_NEAR(complete_, kAfterNs / kFrameNs, 1);
  EXPECT_EQ(dropped_, 0);
  EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kP), kAfterNs / 1000000 - 1);
}

TEST_P(St30TxQueueLostTest, OtherLegGoesOnUntilItIsLostToo) {
  Start(2);
  ut_txa30_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
  uint64_t frames = ut_txa30_stat_frames(ctx_, kP);
  ut_txa30_pipe_mark(ctx_);
  Run(kAfterNs);
  EXPECT_NEAR(complete_, kAfterNs / kFrameNs, 1);
  EXPECT_EQ(dropped_, 0);
  EXPECT_GE(ut_txa30_pipe_accepted(ctx_, kR), kAfterNs / 1000000 - 1);
  EXPECT_EQ(ut_txa30_stat_frames(ctx_, kP), frames);

  ut_txa30_pipe_lose_queue(ctx_, kR, false);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 0);
  EXPECT_EQ(fatal_, 1);
}

TEST_P(St30TxQueueLostTest, NoNewPoolIsFatal) {
  Start(1);
  struct rte_mempool* pool = ut_txa30_pipe_block_pool(ctx_);
  ASSERT_NE(pool, nullptr);
  ut_txa30_pipe_lose_queue(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 1);
  EXPECT_EQ(recovery_, 0);
  rte_mempool_free(pool);
}

/* a queue that starts late after the link is up does not hang yet */
TEST_P(St30TxQueueLostTest, HangTimeStartsAtTheLinkUp) {
  Start(1);
  ut_txa30_pipe_lose_queue(ctx_, kP, true);
  ut_txa30_pipe_set_flag(ctx_, kP, false);
  Run(3 * kHangNs);
  ut_txa30_pipe_set_flag(ctx_, kP, true);
  Run(kHangNs / 2);
  EXPECT_EQ(recovery_, 0);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
}

INSTANTIATE_TEST_SUITE_P(Queues, St30TxQueueLostTest,
                         ::testing::Values(UT_TXA30_PIPE_TSC_SHARED,
                                           UT_TXA30_PIPE_TSC_DEDICATED, UT_TXA30_PIPE_RL),
                         [](const ::testing::TestParamInfo<ut_txa30_pipe_pacing>& info) {
                           switch (info.param) {
                             case UT_TXA30_PIPE_TSC_SHARED:
                               return "Shared";
                             case UT_TXA30_PIPE_TSC_DEDICATED:
                               return "Dedicated";
                             default:
                               return "Rl";
                           }
                         });

class St30TxQueueLostSharedTest : public St30TxQueueLostTest {};

/* the attach of another session gets a queue that is free by now for the running one too
 */
TEST_P(St30TxQueueLostSharedTest, AnAttachBringsTheSessionBack) {
  Start(1);
  ut_txa30_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  ASSERT_EQ(fatal_, 1);
  ut_txa30_pipe_set_free_queues(ctx_, 1, false);
  ASSERT_EQ(ut_txa30_pipe_attach(ctx_, kP), 0);
  Run(2 * kFrameNs);
  EXPECT_EQ(recovery_, 1);
  ExpectSending(kP);
}

/* a session created on a hung queue is told within the hang time, not at once */
TEST_P(St30TxQueueLostSharedTest, ANewSessionOnAHungQueueIsTold) {
  Start(1);
  ut_txa30_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  ASSERT_EQ(fatal_, 1);
  ut_txa30_pipe_forget_hang(ctx_);
  Run(kHangNs + kAfterNs);
  EXPECT_EQ(fatal_, 1);
}
INSTANTIATE_TEST_SUITE_P(Shared, St30TxQueueLostSharedTest,
                         ::testing::Values(UT_TXA30_PIPE_TSC_SHARED));

/* RL needs both its queues: with one free the leg keeps the old ones */
class St30TxQueueLostRlTest : public St30TxQueueLostTest {};
TEST_P(St30TxQueueLostRlTest, OneFreeQueueIsNotEnough) {
  Start(1);
  ut_txa30_pipe_lose_queue(ctx_, kP, false);
  ut_txa30_pipe_set_free_queues(ctx_, 1, false);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 1);
  EXPECT_EQ(ut_txa30_pipe_queues_lost(ctx_), 0);
  ut_txa30_pipe_end_stall(ctx_, kP);
  Run(2 * kFrameNs);
  ExpectSending(kP);
}
INSTANTIATE_TEST_SUITE_P(Rl, St30TxQueueLostRlTest, ::testing::Values(UT_TXA30_PIPE_RL));

TEST(St30TxGetMbufTest, NoPoolGivesNoMbuf) {
  ASSERT_EQ(ut_txa30_init(), 0);
  EXPECT_TRUE(ut_txa30_get_mbuf_without_pool());
}

/* the queue of another port tells this session nothing */
class St30TxOtherPortTest : public St30TxQueueLostTest {};
TEST_P(St30TxOtherPortTest, HangOfAPortNotUsedLeavesTheSessionAlone) {
  Start(1);
  EXPECT_EQ(ut_txa30_pipe_other_port_hang(ctx_), 0);
  Run(kAfterNs);
  EXPECT_EQ(recovery_ + fatal_, 0);
  EXPECT_NEAR(complete_, kAfterNs / kFrameNs, 1);
}
INSTANTIATE_TEST_SUITE_P(Shared, St30TxOtherPortTest,
                         ::testing::Values(UT_TXA30_PIPE_TSC_SHARED));

/* a session freed with a hung queue: "free it and create it again" must not get that
 * queue again while another is free */
class St30TxFreeHungQueueTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa30_init(), 0);
  }
  /* the queue the next session gets, for each kind of queue */
  void ExpectNext(ut_txa30_free_case c, bool other) {
    for (int kind = 0; kind < 3; kind++) {
      c.mgr = kind == 1;
      c.rl = kind == 2;
      ut_txa30_ctx* ctx = ut_txa30_create();
      ASSERT_NE(ctx, nullptr);
      EXPECT_EQ(ut_txa30_free_then_get(ctx, &c), other ? (kind == 2 ? 2 : 1) : 0)
          << "kind " << kind;
      ut_txa30_destroy(ctx);
    }
  }
  ut_txa30_free_case Hung() {
    ut_txa30_free_case c = {};
    c.hung = true;
    c.stuck = true;
    c.free_queues = 2;
    return c;
  }
};

TEST_F(St30TxFreeHungQueueTest, AHungQueueIsNotGivenOutAgain) {
  ExpectNext(Hung(), true);
}

/* it may come back, and there is no better one */
TEST_F(St30TxFreeHungQueueTest, TheOnlyQueueIsGivenOutAgain) {
  ut_txa30_free_case c = Hung();
  c.free_queues = 0;
  ExpectNext(c, false);
}

TEST_F(St30TxFreeHungQueueTest, AQueueThatDrainsOrDidNotHangIsGivenOutAgain) {
  ut_txa30_free_case c = Hung();
  c.stuck = false;
  ExpectNext(c, false);
  c = Hung();
  c.hung = false;
  ExpectNext(c, false);
}

/* other sessions send on it */
TEST_F(St30TxFreeHungQueueTest, ASharedTxQueueStaysInUse) {
  ut_txa30_free_case c = Hung();
  c.shared_txq = true;
  ExpectNext(c, false);
}

}  // namespace
