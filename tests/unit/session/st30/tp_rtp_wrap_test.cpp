/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Delta Packet vs RTP of the ST 2110-30 RX timing parser at the 32-bit RTP wrap,
 * which the 48 kHz clock reaches every 24.9 h: the parser truncates the tick of a
 * packet's arrival epoch to 32 bits like the RTP timestamp, so a packet whose RTP
 * time and arrival epoch sit on opposite sides of a wrap must still read its real
 * delay.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St30RxTpRtpWrapTest.*'
 */

#include <gtest/gtest.h>

#include "session/st30/st30_rx_test_base.h"
#include "st30_api.h"

namespace {
constexpr uint64_t kPktNs = 1000000;               /* 1 ms ptime */
constexpr uint64_t kWrapOnPkt = 1ull << 28;        /* its 48 kHz tick is 3 * 2^32 */
constexpr uint64_t kWrapInPkt = (1ull << 32) / 48; /* 2^32 is 16 ticks into it */
constexpr uint32_t kRtpTicks = 36;                 /* 750 us into the packet time */
}  // namespace

class St30RxTpRtpWrapTest : public St30RxBaseTest {
 protected:
  void SetUp() override {
    St30RxBaseTest::SetUp();
    if (HasFatalFailure()) return;
    ut30_ctx_destroy(ctx_);
    ctx_ = ut30_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    ut30_ctx_enable_hw_timestamp(ctx_, MTL_SESSION_PORT_P);
    ASSERT_EQ(ut30_ctx_enable_timing_parser(ctx_), 0);
    /* The dpvr is exactly the whole-us delay only while each RTP time is a whole ns
     * and every arrival is below 2^53 ns, where a double holds each ns. */
    ASSERT_EQ(kRtpTicks * kPktNs % spp(), 0u);
    ASSERT_LT((kWrapOnPkt + ppf()) * kPktNs, 1ull << 53);
  }

  /* One frame around packet time wrap_pkt; each packet's RTP time is kRtpTicks into
   * its packet time and the packet arrives delay_ns after it. */
  void FeedFrame(uint64_t wrap_pkt, uint64_t delay_ns) {
    const uint64_t first = wrap_pkt - ppf() / 2;
    for (int i = 0; i < ppf(); i++) {
      uint64_t pkt = first + i;
      ut30_feed_pkt_hw_ts(ctx_, (uint16_t)i, (uint32_t)(pkt * spp() + kRtpTicks),
                          MTL_SESSION_PORT_P,
                          pkt * kPktNs + kRtpTicks * kPktNs / spp() + delay_ns);
    }
  }
};

/* Each packet arrives in the packet time after its RTP time's, so the one whose RTP
 * time is in the last packet time before the wrap arrives after it. */
TEST_F(St30RxTpRtpWrapTest, PacketSampledBeforeTheWrapAndReceivedAfterItStaysNarrow) {
  FeedFrame(kWrapOnPkt, 500000);

  const struct st30_rx_tp_meta* tp = ut30_last_tp(ctx_);
  ASSERT_EQ(tp->pkts_cnt, (uint32_t)ppf());
  EXPECT_EQ(tp->compliant, ST_RX_TP_COMPLIANT_NARROW) << "cause: " << tp->failed_cause;
  EXPECT_EQ(tp->dpvr_max, 500);
  EXPECT_FLOAT_EQ(tp->dpvr_avg, 500);
}

/* Each packet arrives in its RTP time's packet time, so in the one the wrap is 16 ticks
 * into, the RTP time is after the wrap and the epoch tick before it. */
TEST_F(St30RxTpRtpWrapTest, PacketSampledAfterTheWrapInAnEpochBeforeItKeepsItsDelay) {
  FeedFrame(kWrapInPkt, 200000);

  const struct st30_rx_tp_meta* tp = ut30_last_tp(ctx_);
  ASSERT_EQ(tp->pkts_cnt, (uint32_t)ppf());
  EXPECT_EQ(tp->compliant, ST_RX_TP_COMPLIANT_NARROW) << "cause: " << tp->failed_cause;
  EXPECT_EQ(tp->dpvr_max, 200);
  EXPECT_FLOAT_EQ(tp->dpvr_avg, 200);
}
