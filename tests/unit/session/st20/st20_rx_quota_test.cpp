/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * How many 1080p59 ST20 RX frame or slice sessions without a DMA dev the default
 * scheduler quota holds: the quota over what each charges. A frame session packs denser
 * when each of its ports fits its RX ring to the L3, the mbufs of a 1024 ring on every
 * RX queue of its socket fit the whole L3, and its ring has 512 to 1024 descriptors;
 * for ST 2022-7 both ports.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St20RxQuotaTest*'
 */

#include <gtest/gtest.h>

#include "dev/mt_dev_harness.h"
#include "session/st20_harness.h"

namespace {

struct Port {
  uint16_t nb_rx_desc;
  bool l3_fit = true;      /* ice/iavf with dedicated rx queues and cpus */
  uint32_t l3_desc = 1024; /* a 1024 ring of each rx queue of the socket fills the L3 */
};

/* a 2022-7 session charges a 1080p59 bandwidth on each of its two ports */
int PerSch(enum st20_type type, Port p, Port r = Port{0, false}) {
  int num_port = r.nb_rx_desc ? 2 : 1;
  int bandwidth = static_cast<int>(st20_1080p59_yuv422_10bit_bandwidth_mps());
  int sch_quota = ut20_quota_tx1080p_per_sch() * bandwidth; /* dev_sch_init() */
  ut20_rx_port rp{p.nb_rx_desc, p.l3_fit, p.l3_desc};
  ut20_rx_port rr{r.nb_rx_desc, r.l3_fit, r.l3_desc};
  return sch_quota / ut20_rx_quota_mbs_wo_dma(type, &rp, r.nb_rx_desc ? &rr : nullptr,
                                              num_port * bandwidth);
}

TEST(St20RxQuotaTest, FrameSessionsOnA1024RingPack11) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{1024}), 11);
}

TEST(St20RxQuotaTest, FrameSessionsOnA512RingPack11) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{512}), 11);
}

TEST(St20RxQuotaTest, FrameSessionsOnA511RingPack8) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{511}), 8);
}

TEST(St20RxQuotaTest, FrameSessionsOnA256RingPack8) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{256}), 8);
}

TEST(St20RxQuotaTest, FrameSessionsWhereA1024RingOverfillsTheL3Pack8) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{1024, true, 1023}), 8);
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{512, true, 1023}), 8);
}

TEST(St20RxQuotaTest, FrameSessionsOnA1025RingPack8) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{1025}), 8);
}

/* 144 x 1080p59.94 at 11 a core collapsed on 14 cores with 2048 rings */
TEST(St20RxQuotaTest, FrameSessionsOnA2048RingPack8) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{2048}), 8);
}

/* iavf with HW RX timestamps raises a 1024 ring to 1056 */
TEST(St20RxQuotaTest, FrameSessionsOnAnIavfTimestampRingPack8) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{1056}), 8);
}

/* other drivers, MTL_FLAG_TASKLET_THREAD, a shared RX queue or RSS: see
 * MtDevRxDescDefaultL3Test for which ports fit the L3 */
TEST(St20RxQuotaTest, FrameSessionsOnAUser512RingOutsideTheL3FitPack8) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{512, false}), 8);
}

TEST(St20RxQuotaTest, RedundantFrameSessionsOnTwoShallowRingsPack5) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{512}, Port{1024}), 5);
}

TEST(St20RxQuotaTest, RedundantFrameSessionsWithADeepRingPack4) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{1024}, Port{2048}), 4);
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{2048}, Port{512}), 4);
}

TEST(St20RxQuotaTest, RedundantFrameSessionsWithAPortOutsideTheL3FitPack4) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{512}, Port{512, false}), 4);
}

TEST(St20RxQuotaTest, RedundantFrameSessionsWithA256RingPack4) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{1024}, Port{256}), 4);
}

TEST(St20RxQuotaTest, RedundantFrameSessionsWithAnOverfilledL3Pack4) {
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, Port{1024}, Port{1024, true, 1023}), 4);
}

TEST(St20RxQuotaTest, SliceSessionsPack8OnAnyRing) {
  EXPECT_EQ(PerSch(ST20_TYPE_SLICE_LEVEL, Port{512}), 8);
  EXPECT_EQ(PerSch(ST20_TYPE_SLICE_LEVEL, Port{2048}), 8);
}

