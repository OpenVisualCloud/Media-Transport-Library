/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st40_tx_update_destination() against ST 2110-41:2024 §5.2: the RTP seq is the 16-bit
 * packet sequence counter of the stream (RFC 3550), so a new destination does not
 * restart it.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St40TxUpdateDestinationTest.*'
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "session/st40_tx_harness.h"

namespace {

constexpr size_t kUdpHdr = 42;
constexpr uint64_t kFrameNs = 1000ull * 1000; /* ut_txa_create() */

class St40TxUpdateDestinationTest : public ::testing::Test {
 protected:
  ut_txa_ctx* ctx_ = nullptr;
  std::vector<uint8_t> data_ = std::vector<uint8_t>(13, 0x5a);
  uint64_t now_ = 0;

  void SetUp() override {
    ASSERT_EQ(ut_txa_init(), 0);
    ctx_ = ut_txa_create();
    ASSERT_NE(ctx_, nullptr);
    ut_txa_set_cur_epochs(ctx_, 10);
    ut_txa_set_mock_ptp_time(ctx_, 10 * kFrameNs);
    ut_txa_set_mock_tsc_time(ctx_, now_);
    ASSERT_EQ(ut_txa_prepare_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, 0, 1), 0);
    ut_txa_set_fmd(ctx_, 0x2a5a5a, 1);
    ASSERT_EQ(ut_txa_init_hdr(ctx_, 0), 0);
    ASSERT_EQ(ut_txa_enable_redundant(ctx_), 0);
    ut_txa_set_frame_payload(ctx_, data_.data(), static_cast<uint32_t>(data_.size()));
    ut_txa_set_frame_count(ctx_, 4);
  }

  void TearDown() override {
    ut_txa_destroy(ctx_);
  }

  /* Tasklet runs, the mock TSC on each target, until the frame in flight comes back */
  void send_frame() {
    int done = ut_txa_notify_frame_done_calls(ctx_);
    for (int i = 0; ut_txa_notify_frame_done_calls(ctx_) == done && i < 8; i++) {
      ut_txa_step_frame_tasklet(ctx_);
      now_ = std::max(now_, ut_txa_tsc_time_cursor(ctx_));
      ut_txa_set_mock_tsc_time(ctx_, now_);
    }
  }

  std::vector<uint16_t> seqs(enum mtl_session_port port) {
    std::vector<uint16_t> s;
    std::vector<uint8_t> b(2048);
    struct ut_txa_pkt_meta meta;
    for (int len; (len = ut_txa_pop_port_packet(ctx_, port, &meta, b.data(), 2048)) >= 0;)
      s.push_back(static_cast<uint16_t>(b[kUdpHdr + 2] << 8 | b[kUdpHdr + 3]));
    return s;
  }
};

/* Three frames, a new UDP port of R, one more frame: seq 3 follows on both legs */
TEST_F(St40TxUpdateDestinationTest, SeqContinuesAfterUpdate) {
  for (int i = 0; i < 3; i++) send_frame();
  ASSERT_EQ(ut_txa_update_dst(ctx_, 30002), 0);

  send_frame();

  const std::vector<uint16_t> want = {0, 1, 2, 3};
  EXPECT_EQ(seqs(MTL_SESSION_PORT_P), want);
  EXPECT_EQ(seqs(MTL_SESSION_PORT_R), want);
}

}  // namespace
