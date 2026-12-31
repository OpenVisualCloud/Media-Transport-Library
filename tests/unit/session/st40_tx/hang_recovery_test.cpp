/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * A TX queue of the ancillary session, the manager's or its own, hangs with its link up,
 * and a new one comes or not. The app hears of it once, and never waits for ever.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St40TxQueueLost*'
 */

#include <gtest/gtest.h>

#include <cerrno>

#include "common/ut_tx_ring.h"
#include "session/st40_tx_harness.h"

namespace {

constexpr int kP = 0;
constexpr int kR = 1;
constexpr uint64_t kStepNs = 20000;
constexpr uint64_t kFrameNs = 16683333;
constexpr uint64_t kUpNs = 200000000;
constexpr uint64_t kHangNs = 1000000000;
/* the 64 pkts the ring takes first, and the hang time */
constexpr uint64_t kLostNs = 70 * kFrameNs + kHangNs;

class St40TxQueueLostTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa_init(), 0);
    ctx_ = ut_txa_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    EXPECT_EQ(ut_txa_pipe_teardown(ctx_), 0);
    ut_txa_destroy(ctx_);
  }
  void Start(int num_port) {
    ut_txa_pipe_case c = {};
    c.num_port = num_port;
    c.own_queue[kP] = own_p_;
    c.shared = GetParam();
    c.ring_mode = UT_TXR_FREE_ON_CLEANUP;
    c.free_thresh = 32;
    for (int i = 0; i < num_port; i++) c.nb_tx_desc[i] = 64;
    ASSERT_EQ(ut_txa_pipe_setup(ctx_, &c), 0);
    Run(kUpNs);
  }
  /* what the app hears over ns */
  void Run(uint64_t ns) {
    ut_txa_pipe_run(ctx_, ns, kStepNs);
    ut_txa_pipe_get_told(ctx_, &complete_, &dropped_);
    ut_txa_take_events(ctx_, &recovery_, &fatal_);
  }
  /* the frames leave on leg at their rate, each told as sent */
  void ExpectSending(int leg) {
    ut_txa_pipe_take_accepted(ctx_, leg);
    Run(kUpNs);
    EXPECT_NEAR(complete_, kUpNs / kFrameNs, 1);
    EXPECT_EQ(dropped_, 0);
    EXPECT_NEAR(ut_txa_pipe_take_accepted(ctx_, leg), kUpNs / kFrameNs, 1);
  }
  bool own_p_ = false;
  ut_txa_ctx* ctx_ = nullptr;
  int complete_ = 0, dropped_ = 0, recovery_ = 0, fatal_ = 0;
};

/* No free queue: the app is told once, and each frame comes back as dropped at its time.
 * When the queue takes pkts again, as after a long pause of the switch, the session goes
 * on by itself and says so. */
TEST_P(St40TxQueueLostTest, AStallWithNoFreeQueueEndsByItself) {
  Start(1);
  ut_txa_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 1);
  EXPECT_EQ(recovery_, 0);
  Run(3 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0) << "told again";
  EXPECT_NEAR(dropped_, 3 * kHangNs / kFrameNs, 2);
  EXPECT_EQ(complete_, 0);

  ut_txa_pipe_end_stall(ctx_, kP);
  Run(2 * kFrameNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
  ExpectSending(kP);
  EXPECT_EQ(ut_txa_pipe_queues_lost(ctx_), 0);
}

/* one refusal after more than the hang time with no frame, or with no link */
TEST_P(St40TxQueueLostTest, OneRefusalAfterAnIdleTimeIsNoHang) {
  Start(1);
  ut_txa_pipe_stop_frames(ctx_, true);
  Run(3 * kHangNs);
  ut_txa_pipe_stop_frames(ctx_, false);
  ut_txa_pipe_refuse(ctx_, 1);
  Run(kUpNs);
  EXPECT_EQ(fatal_ + recovery_, 0);
  EXPECT_EQ(dropped_, 0);

  ut_txa_pipe_set_flag(ctx_, kP, false);
  Run(3 * kHangNs);
  ut_txa_pipe_set_flag(ctx_, kP, true);
  ut_txa_pipe_refuse(ctx_, 1);
  Run(kUpNs);
  EXPECT_EQ(fatal_ + recovery_, 0);
  EXPECT_EQ(ut_txa_pipe_queues_lost(ctx_), 0);
  ExpectSending(kP);
}

