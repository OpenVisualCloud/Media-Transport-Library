/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20_tx_update_destination() on the production builder and transmitter of a
 * redundant 1080p59.94 session: the destinations of a call change together, each port
 * to the MAC of its own, and both ports send while ARP waits for a new one.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxUpdateDestPipe*'
 */

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <ostream>

#include "common/ut_tx_ring.h"
#include "session/st20_tx_harness.h"

namespace {

constexpr int kP = 0;
constexpr int kR = 1;
constexpr uint16_t kNbDesc = 512;
constexpr uint64_t kStepNs = 1000;
constexpr uint64_t kFrameNs = 16683333;
/* mid-frame */
constexpr uint64_t kStartNs = 58000000;
constexpr uint64_t kRunNs = 6 * kFrameNs;
constexpr int kRunFrames = 6;
constexpr uint64_t kHangNs = 1000000000;
/* a descriptor at 10 Gb/s; a pkt is a header and a payload one */
constexpr uint64_t kWireNs = 550;
constexpr uint8_t kGroup[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{239, 1, 1, 1},
                                                                   {239, 1, 1, 2}};
constexpr uint8_t kNewGroup[MTL_IP_ADDR_LEN] = {239, 9, 9, 9};
constexpr uint32_t kGroupPU32 = 0xEF010101;
using Mac = std::array<uint8_t, 6>;
constexpr Mac kGroupMacP = {0x01, 0x00, 0x5e, 0x01, 0x01, 0x01};
constexpr Mac kNewGroupMac = {0x01, 0x00, 0x5e, 0x09, 0x09, 0x09};
/* not on the /24 of the port, which has no gateway */
constexpr uint8_t kNoRoute[MTL_IP_ADDR_LEN] = {10, 0, 0, 1};
/* on the /24 of the port; its ARP reply takes kArpNs, or never comes */
constexpr uint8_t kUnicast[MTL_IP_ADDR_LEN] = {192, 168, 0, 2};
constexpr uint64_t kArpNs = 3 * kFrameNs;

struct PipeCase {
  const char* name;
  bool reclaim;
  bool igc;
  bool ptp;
};

void PrintTo(const PipeCase& c, std::ostream* os) {
  *os << c.name;
}

class St20TxUpdateDestPipeTest : public ::testing::TestWithParam<PipeCase> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
    ut_txv_pipe_case c = {};
    c.width = 1920;
    c.height = 1080;
    c.frames_cnt = 4;
    c.num_port = 2;
    c.ring_mode = UT_TXR_FREE_ON_CLEANUP;
    c.free_thresh = 32;
    c.wire_ns = kWireNs;
    c.nb_tx_desc[kP] = c.nb_tx_desc[kR] = kNbDesc;
    c.in_order = true;
    c.reclaim = GetParam().reclaim;
    c.igc = GetParam().igc;
    c.ptp = GetParam().ptp;
    ASSERT_EQ(ut_txv_pipe_setup(ctx_, &c), 0);
    ASSERT_EQ(ut_txv_pipe_direct_chain(ctx_), GetParam().igc);
    ut_txv_zc_set_hang_ns(ctx_, kHangNs);
    ut_txv_pipe_run(ctx_, kStartNs, kStepNs);
  }
  void TearDown() override {
    EXPECT_EQ(ut_txv_pipe_teardown(ctx_), 0);
    ut_txv_destroy(ctx_);
  }
  /* each port to its group, or to new_r for R */
  int Update(const uint8_t* new_r = nullptr) {
    struct st_tx_dest_info dst = {};
    memcpy(dst.dip_addr[kP], kGroup[kP], MTL_IP_ADDR_LEN);
    memcpy(dst.dip_addr[kR], new_r ? new_r : kGroup[kR], MTL_IP_ADDR_LEN);
    return ut_txv_pipe_update_dest(ctx_, &dst);
  }
  void Run(uint64_t ns = kRunNs) {
    ut_txv_pipe_mark(ctx_);
    ut_txv_pipe_run(ctx_, ns, kStepNs);
  }
  uint64_t Pkts(int frames) {
    return static_cast<uint64_t>(frames) * ut_txv_pipe_total_pkts(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

/* the destinations of a call change together: one that fails at R leaves P as it was */
TEST_P(St20TxUpdateDestPipeTest, UpdateThatFailsAtRLeavesTheDestinationOfP) {
  ASSERT_EQ(Update(), 0);
  Run();
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kNewGroup, MTL_IP_ADDR_LEN);
  memcpy(dst.dip_addr[kR], kNoRoute, MTL_IP_ADDR_LEN);
  ASSERT_LT(ut_txv_pipe_update_dest(ctx_, &dst), 0);
  ut_txv_pipe_expect_dip(ctx_, kP, kGroupPU32);

  Run();

  EXPECT_EQ(ut_txv_pipe_to_other_dip(ctx_, kP), 0u);
  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kP), Pkts(kRunFrames - 1));
}

/* each port sends to the MAC of its own destination */
TEST_P(St20TxUpdateDestPipeTest, UpdateSendsEachPortToTheMacOfItsDestination) {
  ASSERT_EQ(Update(), 0);
  Run();
  ASSERT_EQ(Update(kNewGroup), 0);

  Run();

  Mac mac_p, mac_r;
  ut_txv_pipe_last_dmac(ctx_, kP, mac_p.data());
  ut_txv_pipe_last_dmac(ctx_, kR, mac_r.data());
  EXPECT_EQ(mac_p, kGroupMacP);
  EXPECT_EQ(mac_r, kNewGroupMac);
}

/* the ports send on while ARP waits for the new destination of one */
TEST_P(St20TxUpdateDestPipeTest, BothPortsSendWhileArpWaitsForANewDestination) {
  ASSERT_EQ(Update(), 0);
  Run();
  ut_txv_pipe_arp_wait(ctx_, kUnicast, kArpNs, kStepNs, false);
  struct st_tx_dest_info dst = {};
  memcpy(dst.dip_addr[kP], kUnicast, MTL_IP_ADDR_LEN);
  memcpy(dst.dip_addr[kR], kGroup[kR], MTL_IP_ADDR_LEN);
  ut_txv_pipe_mark(ctx_);

  ASSERT_LT(ut_txv_pipe_update_dest(ctx_, &dst), 0);

  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kP), Pkts(2));
  EXPECT_GE(ut_txv_pipe_accepted(ctx_, kR), Pkts(2));
}

INSTANTIATE_TEST_SUITE_P(Sessions, St20TxUpdateDestPipeTest,
                         ::testing::Values(PipeCase{"Tsc", false, false, false},
                                           PipeCase{"Reclaim", true, false, false},
                                           PipeCase{"DirectChain", false, true, false},
                                           PipeCase{"Ptp", false, false, true}),
                         [](const ::testing::TestParamInfo<PipeCase>& info) {
                           return info.param.name;
                         });

}  // namespace
