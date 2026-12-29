/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins tv_mempool_init() against mt_rtcp_tx_create(): the RTCP retransmit ring keeps
 * a reference to every pkt it buffers, so the session pools cover the ring it really
 * gets, never smaller than the TX queue, also when the app leaves the size to the
 * library, besides the builder ring and the chained pkts the TX queue keeps.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxRtcp*PoolTest.*'
 */

#include <gtest/gtest.h>

#include "dev/mt_dev_harness.h"
#include "session/st20_tx_harness.h"

namespace {

constexpr unsigned int kRingCount = 512; /* ST_TX_VIDEO_SESSIONS_RING_SIZE */
constexpr unsigned int kDefaultRtcpBuffer = 1024;

class St20TxRtcpPoolTest : public ::testing::TestWithParam<uint16_t> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  static unsigned int PoolN(uint16_t nb_tx_desc, uint16_t rtcp_buffer_size) {
    unsigned int hdr = 0, chain = 0;
    ut_txv_ctx* ctx = ut_txv_create();
    EXPECT_EQ(0,
              ut_txv_rtcp_mempool_sizes(ctx, nb_tx_desc, rtcp_buffer_size, &hdr, &chain));
    unsigned int n = ut_txv_first_pool_n(ctx);
    ut_txv_destroy(ctx);
    return n;
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_P(St20TxRtcpPoolTest, PoolsCoverTheDefaultRetransmitRing) {
  const uint16_t nb_tx_desc = GetParam();
  const unsigned int ring = std::max<unsigned int>(kDefaultRtcpBuffer, nb_tx_desc);
  unsigned int hdr = 0, chain = 0;

  ASSERT_EQ(0, ut_txv_rtcp_mempool_sizes(ctx_, nb_tx_desc, 0, &hdr, &chain));

  EXPECT_GE(hdr, (nb_tx_desc + 1) / 2 + kRingCount + ring);
  EXPECT_GE(chain, (nb_tx_desc + 1) / 2 + kRingCount + ring);
}

TEST_P(St20TxRtcpPoolTest, PoolsCoverASmallUserRingRaisedToTheQueue) {
  const uint16_t nb_tx_desc = GetParam();
  unsigned int hdr = 0, chain = 0;

  ASSERT_EQ(0, ut_txv_rtcp_mempool_sizes(ctx_, nb_tx_desc, 256, &hdr, &chain));

  EXPECT_GE(hdr, (nb_tx_desc + 1) / 2 + kRingCount + nb_tx_desc);
  EXPECT_GE(chain, (nb_tx_desc + 1) / 2 + kRingCount + nb_tx_desc);
}

/* the count before the pool rounds it up to 2^q - 1, which hides a short one at some
 * builder ring sizes */
TEST_P(St20TxRtcpPoolTest, PoolsCountTheRingTheSessionGets) {
  const uint16_t nb_tx_desc = GetParam();
  const uint16_t ring = std::max<uint16_t>(kDefaultRtcpBuffer, nb_tx_desc);

  EXPECT_EQ(PoolN(nb_tx_desc, 0), PoolN(nb_tx_desc, ring));
  EXPECT_EQ(PoolN(nb_tx_desc, 256), PoolN(nb_tx_desc, nb_tx_desc));
}

/* MTL_FLAG_TX_MONO_POOL: the port pool of 2 TX queues of 512 has 4095 mbufs, the RTCP
 * rings of two zero-copy sessions on a shared queue keep 2 x 2 x 1024 */
TEST(St20TxRtcpMonoPoolTest, TwoSessionsWithTheDefaultRingGoOn) {
  constexpr uint64_t kStepNs = 1000;
  constexpr int kSteps = 100000; /* 5 periods of 59.94 fps */
  ut_txv_pipe_case c = {};
  c.width = 1280;
  c.height = 720;
  c.frames_cnt = 3;
  c.num_port = 1;
  c.nb_tx_desc[0] = 512;
  c.free_thresh = 32;
  c.shared_txq = true;
  c.rtcp_ring = kDefaultRtcpBuffer;

  ut_dev_ctx* dev = ut_dev_create_ctx();
  ASSERT_NE(dev, nullptr);
  unsigned int elements = ut_dev_tx_sys_pool_elements(dev, 2, 512, true);
  ut_dev_destroy_ctx(dev);
  ASSERT_EQ(ut_txv_init(), 0);
  ut_txv_ctx* ctx[2] = {ut_txv_create(), ut_txv_create()};
  c.mono_pool = ut_txv_mono_pool_create(ctx[0], elements);
  ASSERT_NE(c.mono_pool, nullptr);
  for (ut_txv_ctx* s : ctx) {
    ASSERT_EQ(ut_txv_pipe_setup(s, &c), 0);
    ut_txv_pipe_mark(s);
  }

  for (int i = 0; i < kSteps; i++)
    for (ut_txv_ctx* s : ctx) ut_txv_pipe_run(s, kStepNs, kStepNs);

  for (ut_txv_ctx* s : ctx) {
    EXPECT_EQ(ut_txv_pipe_first_alloc_fail(s), 0u);
    EXPECT_GE(ut_txv_pipe_accepted(s, 0), 4u * ut_txv_pipe_total_pkts(s));
    EXPECT_EQ(ut_txv_pipe_teardown(s), 0);
  }
  ut_txv_mono_pool_free(c.mono_pool);
  for (ut_txv_ctx* s : ctx) ut_txv_destroy(s);
}

INSTANTIATE_TEST_SUITE_P(NbTxDesc, St20TxRtcpPoolTest, ::testing::Values(512, 2048));

}  // namespace