/* the port stands: a swap of each new queue would use up the queues of the port */
TEST_P(St40TxQueueLostTest, ANewQueueThatHangsTooIsKept) {
  Start(1);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  ut_txa_pipe_set_free_queues(ctx_, 5, true);
  Run(5 * kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 1);
  EXPECT_EQ(ut_txa_pipe_queues_lost(ctx_), 1);
  ut_txa_pipe_end_stall(ctx_, kP);
  Run(2 * kFrameNs);
  EXPECT_EQ(recovery_, 1);
  ExpectSending(kP);
}

/* A kernel port whose send fails, as with a firewall rule: a new session would not help,
 * so the app hears of no fatal error, which ends the FFmpeg and GStreamer sinks. */
TEST_P(St40TxQueueLostTest, AKernelPortThatRefusesIsNotFatal) {
  Start(1);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 0);
  EXPECT_EQ(recovery_, 1);
  Run(3 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0) << "told again";
  EXPECT_NEAR(dropped_, 3 * kHangNs / kFrameNs, 2);
  EXPECT_EQ(complete_, 0);

  ut_txa_pipe_end_stall(ctx_, kP);
  Run(2 * kFrameNs);
  EXPECT_EQ(fatal_, 0);
  ExpectSending(kP);
}

TEST_P(St40TxQueueLostTest, TwoKernelPortsThatRefuseAreNotFatal) {
  Start(2);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_lose_queue(ctx_, kP, false);
  ut_txa_pipe_lose_queue(ctx_, kR, false);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 0);
  EXPECT_EQ(recovery_, 2);
  Run(3 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0) << "told again";
  EXPECT_NEAR(dropped_, 3 * kHangNs / kFrameNs, 2);
  EXPECT_EQ(complete_, 0);

  ut_txa_pipe_end_stall(ctx_, kP);
  ut_txa_pipe_end_stall(ctx_, kR);
  Run(2 * kFrameNs);
  EXPECT_EQ(fatal_, 0);
  ExpectSending(kP);
  ExpectSending(kR);
}

/* a new socket to the same port helps nothing: it would only take one more hang time,
 * with its frames told as sent, and one more event */
