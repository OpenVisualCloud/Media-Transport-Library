/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The RTCP RX marks each received seq in a bitmap window, and its NACK asks for the
 * lost seqs older than the newest one minus the skip window.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*RtcpRx*Test.*'
 */

#include <gtest/gtest.h>

#include <ostream>
#include <string>
#include <vector>

#include "common/ut_common.h"
#include "session/rtcp_rx_harness.h"

namespace {

struct Fci {
  uint16_t start, follow;
  bool operator==(const Fci& o) const {
    return start == o.start && follow == o.follow;
  }
};

std::ostream& operator<<(std::ostream& os, const Fci& f) {
  return os << "{" << f.start << "," << f.follow << "}";
}

class RtcpRxNackTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    ASSERT_EQ(ut_eal_init(), 0);
  }
  void TearDown() override {
    ut_rrx_destroy(ctx_);
  }
  void Make(uint16_t bitmap_bytes, uint16_t skip_window = 0) {
    ctx_ = ut_rrx_create(bitmap_bytes, skip_window);
    ASSERT_NE(ctx_, nullptr);
  }
  void Run(uint16_t first, uint32_t n, std::vector<uint16_t> lost = {}) {
    ut_rrx_rtp_run(ctx_, first, n, lost.data(), (int)lost.size());
  }
  std::vector<Fci> Nack() {
    ut_rrx_fci out[256];
    int n = ut_rrx_nack(ctx_, out, 256);
    std::vector<Fci> v;
    for (int i = 0; i < n; i++) v.push_back({out[i].start, out[i].follow});
    return v;
  }
  ut_rrx_ctx* ctx_ = nullptr;
};

TEST_F(RtcpRxNackTest, DefaultWindowLostRunIsOneFci) {
  ASSERT_NO_FATAL_FAILURE(Make(64));
  Run(1000, 600, {1300, 1301, 1302, 1303});

  EXPECT_EQ(Nack(), (std::vector<Fci>{{1300, 3}}));
}

TEST_F(RtcpRxNackTest, SeqSkipWindowIsApplied) {
  ASSERT_NO_FATAL_FAILURE(Make(64, 100));
  Run(900, 111, {1000});

  EXPECT_TRUE(Nack().empty()) << "seq 1000 is inside the skip window of 100";

  Run(1011, 100);

  EXPECT_EQ(Nack(), (std::vector<Fci>{{1000, 0}}));
}

TEST_F(RtcpRxNackTest, SeqSkipWindowIsAppliedAcrossTheSeqWrap) {
  ASSERT_NO_FATAL_FAILURE(Make(64, 100));
  Run(65480, 61, {65530});

  EXPECT_TRUE(Nack().empty()) << "seq 65530 is inside the skip window of 100";

  Run(5, 100);

  EXPECT_EQ(Nack(), (std::vector<Fci>{{65530, 0}}));
}

TEST_F(RtcpRxNackTest, SeqBitmapOf4096BytesNacksALostRun) {
  ASSERT_NO_FATAL_FAILURE(Make(4096));
  Run(1000, 600, {1300, 1301, 1302, 1303});

  EXPECT_EQ(Nack(), (std::vector<Fci>{{1300, 3}}));
}

struct CreateCase {
  const char* name;
  uint16_t seq_bitmap_size;
  uint16_t seq_skip_window;
  bool created;
};

class RtcpRxCreateTest : public ::testing::TestWithParam<CreateCase> {
 protected:
  static void SetUpTestSuite() {
    ASSERT_EQ(ut_eal_init(), 0);
  }
};

TEST_P(RtcpRxCreateTest, CreatesOnlyWithinTheLimits) {
  const CreateCase& c = GetParam();
  ut_rrx_ctx* ctx = ut_rrx_create(c.seq_bitmap_size, c.seq_skip_window);

  EXPECT_EQ(ctx != nullptr, c.created);
  ut_rrx_destroy(ctx);
}

INSTANTIATE_TEST_SUITE_P(Limits, RtcpRxCreateTest,
                         ::testing::Values(CreateCase{"Bitmap4096", 4096, 0, true},
                                           CreateCase{"Bitmap4097", 4097, 0, false},
                                           CreateCase{"Bitmap8192", 8192, 0, false},
                                           CreateCase{"Bitmap0", 0, 0, false},
                                           CreateCase{"Skip511", 64, 511, true},
                                           CreateCase{"Skip512", 64, 512, false}),
                         [](const ::testing::TestParamInfo<CreateCase>& info) {
                           return std::string(info.param.name);
                         });

}  // namespace