struct HostCase {
  const char* name;
  uint64_t l3_size;
  uint16_t rx_queues;  /* of the socket, a CNI and a PTP one included */
  uint16_t nb_rx_desc; /* the user's, 0 for the default */
  bool guest;
  int per_sch;
};

class St20RxQuotaHostTest : public testing::TestWithParam<HostCase> {};

/* an ice port, configured as dev_config_port() does, alone on its socket */
TEST_P(St20RxQuotaHostTest, FrameSessionsPack11WhereA1024RingFitsTheWholeL3) {
  const HostCase& c = GetParam();
  ut_dev_ctx* ctx = ut_dev_create_ctx();
  ASSERT_NE(ctx, nullptr);
  ut_dev_set_rx_port(ctx, MTL_PORT_P, 0, c.rx_queues - 2);
  ut_dev_set_l3_size(ctx, 0, c.l3_size);
  if (c.guest) ut_dev_set_hypervisor(ctx, RTE_HYPERVISOR_KVM);
  int l3_fit = ut_dev_config_port_rx_l3_fit(ctx, "net_ice", c.nb_rx_desc);
  Port p{ut_dev_nb_rx_desc(ctx), l3_fit == 1, ut_dev_rx_l3_desc(ctx)};
  ut_dev_destroy_ctx(ctx);
  ASSERT_GE(l3_fit, 0);
  EXPECT_EQ(PerSch(ST20_TYPE_FRAME_LEVEL, p), c.per_sch);
}

/* a 6767P with 4 ports, an SNC2 node of it, one 8480+ port, and hosts whose L3 a
 * 1024 ring overfills */
INSTANTIATE_TEST_SUITE_P(
    Hosts, St20RxQuotaHostTest,
    testing::Values(
        HostCase{"Xeon6767POn164Queues", 336ull << 20, 164, 0, false, 11},
        HostCase{"Xeon6767PSnc2NodeOn65Queues", 168ull << 20, 65, 0, false, 11},
        HostCase{"Xeon8480PlusOn39Queues", 105ull << 20, 39, 0, false, 11},
        HostCase{"Xeon8480PlusOn39QueuesUser512", 105ull << 20, 39, 512, false, 11},
        HostCase{"Xeon8358On36Queues", 48ull << 20, 36, 0, false, 8},
        HostCase{"Xeon8480PlusOn82Queues", 105ull << 20, 82, 0, false, 8},
        HostCase{"Xeon8480PlusOn39QueuesUser256", 105ull << 20, 39, 256, false, 8},
        HostCase{"GuestOn39QueuesOf105MiB", 105ull << 20, 39, 0, true, 8}),
    [](const testing::TestParamInfo<HostCase>& info) { return info.param.name; });

/* A session that gets no DMA dev tops its charge up to its no-DMA quota, past the limit
 * when that charge is its scheduler's only one, as a first request is, so the next
 * session goes to another scheduler. Its with-DMA charge is not its top-up. */
class St20RxQuotaTopUpTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ASSERT_EQ(0, ut20_rx_create_pair(&r_));
    ASSERT_GT(r_.wo_dma_quota_mbs[0], r_.limit_mbs);
    ASSERT_NE(r_.dma_quota_mbs[0], r_.wo_dma_quota_mbs[0] - r_.dma_quota_mbs[0]);
  }
  void TearDown() override {
    for (int i = 0; i < 2; i++) {
      EXPECT_EQ(0, r_.freed_quota_mbs[i]) << "scheduler " << i;
      EXPECT_EQ(0, r_.freed_refs[i]) << "scheduler " << i;
    }
  }
  ut20_rx_pair r_ = {};
};

TEST_F(St20RxQuotaTopUpTest, ASessionAloneTopsUpPastTheLimit) {
  EXPECT_EQ(0, r_.sch[0]);
  EXPECT_EQ(r_.wo_dma_quota_mbs[0], r_.quota_mbs[0]);
}

TEST_F(St20RxQuotaTopUpTest, TheNextSessionGoesToAnotherScheduler) {
  EXPECT_NE(r_.sch[0], r_.sch[1]);
  EXPECT_EQ(r_.wo_dma_quota_mbs[1], r_.quota_mbs[1]);
}

}  // namespace
