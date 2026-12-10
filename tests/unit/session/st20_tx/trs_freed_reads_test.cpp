/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <cstdint>

#include "common/ut_known_bug.h"
#include "session/st20_tx_harness.h"
#include "session/st_video_transmitter_harness.h"

/* Reads of an mbuf the transmitter no longer owns. The harness poisons each stream mbuf
 * it frees, so such a read changes what the port does. Both reads are on main too. */
namespace {

constexpr uint32_t kDummy = 0xFFFFFFFF; /* ST_TX_DUMMY_PKT_IDX */
constexpr int kBulk = 4;

class St20TxTrsFreedReads : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, ut_trs_init());
    ctx_ = ut_trs_create();
    ASSERT_NE(nullptr, ctx_);
    ASSERT_EQ(0, ut_trs_setup_stream(ctx_, 3700, 2048, 1));
  }
  void TearDown() override {
    ut_trs_destroy(ctx_);
  }
  ut_trs_ctx* ctx_ = nullptr;
};

/* Bug: video_trs_rl_send_bulk() (video_burst_packet() on main) reads pkts[0]'s index
 * after video_trs_rl_xmit() handed the bulk to the NIC, or freed it on a link down, to
 * decide the in-frame pad. A PMD that frees the mbuf in its tx_burst makes the pad
 * follow another frame's pkt. */
TEST_F(St20TxTrsFreedReads, RlInFramePadIsDecidedBeforeTheNicOwnsTheBulk) {
  UT_KNOWN_BUG("the RL bulk send reads pkt 0's index after the NIC owns the bulk");
  const float pad_interval = 8;
  uint32_t first = 1, poison = 0;
  while (ut_trs_pad_due((int)first, pad_interval, kBulk)) first++;
  while (!ut_trs_pad_due((int)poison, pad_interval, kBulk)) poison++;
  const uint32_t idx[kBulk] = {first, first + 1, first + 2, first + 3};
  ut_trs_set_pad_interval(ctx_, pad_interval);
  ASSERT_EQ(0, ut_trs_enqueue_stream_bulk(ctx_, idx, kBulk, ut_trs_last_tsc(ctx_)));
  ut_trs_set_poison(ctx_, true, poison, 0);

  ut_trs_call_way_burst(ctx_, ST21_TX_PACING_WAY_RL);

  EXPECT_EQ(4u, ut_trs_port_packets(ctx_));
  EXPECT_EQ(0u, ut_trs_nic_pads(ctx_)) << "the pad followed the freed pkt's index";
}

class St20TxTrsFreedReadsWay : public St20TxTrsFreedReads,
                               public ::testing::WithParamInterface<st21_tx_pacing_way> {
};

/* Bug: on a bulk of dummies only, video_trs_tsc_burst() and video_trs_ptp_burst() free
 * the bulk, then judge its target from pkts[0], the freed first dummy, and may hold the
 * port to that stamp with nothing in inflight. Today's builders never queue such a bulk
 * (each starts with a real pkt). */
TEST_P(St20TxTrsFreedReadsWay, ABulkOfDummiesHoldsNothing) {
  UT_KNOWN_BUG("TSC and PTP judge a bulk of dummies by the freed first dummy");
  const uint32_t idx[kBulk] = {kDummy, kDummy, kDummy, kDummy};
  const uint64_t now = ut_trs_last_tsc(ctx_);
  ASSERT_EQ(0, ut_trs_enqueue_stream_bulk(ctx_, idx, kBulk, now));
  ut_trs_set_poison(ctx_, true, kDummy, now + 1000);

  ut_trs_call_way_burst(ctx_, GetParam());

  EXPECT_EQ(4u, ut_trs_stat_pkts_burst_dummy(ctx_));
  EXPECT_EQ(0u, ut_trs_target_tsc(ctx_)) << "the port holds to a freed dummy's stamp";
}

INSTANTIATE_TEST_SUITE_P(Ways, St20TxTrsFreedReadsWay,
                         ::testing::Values(ST21_TX_PACING_WAY_TSC,
                                           ST21_TX_PACING_WAY_PTP),
                         [](const ::testing::TestParamInfo<st21_tx_pacing_way>& info) {
                           return info.param == ST21_TX_PACING_WAY_TSC ? "Tsc" : "Ptp";
                         });

}  // namespace
