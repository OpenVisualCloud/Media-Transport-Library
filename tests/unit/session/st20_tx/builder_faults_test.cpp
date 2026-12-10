/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Faults the TX video builder must survive without losing or corrupting an mbuf.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxBuilder*'
 */

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "common/ut_known_bug.h"
#include "session/st20_tx_harness.h"
#include "st2110/st_err.h"

namespace {

class St20TxBuilderFaultsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

/* the R pkt of the third app pkt of a bulk fails to allocate: the burst ends, counts no
 * pkt built and gives every mbuf back, the bulk's app pkts and the R pkts built so far.
 * Bug: tv_rtp_build_pkts() counts the pkts built before i, frees all of pkts[] and
 * pkts_r[] up to bulk, entries past i unset, and leaks the app pkts past i. */
TEST_F(St20TxBuilderFaultsTest, RtpCopyRedundantAllocFailureGivesEveryMbufBack) {
  UT_KNOWN_BUG("a failed R alloc in copy-mode rtp frees unset entries, leaks app pkts");
  ut_txv_pool_out out;
  ASSERT_EQ(0, ut_txv_run_rtp_r_alloc_fail(ctx_, 2, &out));
  EXPECT_EQ(-STI_RTP_PKT_ALLOC_FAIL, out.ret_code);
  EXPECT_EQ(0u, ut_txv_stat_port_build(ctx_));
  EXPECT_EQ(0u, ut_txv_stat_port_r_build(ctx_));
  EXPECT_EQ(0u, out.unset_frees);
  EXPECT_EQ(out.app_total, out.app_free_after);
  EXPECT_EQ(out.r_total, out.r_free_after);
}

class St20TxBuilderCopyChainTest : public St20TxBuilderFaultsTest,
                                   public ::testing::WithParamInterface<int> {};

/* a chained st20 pkt that crosses a padded line copies its payload into a copy chain
 * mbuf; once that pool is empty, the pkt must not go out with its headers only, and its
 * R leg must not share a payload segment it does not have.
 * Bug: tv_build_st20_chain() returns -ENOMEM with the pkt unchained and its ip/udp
 * lengths unset, tv_st20_build_pkts() ignores it and enqueues the pkt: one port sends a
 * 68-byte pkt with ip total_length 0; with two ports st_tx_share_chain() takes a ref on
 * the NULL payload segment, which the harness skips instead of crashing. */
TEST_P(St20TxBuilderCopyChainTest, CopyChainExhaustionSendsNoTruncatedPkt) {
  UT_KNOWN_BUG("an empty copy chain pool sends an st20 pkt without payload or lengths");
  ut_txv_oracle_cfg c = {};
  ut_txv_oracle_out out = {};
  c.kind = UT_TXV_ORACLE_FRAME;
  c.packing = ST20_PACKING_BPM;
  c.fmt = ST20_FMT_YUV_422_10BIT;
  c.width = 1920;
  c.height = 8;
  c.line_pad = 64;
  c.num_port = GetParam();
  ut_txv_set_oracle_copy_mbufs(ctx_, 1);
  ut_txv_oracle_run(ctx_, &c, &out);
  for (int port = 0; port < c.num_port; port++) {
    for (uint32_t i = 0; i < out.n[port]; i++) {
      const ut_txv_oracle_pkt& p = out.pkt[port][i];
      /* ipv4 total_length, big endian, after the 14-byte eth hdr */
      uint16_t ip_len = (uint16_t)(p.data[16] << 8 | p.data[17]);
      EXPECT_EQ(p.len - 14, ip_len) << "port " << port << " pkt " << i;
    }
  }
  ut_txv_oracle_release(&out);
}

INSTANTIATE_TEST_SUITE_P(Ports, St20TxBuilderCopyChainTest, ::testing::Values(1, 2));

struct RefuseCase {
  const char* name;
  std::vector<uint8_t> refuse; /* per visit: bit 0 P ring full, bit 1 R ring full */
};

class St20TxBuilderRefuseTest : public St20TxBuilderFaultsTest,
                                public ::testing::WithParamInterface<RefuseCase> {};

/* a ring without room for a bulk keeps it in inflight[] for the next visit: every pkt of
 * the frame still reaches each leg once and in order, the frame is handed back once, and
 * every mbuf returns. 10 pkts, 4 a visit: the bulks of visits 0, 1 and 2 */
TEST_P(St20TxBuilderRefuseTest, RefusedBulksReachEachLegOnceInOrder) {
  ut_txv_refuse_out out;
  const std::vector<uint8_t>& r = GetParam().refuse;
  ASSERT_EQ(0, ut_txv_run_enqueue_refusals(ctx_, 10, 4, r.data(), (int)r.size(), &out));
  for (int port = 0; port < 2; port++) {
    bool refused = false; /* a leg refused at one of the frame's bulks holds it */
    for (size_t v = 0; v < r.size() && v < 3; v++) refused |= r[v] & (1 << port);
    EXPECT_EQ(refused, out.held[port] > 0) << "port " << port;
    EXPECT_EQ(10, out.pkts[port]) << "port " << port;
    EXPECT_TRUE(out.in_order[port]) << "port " << port;
  }
  EXPECT_EQ(1, out.done_calls);
  EXPECT_EQ(0, out.frame_refcnt);
  EXPECT_TRUE(out.pools_full);
}

INSTANTIATE_TEST_SUITE_P(
    Rings, St20TxBuilderRefuseTest,
    ::testing::Values(RefuseCase{"None", {}}, RefuseCase{"PFirstBulk", {1}},
                      RefuseCase{"RFirstBulk", {2}}, RefuseCase{"BothFirstBulk", {3}},
                      RefuseCase{"PLastBulk", {0, 0, 1}},
                      RefuseCase{"RLastBulk", {0, 0, 2}},
                      RefuseCase{"BothLastBulk", {0, 0, 3}},
                      RefuseCase{"PTwiceAtTheLast", {0, 0, 1, 1}},
                      RefuseCase{"RThenP", {0, 2, 1, 2, 1}},
                      RefuseCase{"PLastThenRAtTheRetry", {0, 0, 1, 2}}),
    [](const ::testing::TestParamInfo<RefuseCase>& info) {
      return std::string(info.param.name);
    });

}  // namespace