TEST_P(St40TxQueueLostTest, AKernelPortThatRefusesKeepsItsSocket) {
  Start(1);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  ut_txa_pipe_set_free_queues(ctx_, 4, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  Run(3 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0);
  EXPECT_EQ(complete_, 0);
  EXPECT_EQ(ut_txa_pipe_queues_lost(ctx_), 0);
}

/* An interface made again has a new index, and a socket is bound to the old one. */
TEST_P(St40TxQueueLostTest, AKernelPortGetsANewSocketAfterALinkUp) {
  Start(1);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  Run(3 * kHangNs / 2); /* fills the ring, which then refuses as a socket does */
  ut_txa_pipe_set_flag(ctx_, kP, false);
  Run(10 * kFrameNs);
  ut_txa_pipe_set_flag(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
  EXPECT_EQ(ut_txa_pipe_queues_lost(ctx_), 1);
  ExpectSending(kP);
}

/* the old socket took a pkt after the link up, so it is good */
TEST_P(St40TxQueueLostTest, AKernelSocketThatOutlivesALinkUpIsKept) {
  Start(1);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_set_flag(ctx_, kP, false);
  Run(10 * kFrameNs);
  ut_txa_pipe_set_flag(ctx_, kP, true);
  Run(10 * kFrameNs);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(ut_txa_pipe_queues_lost(ctx_), 0);
}

/* a kernel socket port of its own beside a NIC port on the manager's queue */
TEST_P(St40TxQueueLostTest, EachPortOfTwoKindsHangsAndComesBackAlone) {
  if (!GetParam()) GTEST_SKIP() << "no shared queue";
  own_p_ = true;
  Start(2);
  ExpectSending(kP);
  ExpectSending(kR);
  for (int leg : {kP, kR}) {
    SCOPED_TRACE(leg);
    ut_txa_pipe_lose_queue(ctx_, leg, false);
    Run(kLostNs);
    EXPECT_EQ(recovery_, 1);
    EXPECT_EQ(fatal_, 0);
    ExpectSending(leg == kP ? kR : kP);
    ut_txa_pipe_end_stall(ctx_, leg);
    Run(2 * kFrameNs);
    ExpectSending(leg);
  }
}

/* what the kernel refuses for good, as with a firewall rule, never holds up a leg */
TEST_P(St40TxQueueLostTest, TheOtherLegDoesNotNoticeARefusedOne) {
  Start(2);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_refuse_leg(ctx_, kP, EPERM);
  ExpectSending(kR);
  EXPECT_EQ(recovery_, 1);
  Run(2 * kHangNs);
  EXPECT_EQ(fatal_ + recovery_, 0);

  ut_txa_pipe_refuse_leg(ctx_, kP, 0);
  Run(2 * kFrameNs);
  ExpectSending(kP);
  EXPECT_EQ(fatal_ + recovery_, 0);
}

TEST_P(St40TxQueueLostTest, ARefusedFrameIsToldAsDroppedFromTheStart) {
  Start(1);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_refuse_leg(ctx_, kP, EPERM);
  Run(20 * kFrameNs);
  EXPECT_LE(complete_, 2);
  EXPECT_NEAR(dropped_, 20, 2);
}

/* the frame after a refused one was built while the leg is hung, but it leaves */
TEST_P(St40TxQueueLostTest, OnlyTheRefusedFrameIsToldAsDropped) {
  if (GetParam()) GTEST_SKIP() << "a socket is not shared";
  Start(1);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_refuse_every(ctx_, 5);
  Run(100 * kFrameNs);
  int lost = 0;
  EXPECT_EQ(ut_txa_pipe_wrong_drops(ctx_, &lost), 0);
  EXPECT_NEAR(lost, 20, 1);
  EXPECT_EQ(dropped_, lost);
}

/* no pkt is tried then, so no burst tells of it */
TEST_P(St40TxQueueLostTest, AKernelPortWithNoLinkDropsItsFrames) {
  if (GetParam()) GTEST_SKIP() << "a socket is not shared";
  Start(1);
  ut_txa_pipe_set_kernel(ctx_);
  ut_txa_pipe_set_flag(ctx_, kP, false);
  Run(5 * kFrameNs);
  Run(20 * kFrameNs);
  EXPECT_EQ(complete_, 0);
  EXPECT_NEAR(dropped_, 20, 1);
  /* and one that refused before */
  ut_txa_pipe_set_flag(ctx_, kP, true);
  ut_txa_pipe_refuse_leg(ctx_, kP, EPERM);
  Run(5 * kFrameNs);
  ut_txa_pipe_set_flag(ctx_, kP, false);
  Run(20 * kFrameNs);
  EXPECT_EQ(complete_, 0);
}

/* a rule that refuses now and then is told once a second, and a lasting one after it too
 */
TEST_P(St40TxQueueLostTest, RefusalsNowAndThenAreToldOnceASecond) {
  Start(1);
  ut_txa_pipe_set_kernel(ctx_);
  int told = 0;
  for (int i = 0; i < 20; i++) {
    ut_txa_pipe_refuse_leg(ctx_, kP, i % 2 ? 0 : EPERM);
    Run(2 * kFrameNs);
    told += recovery_;
  }
  EXPECT_EQ(told, 1);
  ut_txa_pipe_refuse_leg(ctx_, kP, EPERM);
  Run(2 * kHangNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
}

/* an RTP level app that waits for notify_rtp_done must not wait for ever */
TEST_P(St40TxQueueLostTest, RecoveryTellsAnRtpAppThatItsRingIsEmpty) {
  Start(1);
  ASSERT_EQ(ut_txa_pipe_put_rtp(ctx_, 3), 0);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(ut_txa_take_rtp_done(ctx_), 1);
}

TEST_P(St40TxQueueLostTest, WithoutTheFlagNoCallbackIsRead) {
  Start(1);
  ut_txa_pipe_clear_event_flag(ctx_);
  ut_txa_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs + kHangNs);
  EXPECT_EQ(fatal_, 0);
  EXPECT_GT(dropped_, 0);
}

TEST_P(St40TxQueueLostTest, NewQueueIsARecovery) {
  Start(1);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
  ExpectSending(kP);
  EXPECT_EQ(ut_txa_pipe_old_pool_pkts(ctx_), 0);
}

TEST_P(St40TxQueueLostTest, NoNewPoolIsFatal) {
  Start(1);
  struct rte_mempool* pool = ut_txa_pipe_block_pool(ctx_);
  ASSERT_NE(pool, nullptr);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(fatal_, 1);
  EXPECT_EQ(recovery_, 0);
  EXPECT_EQ(ut_txa_pipe_old_pool_pkts(ctx_), 0);
  rte_mempool_free(pool);
}

TEST_P(St40TxQueueLostTest, OtherLegGoesOnUntilItIsLostToo) {
  Start(2);
  ut_txa_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(fatal_, 0);
  uint64_t frames = ut_txa_pipe_frames(ctx_, kP);
  ExpectSending(kR);
  EXPECT_EQ(ut_txa_pipe_frames(ctx_, kP), frames);

  ut_txa_pipe_lose_queue(ctx_, kR, false);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 0);
  EXPECT_EQ(fatal_, 1);
}

/* with no link the queue is not hung: the hang time starts at the link up */
TEST_P(St40TxQueueLostTest, HangTimeStartsAtTheLinkUp) {
  Start(1);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  Run(70 * kFrameNs); /* the ring is full */
  ut_txa_pipe_set_flag(ctx_, kP, false);
  Run(3 * kHangNs);
  EXPECT_EQ(recovery_, 0);
  ut_txa_pipe_set_flag(ctx_, kP, true);
  Run(kHangNs / 2);
  EXPECT_EQ(recovery_, 0);
  Run(kHangNs);
  EXPECT_EQ(recovery_, 1);
}

INSTANTIATE_TEST_SUITE_P(Queues, St40TxQueueLostTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "Shared" : "Dedicated";
                         });

