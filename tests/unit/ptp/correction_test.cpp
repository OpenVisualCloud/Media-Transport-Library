/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The correctionField of a PTP header is a signed TimeInterval, ns * 2^16 (IEEE 1588
 * 5.3.2): a follow_up adds it to t1, a delay_resp subtracts it from t4.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='PtpCorrection*'
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "ptp/ptp_harness.h"

namespace {

using Bytes = std::vector<uint8_t>;

constexpr uint8_t kFollowUp = 8;
constexpr uint8_t kDelayResp = 9;
constexpr uint8_t kSeq = 7;
constexpr uint64_t kSec = 1800000000ULL;
constexpr uint32_t kNs = 500000000U;
constexpr uint64_t kTs = kSec * 1000000000ULL + kNs;
const Bytes kOurPortId = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
/* -100000.5 ns: past int32 once scaled, and floors to -100001 ns */
constexpr int64_t kCorrection = -(100000LL * 65536 + 32768);

/* A message from the master in sequence kSeq with the timestamp kTs and kCorrection,
 * naming kOurPortId where a delay_resp names the requesting port. */
Bytes Message(uint8_t type) {
  Bytes m(type == kDelayResp ? 54 : 44, 0);
  m[0] = type;
  m[1] = 2;
  uint64_t c = (uint64_t)kCorrection;
  for (int i = 0; i < 8; i++) m[8 + i] = (uint8_t)(c >> (56 - 8 * i));
  m[31] = kSeq;
  for (int i = 0; i < 6; i++) m[34 + i] = (uint8_t)(kSec >> (40 - 8 * i));
  for (int i = 0; i < 4; i++) m[40 + i] = (uint8_t)(kNs >> (24 - 8 * i));
  if (type == kDelayResp) std::copy(kOurPortId.begin(), kOurPortId.end(), m.begin() + 44);
  return m;
}

/* The cycle waits for the follow_up and delay_resp of kSeq; its delay_req is out, so a
 * follow_up sends none. */
class PtpCorrectionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_ptp_init(), 0);
    ctx_ = ut_ptp_create();
    ASSERT_NE(ctx_, nullptr);
    ut_ptp_set_master_initialized(ctx_, true);
    ut_ptp_set_t2_sequence_id(ctx_, kSeq);
    ut_ptp_set_t3_sequence_id(ctx_, kSeq);
    ut_ptp_set_t3(ctx_, 1);
    ut_ptp_set_our_port_id(ctx_, kOurPortId.data());
  }
  void TearDown() override {
    ut_ptp_destroy(ctx_);
  }
  int Parse(uint8_t type) {
    Bytes m = Message(type);
    return ut_ptp_parse(ctx_, m.data(), m.size());
  }

  ut_ptp_ctx* ctx_ = nullptr;
};

TEST_F(PtpCorrectionTest, FollowUpNegativeCorrectionMovesT1Back) {
  ASSERT_EQ(Parse(kFollowUp), 0);
  EXPECT_EQ(ut_ptp_t1(ctx_), kTs - 100001);
}

TEST_F(PtpCorrectionTest, DelayRespNegativeCorrectionMovesT4Forward) {
  ASSERT_EQ(Parse(kDelayResp), 0);
  EXPECT_EQ(ut_ptp_t4(ctx_), kTs + 100001);
}

/* 50 us behind the master over a 100 us path: a t4 1 ns low survives the halving */
TEST_F(PtpCorrectionTest, CycleWithNegativeCorrectionStepsByTheOffset) {
  const uint64_t path = 100000, behind = 50000;
  const uint64_t t4 = kTs + 100001;
  const uint64_t t3 = t4 - path - behind;
  const uint64_t t2 = t3 - 1000000;
  ut_ptp_set_t1(ctx_, t2 - path + behind);
  ut_ptp_set_t2(ctx_, t2);
  ut_ptp_set_t3(ctx_, t3);
  ASSERT_EQ(Parse(kDelayResp), 0);
  EXPECT_EQ(ut_ptp_no_timesync_delta(ctx_), (int64_t)behind);
}

}  // namespace
