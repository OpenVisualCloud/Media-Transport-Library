/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>
#include <mtl_api.h>
#include <signal.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <functional>
#include <thread>

#include "main/mt_instance_harness.h"

namespace {

volatile sig_atomic_t g_sigpipe_cnt;

void count_sigpipe(int) {
  g_sigpipe_cnt = g_sigpipe_cnt + 1;
}

}  // namespace

/* SIGPIPE is caught rather than left at its default, which would end the process. */
class MtInstanceManagerGoneTest : public ::testing::Test {
 protected:
  void SetUp() override {
    struct sigaction sa = {};
    sa.sa_handler = count_sigpipe;
    sigemptyset(&sa.sa_mask);
    ASSERT_EQ(sigaction(SIGPIPE, &sa, &old_sa_), 0);
    g_sigpipe_cnt = 0;
    ctx_ = ut_instance_create_orphan();
    ASSERT_NE(ctx_, nullptr);
  }

  void TearDown() override {
    ut_instance_destroy(ctx_);
    sigaction(SIGPIPE, &old_sa_, nullptr);
  }

  ut_instance_ctx* ctx_ = nullptr;
  struct sigaction old_sa_ = {};
};

TEST_F(MtInstanceManagerGoneTest, PutLcoreFailsWithoutSigpipe) {
  EXPECT_LT(ut_instance_put_lcore(ctx_, 1), 0);
  EXPECT_EQ(g_sigpipe_cnt, 0);
}

TEST_F(MtInstanceManagerGoneTest, RequestXsksMapFdFailsWithoutSigpipe) {
  EXPECT_LT(ut_instance_request_xsks_map_fd(ctx_, 1), 0);
  EXPECT_EQ(g_sigpipe_cnt, 0);
}

/* a manager that runs but does not answer, or not in time */
class MtInstanceSilentManagerTest : public ::testing::Test {
 protected:
  void Start(bool accepts) {
    manager_ = ut_manager_start(accepts);
    ASSERT_NE(manager_, nullptr);
  }

  void Connect() {
    int ret = -1;
    Start(true);
    ctx_ = ut_instance_create(&ret);
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ret, 0);
  }

  /* the manager is well again, and has sent the answers it owes */
  void Recover() {
    ut_manager_set_silent(manager_, false);
    usleep(50 * 1000);
  }

  void TearDown() override {
    ut_instance_destroy(ctx_);
    ut_manager_stop(manager_);
  }

  static int Ms(const std::function<void()>& call) {
    const auto start = std::chrono::steady_clock::now();
    call();
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
  }

  static void ExpectOneTimeout(int ms) {
    EXPECT_GE(ms, UT_INSTANCE_TIMEOUT_MS - 10);
    EXPECT_LT(ms, UT_INSTANCE_TIMEOUT_MS + 300);
  }

  ut_manager* manager_ = nullptr;
  ut_instance_ctx* ctx_ = nullptr;
};

TEST_F(MtInstanceSilentManagerTest, RequestsEndAndCostOneTimeoutTogether) {
  Connect();
  ut_manager_set_silent(manager_, true);
  ExpectOneTimeout(Ms([&] { EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ETIMEDOUT); }));
  EXPECT_LT(Ms([&] {
              EXPECT_EQ(ut_instance_put_lcore(ctx_, 6), -ETIMEDOUT);
              EXPECT_EQ(ut_instance_request_xsks_map_fd(ctx_, 1), -ETIMEDOUT);
            }),
            UT_INSTANCE_TIMEOUT_MS / 2);
}

TEST_F(MtInstanceSilentManagerTest, InitEndsWithoutTheManager) {
  int ret = 0;
  Start(true);
  ut_manager_set_silent(manager_, true);
  ExpectOneTimeout(Ms([&] { ctx_ = ut_instance_create(&ret); }));
  EXPECT_EQ(ret, -ETIMEDOUT) << "not the single instance mode";
}

/* as with a directory that a manager of another user left */
TEST_F(MtInstanceSilentManagerTest, WithoutTheRightToConnectInitGoesOnAlone) {
  if (geteuid() == 0) GTEST_SKIP() << "root may connect";
  int ret = -1;
  Start(true);
  ut_manager_deny(manager_);
  ctx_ = ut_instance_create(&ret);
  EXPECT_EQ(ret, 0);
  EXPECT_FALSE(ut_instance_connected(ctx_));
}