class St40TxQueueLostSharedTest : public St40TxQueueLostTest {};

/* the queue the next attach gets serves the running session too, on the ring it puts to
 */
TEST_P(St40TxQueueLostSharedTest, AnAttachBringsTheLegBack) {
  Start(2);
  ut_txa_pipe_lose_queue(ctx_, kP, false);
  Run(kLostNs);
  ASSERT_EQ(recovery_, 1);
  ASSERT_EQ(ut_txa_pipe_attach(ctx_, kP), 0);
  Run(2 * kFrameNs);
  EXPECT_EQ(ut_txa_pipe_queues_lost(ctx_), 1);
  uint64_t frames = ut_txa_pipe_frames(ctx_, kP);
  ExpectSending(kP);
  EXPECT_NEAR(ut_txa_pipe_frames(ctx_, kP) - frames, kUpNs / kFrameNs, 1);
}
INSTANTIATE_TEST_SUITE_P(Queues, St40TxQueueLostSharedTest, ::testing::Values(true));

class St40TxQueueLostOwnTest : public St40TxQueueLostTest {};

/* the queue refuses a pkt inside a frame, which the recovery drops */
TEST_P(St40TxQueueLostOwnTest, FrameCutByTheRecoveryIsToldAsDropped) {
  Start(1);
  ut_txa_pipe_split(ctx_, 3);
  ut_txa_pipe_lose_queue(ctx_, kP, true);
  Run(kLostNs);
  EXPECT_EQ(recovery_, 1);
  EXPECT_EQ(dropped_, 1);
  Run(kUpNs);
  EXPECT_EQ(dropped_, 0);
}
INSTANTIATE_TEST_SUITE_P(Queues, St40TxQueueLostOwnTest, ::testing::Values(false));

/* a session freed with a hung queue: "free it and create it again" must not get that
 * queue again while another is free */
class St40TxFreeHungQueueTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txa_init(), 0);
  }
  /* the queue the next session gets, for each kind of queue */
  void ExpectNext(ut_txa_free_case c, bool other) {
    for (int kind = 0; kind < 2; kind++) {
      c.mgr = kind == 1;
      ut_txa_ctx* ctx = ut_txa_create();
      ASSERT_NE(ctx, nullptr);
      EXPECT_EQ(ut_txa_free_then_get(ctx, &c), other ? 1 : 0) << "kind " << kind;
      ut_txa_destroy(ctx);
    }
  }
  ut_txa_free_case Hung() {
    ut_txa_free_case c = {};
    c.hung = true;
    c.stuck = true;
    c.free_queues = 2;
    return c;
  }
};

TEST_F(St40TxFreeHungQueueTest, AHungQueueIsNotGivenOutAgain) {
  ExpectNext(Hung(), true);
}

/* it may come back, and there is no better one */
TEST_F(St40TxFreeHungQueueTest, TheOnlyQueueIsGivenOutAgain) {
  ut_txa_free_case c = Hung();
  c.free_queues = 0;
  ExpectNext(c, false);
}

TEST_F(St40TxFreeHungQueueTest, AQueueThatDrainsOrDidNotHangIsGivenOutAgain) {
  ut_txa_free_case c = Hung();
  c.stuck = false;
  ExpectNext(c, false);
  c = Hung();
  c.hung = false;
  ExpectNext(c, false);
}

/* other sessions send on it */
TEST_F(St40TxFreeHungQueueTest, ASharedTxQueueStaysInUse) {
  ut_txa_free_case c = Hung();
  c.shared_txq = true;
  ExpectNext(c, false);
}

}  // namespace
