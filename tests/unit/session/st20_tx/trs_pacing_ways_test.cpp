/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "session/st20_tx_harness.h"
#include "session/st_video_transmitter_harness.h"
#include "session/stderr_capture.h"
#include "st2110/st_err.h"

/* The TSC, BE, PTP and TSN pacing tasklets on a modelled NIC queue: what each visit
 * returns, its stat_trs_ret_code, and the pkts it sends, holds and frees. */
namespace {

constexpr uint32_t kDummy = 0xFFFFFFFF; /* ST_TX_DUMMY_PKT_IDX */
constexpr uint64_t kAhead = 1000;
constexpr uint64_t kOverASecond = 2000000000;

class St20TxTrsPacingWays : public ::testing::TestWithParam<st21_tx_pacing_way> {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, ut_trs_init());
    ctx_ = ut_trs_create();
    ASSERT_NE(nullptr, ctx_);
  }
  void TearDown() override {
    ut_trs_destroy(ctx_);
  }

  /* a NIC queue of desc descriptors that sends a pkt each trs_ns */
  void Nic(uint16_t desc, long double trs_ns) {
    ASSERT_EQ(0, ut_trs_setup_stream(ctx_, trs_ns, desc, 1));
  }
  bool Be() const {
    return GetParam() == ST21_TX_PACING_WAY_BE;
  }
  /* the pkts a visit dequeues */
  int Bulk() const {
    return Be() ? 1 : 4;
  }
  void Enqueue(const uint32_t* idx, int n, uint64_t stamp) {
    ASSERT_EQ(0, ut_trs_enqueue_stream_bulk(ctx_, idx, n, stamp));
  }
  int Visit() {
    return ut_trs_call_way_burst(ctx_, GetParam());
  }
  uint64_t Now() const {
    return ut_trs_last_tsc(ctx_);
  }

  ut_trs_ctx* ctx_ = nullptr;
};

TEST_P(St20TxTrsPacingWays, EmptyRingIsDone) {
  Nic(64, 10);
  EXPECT_EQ(0, Visit());
  EXPECT_EQ(-STI_TSCTRS_DEQUEUE_FAIL, ut_trs_get_stat_trs_ret_code(ctx_));
}

TEST_P(St20TxTrsPacingWays, DummiesThatEndAFrameAreFreed) {
  Nic(64, 10);
  const uint32_t idx[4] = {5, 6, kDummy, kDummy};
  Enqueue(idx, 4, Now());

  for (int i = 0; i < 4 / Bulk(); i++) {
    const int ret = Visit();
    /* launch time ends its visit at a frame's last bulk */
    EXPECT_EQ(GetParam() == ST21_TX_PACING_WAY_TSN ? 0 : 1, ret) << "visit " << i;
  }
  EXPECT_EQ(2u, ut_trs_port_packets(ctx_));
  EXPECT_EQ(2u, ut_trs_stat_pkts_burst_dummy(ctx_));
  EXPECT_EQ(-STI_TSCTRS_BURST_HAS_DUMMY, ut_trs_get_stat_trs_ret_code(ctx_));
  EXPECT_EQ(0u, ut_trs_inflight_num(ctx_));
  EXPECT_EQ(0, Visit());
}

TEST_P(St20TxTrsPacingWays, AnEarlyFrameStartWaitsInInflightForItsTarget) {
  Nic(64, 10);
  const uint32_t idx[4] = {0, 1, 2, 3};
  const uint64_t target = Now() + kAhead;
  Enqueue(idx, Bulk(), target);

  if (GetParam() == ST21_TX_PACING_WAY_TSN) {
    /* the NIC waits for the launch time */
    EXPECT_EQ(1, Visit());
    EXPECT_EQ(4u, ut_trs_port_packets(ctx_));
    return;
  }
  for (int i = 0; i < 2; i++) {
    EXPECT_EQ(0, Visit()) << "visit " << i;
    EXPECT_EQ(-STI_TSCTRS_TARGET_TSC_NOT_REACH, ut_trs_get_stat_trs_ret_code(ctx_));
    EXPECT_EQ((unsigned int)Bulk(), ut_trs_inflight_num(ctx_));
    EXPECT_EQ(target, ut_trs_target_tsc(ctx_));
    EXPECT_EQ(0u, ut_trs_port_packets(ctx_));
  }
  ut_trs_advance_mock_tsc(ctx_, kAhead);
  EXPECT_EQ(1, Visit());
  EXPECT_EQ((uint64_t)Bulk(), ut_trs_port_packets(ctx_));
  EXPECT_EQ(0u, ut_trs_inflight_num(ctx_));
  EXPECT_EQ(0u, ut_trs_target_tsc(ctx_));
}

