/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The ARP table of a port has a fixed size. Sessions to more hosts than that must never
 * get the MAC of another host: they would send to a wrong receiver.
 */

#include <gtest/gtest.h>
#include <mtl_api.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "main/mt_arp_harness.h"

class MtArpTableTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_arpt_create();
    ASSERT_NE(ctx_, nullptr);
  }

  void TearDown() override {
    ut_arpt_destroy(ctx_);
  }

  /* the lookups of hosts first to last at once, which get no answer here */
  void Wait(int first, int last, int timeout_ms) {
    for (int n = first; n <= last; n++)
      waiters_.emplace_back([=] { ut_arpt_get(ctx_, n, timeout_ms); });
    usleep(200 * 1000);
  }

  void Join() {
    for (auto& w : waiters_) w.join();
    waiters_.clear();
  }

  /* the lookup of a host that answers */
  int GetPresent(int n) {
    int got = 0;
    std::thread waiter([&] { got = ut_arpt_get(ctx_, n, 1000); });
    usleep(100 * 1000);
    ut_arpt_answer(ctx_, n);
    waiter.join();
    return got;
  }

  static void Keep(enum mtl_log_level level, const char* format, ...) {
    char line[256];
    va_list args;

    (void)level;
    va_start(args, format);
    (void)vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    const std::lock_guard<std::mutex> lock(log_mutex_);
    log_ += line;
  }

  ut_arpt_ctx* ctx_ = nullptr;
  std::vector<std::thread> waiters_;
  static std::mutex log_mutex_;
  static std::string log_;
};

std::mutex MtArpTableTest::log_mutex_;
std::string MtArpTableTest::log_;

TEST_F(MtArpTableTest, AFullTableGivesAWaiterItsOwnHost) {
  const int entries = ut_arpt_entries();
  int got = 0;
  std::thread waiter([&] { got = ut_arpt_get(ctx_, 1, 5000); });
  usleep(100 * 1000);
  Wait(2, entries, 1000);
  for (int n = 2; n <= entries; n++) ut_arpt_answer(ctx_, n);
  Join();

  /* one host more than the table has entries */
  EXPECT_EQ(GetPresent(entries + 1), entries + 1);
  usleep(700 * 1000); /* the waiter looks each 500 ms */
  ut_arpt_answer(ctx_, 1);
  waiter.join();
  EXPECT_EQ(got, 1);
}

TEST_F(MtArpTableTest, MoreWaitersThanEntriesAllGetTheirHost) {
  const int hosts = ut_arpt_entries() + 5;
  std::vector<int> got(hosts + 1);
  std::vector<std::thread> waiters;
  std::atomic<bool> stop{false};
  waiters.reserve(hosts);
  for (int n = 1; n <= hosts; n++)
    waiters.emplace_back([&, n] { got[n] = ut_arpt_get(ctx_, n, 5000); });
  std::thread network([&] {
    while (!stop) {
      for (int n = 1; n <= hosts; n++) ut_arpt_answer(ctx_, n);
      usleep(10 * 1000);
    }
  });
  for (auto& w : waiters) w.join();
  stop = true;
  network.join();
  for (int n = 1; n <= hosts; n++) EXPECT_EQ(got[n], n);
}

TEST_F(MtArpTableTest, NoAnswerIsATimeoutAndEndsTheRequests) {
  EXPECT_EQ(ut_arpt_get(ctx_, 1, 100), -ETIMEDOUT);
  EXPECT_EQ(ut_arpt_asked(ctx_), 0);
}

TEST_F(MtArpTableTest, SixtyAbsentHostsDoNotHideOneThatIsThere) {
  Wait(1, 60, 1000);
  EXPECT_EQ(GetPresent(61), 61);
  Join();
}

TEST_F(MtArpTableTest, TheErrorTellsThatTheTableIsFull) {
  const int entries = ut_arpt_entries();
  log_.clear();
  Wait(1, entries, 1000);
  mtl_set_log_printer(Keep);
  EXPECT_EQ(ut_arpt_get(ctx_, entries + 1, 100), -ETIMEDOUT);
  mtl_set_log_printer(nullptr);
  Join();
  EXPECT_NE(log_.find("ARP table full"), std::string::npos) << log_;
}
