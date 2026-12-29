/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Faults the TX video builder must survive without losing or corrupting an mbuf.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxBuilder*'
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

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

/* the R pool has no room for a bulk of copy-mode app pkts: the burst ends, builds no pkt
 * and gives every mbuf back, the bulk's app pkts and its R pkts. The harness counts a
 * free of an entry no run pool owns instead of crashing on it. */
TEST_F(St20TxBuilderFaultsTest, RtpCopyRedundantAllocFailureGivesEveryMbufBack) {
  ut_txv_pool_out out;
  ASSERT_EQ(0, ut_txv_run_rtp_r_alloc_fail(ctx_, 2, &out));
  EXPECT_EQ(-STI_RTP_PKT_ALLOC_FAIL, out.ret_code);
  EXPECT_EQ(0, out.pkt_idx);
  EXPECT_EQ(0u, ut_txv_stat_port_build(ctx_));
  EXPECT_EQ(0u, ut_txv_stat_port_r_build(ctx_));
  EXPECT_EQ(0u, out.unset_frees);
  EXPECT_EQ(out.app_total, out.app_free_after);
  EXPECT_EQ(out.r_total, out.r_free_after);
}

class St20TxBuilderCopyChainTest : public St20TxBuilderFaultsTest,
                                   public ::testing::WithParamInterface<int> {};

/* a frame of chained st20 pkts, some across a padded line */
ut_txv_oracle_cfg CopyChainFrame() {
  ut_txv_oracle_cfg c = {};
  c.kind = UT_TXV_ORACLE_FRAME;
  c.packing = ST20_PACKING_BPM;
  c.fmt = ST20_FMT_YUV_422_10BIT;
  c.width = 1920;
  c.height = 8;
  c.line_pad = 64;
  return c;
}

/* a chained st20 pkt that crosses a padded line copies its payload into a copy chain
 * mbuf; once that pool is empty, no pkt goes out with its headers only, and no R pkt
 * shares a payload segment its P pkt does not have */
TEST_P(St20TxBuilderCopyChainTest, CopyChainExhaustionSendsNoTruncatedPkt) {
  ut_txv_oracle_cfg c = CopyChainFrame();
  ut_txv_oracle_out out = {};
  c.num_port = GetParam();
  ut_txv_set_oracle_copy_mbufs(ctx_, 1);
  /* the pool never refills: the frame waits at the bulk that found it empty */
  EXPECT_EQ(-ETIMEDOUT, ut_txv_oracle_run(ctx_, &c, &out));
  EXPECT_EQ(-STI_FRAME_PKT_ALLOC_COPY_FAIL, ut_txv_build_ret_code(ctx_));
  EXPECT_EQ(0u, out.null_refs);
  for (int port = 0; port < c.num_port; port++) {
    EXPECT_LT(0u, out.n[port]) << "port " << port;
    for (uint32_t i = 0; i < out.n[port]; i++) {
      const ut_txv_oracle_pkt& p = out.pkt[port][i];
      /* ipv4 total_length, big endian, after the 14-byte eth hdr */
      uint16_t ip_len = (uint16_t)(p.data[16] << 8 | p.data[17]);
      EXPECT_EQ(p.len - 14, ip_len) << "port " << port << " pkt " << i;
    }
  }
  ut_txv_oracle_release(&out);
}

/* a bulk that found the copy chain pool empty is built again from its first pkt once the
 * pool has room: the frame goes out as with a pool that never runs out, the same pkts
 * with the same seq numbers and stamps, each counted built once */
TEST_P(St20TxBuilderCopyChainTest, CopyChainExhaustionBuildsTheBulkAgain) {
  ut_txv_oracle_cfg c = CopyChainFrame();
  ut_txv_oracle_out ref = {};
  ut_txv_oracle_out out = {};
  c.num_port = GetParam();
  ut_txv_ctx* ref_ctx = ut_txv_create();
  ASSERT_NE(nullptr, ref_ctx);
  int ref_ret = ut_txv_oracle_run(ref_ctx, &c, &ref);
  uint64_t ref_build = ut_txv_stat_port_build(ref_ctx);
  uint64_t ref_build_r = ut_txv_stat_port_r_build(ref_ctx);
  ut_txv_destroy(ref_ctx);
  ASSERT_EQ(0, ref_ret);
  ut_txv_set_oracle_copy_mbufs(ctx_, 2);
  ut_txv_set_oracle_copy_refill(ctx_, true);
  ASSERT_EQ(0, ut_txv_oracle_run(ctx_, &c, &out));
  EXPECT_LT(0, ut_txv_oracle_copy_refills(ctx_));
  EXPECT_EQ(ref_build, ut_txv_stat_port_build(ctx_));
  EXPECT_EQ(ref_build_r, ut_txv_stat_port_r_build(ctx_));
  EXPECT_EQ(1, ut_txv_notify_frame_done_calls(ctx_));
  EXPECT_EQ(0u, out.mbufs_out);
  for (int port = 0; port < c.num_port; port++) {
    ASSERT_EQ(ref.n[port], out.n[port]) << "port " << port;
    for (uint32_t i = 0; i < out.n[port]; i++) {
      const ut_txv_oracle_pkt& r = ref.pkt[port][i];
      const ut_txv_oracle_pkt& p = out.pkt[port][i];
      ASSERT_EQ(r.len, p.len) << "port " << port << " pkt " << i;
      EXPECT_EQ(0, memcmp(r.data, p.data, p.len)) << "port " << port << " pkt " << i;
      EXPECT_EQ(r.meta, p.meta) << "port " << port << " pkt " << i;
    }
  }
  ut_txv_oracle_release(&ref);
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