TEST_P(St20TxTrsPacingWays, AWaitShorterThanTheSchedulerSleepStaysPending) {
  if (GetParam() == ST21_TX_PACING_WAY_TSN) GTEST_SKIP() << "launch time does not wait";
  Nic(64, 10);
  ut_trs_set_sch_schedule_ns(ctx_, 2 * kAhead);
  const uint32_t idx[4] = {0, 1, 2, 3};
  Enqueue(idx, Bulk(), Now() + kAhead);

  EXPECT_EQ(1, Visit());
  EXPECT_EQ(1, Visit());
  EXPECT_EQ(-STI_TSCTRS_TARGET_TSC_NOT_REACH, ut_trs_get_stat_trs_ret_code(ctx_));
  EXPECT_EQ(0u, ut_trs_port_packets(ctx_));
}

TEST_P(St20TxTrsPacingWays, AnEarlyPktInsideAFrameWaitsUnlessBestEffort) {
  Nic(64, 10);
  const uint32_t idx[4] = {1, 2, 3, 4};
  Enqueue(idx, Bulk(), Now() + kAhead);

  const bool waits =
      GetParam() == ST21_TX_PACING_WAY_TSC || GetParam() == ST21_TX_PACING_WAY_PTP;
  EXPECT_EQ(waits ? 0 : 1, Visit());
  EXPECT_EQ(waits ? 0u : (uint64_t)Bulk(), ut_trs_port_packets(ctx_));
}

TEST_P(St20TxTrsPacingWays, ATargetOverASecondAheadGoesNow) {
  Nic(64, 10);
  const uint32_t idx[4] = {0, 1, 2, 3};
  Enqueue(idx, Bulk(), Now() + kOverASecond);

  int ret = -1;
  ut_session::capture_stderr([&] { ret = Visit(); });
  EXPECT_EQ(1, ret);
  EXPECT_EQ((uint64_t)Bulk(), ut_trs_port_packets(ctx_));
  EXPECT_EQ(0u, ut_trs_inflight_num(ctx_));
  EXPECT_EQ(0u, ut_trs_target_tsc(ctx_));
}

TEST_P(St20TxTrsPacingWays, PktsTheNicRefusedRetryFromInflight) {
  if (Be()) GTEST_SKIP() << "a bulk of one goes whole or waits whole";
  /* the queue holds 2 pkts and sends none during the test */
  Nic(2, 1e12);
  const uint32_t idx[4] = {1, 2, 3, 4};
  Enqueue(idx, 4, Now());

  EXPECT_EQ(1, Visit());
  EXPECT_EQ(2u, ut_trs_port_packets(ctx_));
  EXPECT_EQ(2u, ut_trs_inflight_num(ctx_));
  EXPECT_EQ(0, Visit());
  EXPECT_EQ(-STI_TSCTRS_BURST_INFLIGHT_FAIL, ut_trs_get_stat_trs_ret_code(ctx_));
  EXPECT_EQ(2u, ut_trs_inflight_num(ctx_));
  EXPECT_EQ(0u, ut_trs_inflight_idx(ctx_));
}

TEST_P(St20TxTrsPacingWays, AnEarlyFrameStartWithDummiesHoldsItsPkts) {
  if (Be()) GTEST_SKIP() << "a bulk of one holds no dummy";
  Nic(64, 10);
  const uint32_t idx[4] = {0, 1, kDummy, kDummy};
  Enqueue(idx, 4, Now() + kAhead);

  const bool tsn = GetParam() == ST21_TX_PACING_WAY_TSN;
  EXPECT_EQ(0, Visit());
  EXPECT_EQ(2u, ut_trs_stat_pkts_burst_dummy(ctx_));
  EXPECT_EQ(tsn ? -STI_TSCTRS_BURST_HAS_DUMMY : -STI_TSCTRS_TARGET_TSC_NOT_REACH,
            ut_trs_get_stat_trs_ret_code(ctx_));
  EXPECT_EQ(tsn ? 0u : 2u, ut_trs_inflight_num(ctx_));
  EXPECT_EQ(tsn ? 2u : 0u, ut_trs_port_packets(ctx_));
  if (tsn) return;
  ut_trs_advance_mock_tsc(ctx_, kAhead);
  EXPECT_EQ(1, Visit());
  EXPECT_EQ(2u, ut_trs_port_packets(ctx_));
  EXPECT_EQ(0u, ut_trs_inflight_num(ctx_));
}

