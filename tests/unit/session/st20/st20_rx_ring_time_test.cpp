/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The warning an ST20 RX session logs as it attaches, once for each of its DPDK ports
 * whose RX ring holds under 0.75 ms of the session's packets.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St20RxRingTimeTest*'
 */

#include <gtest/gtest.h>

#include <functional>
#include <sstream>
#include <string>

#include "session/st20_harness.h"
#include "session/stderr_capture.h"

namespace {

int RingWarns(const std::string& log) {
  int warns = 0;
  std::istringstream lines(log);
  for (std::string line; std::getline(lines, line);)
    if (line.find("Warn:") != std::string::npos &&
        line.find("nb_rx_desc") != std::string::npos)
      warns++;
  return warns;
}

class St20RxRingTimeTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
  }

  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }

  /* port P with ring_p, and R with ring_r for a nonzero one */
  void Ports(uint16_t ring_p, uint16_t ring_r = 0) {
    ctx_ = ut20_ctx_create(ring_r ? 2 : 1);
    ASSERT_NE(ctx_, nullptr);
    ut20_ctx_set_nb_rx_desc(ctx_, MTL_PORT_P, ring_p);
    if (ring_r) ut20_ctx_set_nb_rx_desc(ctx_, MTL_PORT_R, ring_r);
  }

  std::string AttachLog(const std::function<int()>& attach) {
    int ret = -1;
    std::string log = ut_session::capture_stderr([&] { ret = attach(); });
    EXPECT_EQ(ret, 0);
    return log;
  }

  /* an RTP session, or with auto_detect a frame-level auto-detect one */
  std::string Attach(uint32_t width, uint32_t height, enum st_fps fps,
                     bool auto_detect = false) {
    return AttachLog(
        [&] { return ut20_ctx_attach_st20(ctx_, auto_detect, width, height, fps); });
  }

  ut20_test_ctx* ctx_ = nullptr;
};

/* 1024 descs hold about 0.52 ms of 2160p119.88, 1.04 ms of 2160p59.94 */
TEST_F(St20RxRingTimeTest, A1024RingWarnsFor2160p119) {
  ASSERT_NO_FATAL_FAILURE(Ports(1024));
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P119_88)), 1);
}

TEST_F(St20RxRingTimeTest, A1024RingDoesNotWarnFor2160p59) {
  ASSERT_NO_FATAL_FAILURE(Ports(1024));
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P59_94)), 0);
}

TEST_F(St20RxRingTimeTest, A1024RingDoesNotWarnFor1080p59) {
  ASSERT_NO_FATAL_FAILURE(Ports(1024));
  EXPECT_EQ(RingWarns(Attach(1920, 1080, ST_FPS_P59_94)), 0);
}

TEST_F(St20RxRingTimeTest, A512RingWarnsFor2160p59) {
  ASSERT_NO_FATAL_FAILURE(Ports(512));
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P59_94)), 1);
}

/* 739 descs hold 749.2 us of 2160p59.94, 740 hold 750.2 us */
TEST_F(St20RxRingTimeTest, A739RingWarnsFor2160p59AndAdvises740) {
  ASSERT_NO_FATAL_FAILURE(Ports(739));
  std::string log = Attach(3840, 2160, ST_FPS_P59_94);
  EXPECT_EQ(RingWarns(log), 1);
  EXPECT_NE(log.find("nb_rx_desc 740 or more"), std::string::npos) << log;
}

TEST_F(St20RxRingTimeTest, A740RingDoesNotWarnFor2160p59) {
  ASSERT_NO_FATAL_FAILURE(Ports(740));
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P59_94)), 0);
}

TEST_F(St20RxRingTimeTest, A2048RingDoesNotWarnFor2160p119) {
  ASSERT_NO_FATAL_FAILURE(Ports(2048));
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P119_88)), 0);
}

TEST_F(St20RxRingTimeTest, RedundantSessionWarnsForItsShallowPortOnly) {
  ASSERT_NO_FATAL_FAILURE(Ports(1024, 512));
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P59_94)), 1);
}

TEST_F(St20RxRingTimeTest, RedundantSessionWarnsForEachShallowPort) {
  ASSERT_NO_FATAL_FAILURE(Ports(1024, 1024));
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P119_88)), 2);
}

TEST_F(St20RxRingTimeTest, ANonDpdkPortDoesNotWarn) {
  ASSERT_NO_FATAL_FAILURE(Ports(1024));
  ut20_ctx_set_not_dpdk_pmd(ctx_, MTL_PORT_P);
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P119_88)), 0);
}

TEST_F(St20RxRingTimeTest, AnAutoDetectSessionDoesNotWarn) {
  ASSERT_NO_FATAL_FAILURE(Ports(1024));
  EXPECT_EQ(RingWarns(Attach(3840, 2160, ST_FPS_P119_88, true)), 0);
}

/* 1 MiB codestreams of 1080p59.94 are 832 pkts a frame, 0.64 ms on 32 descs */
TEST_F(St20RxRingTimeTest, AnSt22SessionDoesNotWarn) {
  ASSERT_NO_FATAL_FAILURE(Ports(32));
  EXPECT_EQ(
      RingWarns(AttachLog([&] { return ut20_ctx_attach_st22(ctx_, false, 1 << 20); })),
      0);
}

}  // namespace
