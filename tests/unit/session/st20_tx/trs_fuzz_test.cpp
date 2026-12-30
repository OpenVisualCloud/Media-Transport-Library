/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <tuple>

#include "session/st20_tx_harness.h"
#include "session/st_video_transmitter_harness.h"
#include "session/stderr_capture.h"

/* Every pacing way under a random stream (ut_trs_fuzz()): its clock steps back and
 * jumps on, frames come stamped over a second ahead or long past, the link flaps and
 * the NIC takes any part of a call, on a deep NIC queue and on ones of a few
 * descriptors that refuse most calls. No stream mbuf or pad reference leaks or is
 * freed twice, the NIC gets no dummy, no pkt twice, out of order or (TSC, PTP, BE
 * packet 0) before its time, and once the NIC takes all, the port sends all it held.
 * In the field a leak stalls the session, a double free corrupts the pool. */
namespace {

struct Way {
  const char* name;
  st21_tx_pacing_way way;
  bool plan; /* RL with a pre-arm plan */
};

struct Nic {
  const char* name;
  uint16_t desc;
  unsigned int bulk;
  bool rtcp;
};

class St20TxTrsFuzz : public ::testing::TestWithParam<std::tuple<Way, Nic>> {};

TEST_P(St20TxTrsFuzz, HoldsEveryMbufOnceAndSendsItInOrderAndOnTime) {
  const Way& w = std::get<0>(GetParam());
  const Nic& nic = std::get<1>(GetParam());
  ASSERT_EQ(0, ut_trs_init());
  for (uint64_t seed = 1; seed <= 24; seed++) {
    ut_trs_ctx* ctx = ut_trs_create();
    ASSERT_NE(nullptr, ctx);
    ASSERT_EQ(0, ut_trs_setup_stream(ctx, 3700, nic.desc, 1));
    ut_trs_set_bulk(ctx, nic.bulk);
    ut_trs_set_warm_pkts_cap(ctx, 64);
    ut_trs_set_nb_tx_desc(ctx, 64); /* a link up drops pkts for a short ring's drain */
    ut_trs_set_rtcp(ctx, nic.rtcp);
    if (w.plan) {
      ut_trs_set_drain(ctx, 0, 3700);
      ut_trs_set_credit(ctx, 0, 20000);
    }
    /* each fourth stream has frames of 1 to 6 pkts, so also shorter than a bulk */
    const uint32_t frame_pkts = seed % 4 ? 30 : seed / 4;
    const char* what = nullptr;
    int step = -1;
    ut_session::capture_stderr(
        [&] { step = ut_trs_fuzz(ctx, w.way, seed, 3000, frame_pkts, &what); });
    EXPECT_EQ(0, step) << "seed " << seed << ": " << (what ? what : "");
    ut_trs_destroy(ctx);
    if (step) break;
  }
}

INSTANTIATE_TEST_SUITE_P(
    WaysAndNics, St20TxTrsFuzz,
    ::testing::Combine(
        ::testing::Values(Way{"Rl", ST21_TX_PACING_WAY_RL, false},
                          Way{"RlPlan", ST21_TX_PACING_WAY_RL, true},
                          Way{"Tsc", ST21_TX_PACING_WAY_TSC, false},
                          Way{"TscNarrow", ST21_TX_PACING_WAY_TSC_NARROW, false},
                          Way{"Be", ST21_TX_PACING_WAY_BE, false},
                          Way{"Ptp", ST21_TX_PACING_WAY_PTP, false},
                          Way{"Tsn", ST21_TX_PACING_WAY_TSN, false}),
        ::testing::Values(Nic{"Deep", 2048, 4, false}, Nic{"ShortBulk1", 5, 1, false},
                          Nic{"TinyRtcp", 3, 3, true})),
    [](const ::testing::TestParamInfo<std::tuple<Way, Nic>>& info) {
      return std::string(std::get<0>(info.param).name) + std::get<1>(info.param).name;
    });

}  // namespace