TEST_P(St20TxTrsPacingWays, AHeldTargetOverASecondAheadGoesNow) {
  if (GetParam() == ST21_TX_PACING_WAY_TSN) GTEST_SKIP() << "launch time holds nothing";
  Nic(64, 10);
  const uint32_t idx[4] = {0, 1, 2, 3};
  Enqueue(idx, Bulk(), Now() + kAhead);
  ASSERT_EQ(0, Visit());
  ASSERT_EQ((unsigned int)Bulk(), ut_trs_inflight_num(ctx_));
  ut_trs_set_target_tsc(ctx_, Now() + kOverASecond);

  int ret = -1;
  const std::string log = ut_session::capture_stderr([&] { ret = Visit(); });
  EXPECT_EQ(1, ret);
  EXPECT_NE(std::string::npos, log.find("invalid")) << log;
  EXPECT_EQ((uint64_t)Bulk(), ut_trs_port_packets(ctx_));
  EXPECT_EQ(0u, ut_trs_inflight_num(ctx_));
  EXPECT_EQ(0u, ut_trs_target_tsc(ctx_));
}

TEST_P(St20TxTrsPacingWays, ARefusedBulkWithDummiesKeepsItsPktsAndFreesTheDummies) {
  if (Be()) GTEST_SKIP() << "a bulk of one holds no dummy";
  /* the queue holds 1 pkt and sends none during the test */
  Nic(1, 1e12);
  const uint32_t idx[4] = {1, 2, kDummy, kDummy};
  Enqueue(idx, 4, Now());

  const bool tsn = GetParam() == ST21_TX_PACING_WAY_TSN;
  EXPECT_EQ(tsn ? 0 : 1, Visit());
  EXPECT_EQ(1u, ut_trs_port_packets(ctx_));
  EXPECT_EQ(1u, ut_trs_inflight_num(ctx_));
  EXPECT_EQ(2u, ut_trs_stat_pkts_burst_dummy(ctx_));
  EXPECT_EQ(-STI_TSCTRS_BURST_HAS_DUMMY, ut_trs_get_stat_trs_ret_code(ctx_));
  EXPECT_EQ(0, Visit());
  EXPECT_EQ(-STI_TSCTRS_BURST_INFLIGHT_FAIL, ut_trs_get_stat_trs_ret_code(ctx_));
  EXPECT_EQ(1u, ut_trs_inflight_num(ctx_));
}

/* the TSC and PTP time reads of each visit, in the order the visits make them */
TEST_P(St20TxTrsPacingWays, ClockReadsOfEachVisit) {
  Nic(64, 10);
  const uint32_t pkt0[4] = {0, 1, 2, 3}, mid[4] = {4, 5, 6, 7};
  std::vector<uint32_t> reads;
  auto visit = [&] {
    uint32_t tsc0, ptp0, tsc1, ptp1;
    ut_trs_clock_reads(&tsc0, &ptp0);
    Visit();
    ut_trs_clock_reads(&tsc1, &ptp1);
    reads.push_back(tsc1 - tsc0);
    reads.push_back(ptp1 - ptp0);
  };

  visit(); /* an empty ring */
  Enqueue(pkt0, Bulk(), Now() + kAhead);
  visit(); /* packet 0 early */
  visit(); /* its target ahead */
  ut_trs_advance_mock_tsc(ctx_, kAhead);
  visit(); /* its target passed */
  Enqueue(mid, Bulk(), Now());
  visit(); /* a due bulk */

  /* {tsc, ptp} a visit: the target checks, and the stamp of a burst the NIC took */
  std::vector<uint32_t> expected;
  switch (GetParam()) {
    case ST21_TX_PACING_WAY_TSC:
      expected = {0, 0, 1, 0, 1, 0, 2, 0, 2, 0};
      break;
    case ST21_TX_PACING_WAY_BE:
      expected = {0, 0, 1, 0, 1, 0, 2, 0, 1, 0};
      break;
    case ST21_TX_PACING_WAY_PTP:
      expected = {0, 0, 0, 1, 0, 1, 1, 1, 1, 1};
      break;
    default: /* the visits after packet 0 find the ring empty */
      expected = {0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
      break;
  }
  EXPECT_EQ(expected, reads);
}

INSTANTIATE_TEST_SUITE_P(Ways, St20TxTrsPacingWays,
                         ::testing::Values(ST21_TX_PACING_WAY_TSC, ST21_TX_PACING_WAY_BE,
                                           ST21_TX_PACING_WAY_PTP,
                                           ST21_TX_PACING_WAY_TSN),
                         [](const ::testing::TestParamInfo<st21_tx_pacing_way>& info) {
                           switch (info.param) {
                             case ST21_TX_PACING_WAY_TSC:
                               return "Tsc";
                             case ST21_TX_PACING_WAY_BE:
                               return "Be";
                             case ST21_TX_PACING_WAY_PTP:
                               return "Ptp";
                             default:
                               return "Tsn";
                           }
                         });

}  // namespace