TEST_F(MtInstanceSilentManagerTest, ConnectEndsWhenTheQueueIsFull) {
  int ret = 0;
  Start(false);
  ExpectOneTimeout(Ms([&] { ctx_ = ut_instance_create(&ret); }));
  EXPECT_EQ(ret, -ETIMEDOUT);
  ExpectOneTimeout(Ms([] { EXPECT_FALSE(mtl_is_manager_alive()); }));
}

TEST_F(MtInstanceSilentManagerTest, ASignalDoesNotStartTheConnectAgain) {
  struct sigaction sa = {}, old_sa = {};
  sa.sa_handler = [](int) {};
  const itimerval late = {{0, 0}, {0, (UT_INSTANCE_TIMEOUT_MS - 20) * 1000L}};
  Start(false);
  sigaction(SIGALRM, &sa, &old_sa);
  setitimer(ITIMER_REAL, &late, nullptr);
  EXPECT_LT(Ms([] { EXPECT_FALSE(mtl_is_manager_alive()); }),
            UT_INSTANCE_TIMEOUT_MS * 3 / 2);
  sigaction(SIGALRM, &old_sa, nullptr);
}

TEST_F(MtInstanceSilentManagerTest, ALateAnswerIsNotTakenForTheNextOne) {
  Connect();
  ut_manager_set_silent(manager_, true);
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ETIMEDOUT);
  Recover();
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 7), 7);
}

TEST_F(MtInstanceSilentManagerTest, ALateMapFdIsNotTakenForTheNextAnswer) {
  Connect();
  ut_manager_set_silent(manager_, true);
  EXPECT_EQ(ut_instance_request_xsks_map_fd(ctx_, 1), -ETIMEDOUT);
  Recover();
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 7), 7);
  const int fd = ut_instance_request_xsks_map_fd(ctx_, 1);
  EXPECT_GE(fd, 0);
  if (fd >= 0) close(fd);
}

TEST_F(MtInstanceSilentManagerTest, SignalsDoNotMakeTheWaitLonger) {
  struct sigaction sa = {}, old_sa = {};
  sa.sa_handler = [](int) {};
  const itimerval each_50ms = {{0, 50000}, {0, 50000}}, off = {};
  Connect();
  ut_manager_set_silent(manager_, true);
  sigaction(SIGALRM, &sa, &old_sa);
  setitimer(ITIMER_REAL, &each_50ms, nullptr);
  ExpectOneTimeout(Ms([&] { EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ETIMEDOUT); }));
  setitimer(ITIMER_REAL, &off, nullptr);
  sigaction(SIGALRM, &old_sa, nullptr);
}

TEST_F(MtInstanceSilentManagerTest, EachThreadGetsItsOwnAnswer) {
  Connect();
  auto ask = [&](unsigned int lcore) {
    int wrong = 0;
    for (int i = 0; i < 100; i++)
      wrong += ut_instance_put_lcore(ctx_, lcore) != (int)lcore;
    EXPECT_EQ(wrong, 0);
  };
  std::thread other(ask, 3);
  ask(4);
  other.join();
}

/* no manager at all, before or after it ran */
TEST_F(MtInstanceSilentManagerTest, NoManagerMeansSingleInstance) {
  int ret = -1;
  ctx_ = ut_instance_create(&ret);
  EXPECT_EQ(ret, 0);
  EXPECT_FALSE(ut_instance_connected(ctx_));
  ut_instance_destroy(ctx_);
  ctx_ = nullptr;

  Start(true);
  ut_manager_exit(manager_); /* its socket file stays */
  ret = -1;
  ctx_ = ut_instance_create(&ret);
  EXPECT_EQ(ret, 0);
  EXPECT_FALSE(ut_instance_connected(ctx_));
}

TEST_F(MtInstanceSilentManagerTest, AManagerThatExitedIsGone) {
  Connect();
  ut_manager_exit(manager_);
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ENOTCONN);
}

TEST_F(MtInstanceSilentManagerTest, AManagerThatExitsWhileAnAnswerIsLateIsGone) {
  Connect();
  ut_manager_set_silent(manager_, true);
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ETIMEDOUT);
  ut_manager_exit(manager_);
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ENOTCONN);
}

TEST_F(MtInstanceSilentManagerTest, AManagerKilledBeforeItReadTheRequestIsGone) {
  int manager = -1;
  ctx_ = ut_instance_create_unread(&manager);
  ASSERT_NE(ctx_, nullptr);
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ETIMEDOUT);
  close(manager);
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ENOTCONN);
  EXPECT_EQ(ut_instance_put_lcore(ctx_, 5), -ENOTCONN);
}
