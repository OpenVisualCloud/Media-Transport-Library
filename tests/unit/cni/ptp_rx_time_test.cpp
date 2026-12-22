/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='CniPtpRxTime*'
 */

#include <gtest/gtest.h>

#include <vector>

#include "cni/mt_cni_harness.h"
#include "ptp/ptp_harness.h"

namespace {

using Frame = std::vector<uint8_t>;

constexpr uint64_t kStampNs = 1797340059851030528ull;
constexpr uint64_t kApiNs = 1797340055556063232ull;
constexpr uint8_t kAnnounce = 0x0b;
constexpr uint8_t kSync = 0x00;

void Put16(Frame& f, uint16_t v) {
  f.push_back(v >> 8);
  f.push_back(v & 0xff);
}

Frame Eth(uint16_t ether_type) {
  Frame f = {0x01, 0x1b, 0x19, 0, 0, 0, 0x02, 0, 0, 0, 0, 0x01};
  Put16(f, ether_type);
  return f;
}

/* A PTPv2 message of the master whose source port identity is all zero. */
Frame Ptp(uint8_t message_type, uint8_t len) {
  Frame m(len, 0);
  m[0] = message_type;
  m[1] = 2;
  m[3] = len;
  return m;
}

/* A UDPv4 frame from 10.0.0.1 to 224.0.1.129 between udp_port and udp_port. */
Frame Udp(uint16_t udp_port, const Frame& payload) {
  Frame f = Eth(0x0800);
  const Frame ip = {0x45, 0, 0,  0, 0, 0, 0x40, 0, 64, 17,
                    0,    0, 10, 0, 0, 1, 224,  0, 1,  129};
  f.insert(f.end(), ip.begin(), ip.end());
  Put16(f, udp_port);
  Put16(f, udp_port);
  Put16(f, 8 + payload.size());
  Put16(f, 0);
  f.insert(f.end(), payload.begin(), payload.end());
  return f;
}

Frame L2(const Frame& payload) {
  Frame f = Eth(0x88f7);
  f.insert(f.end(), payload.begin(), payload.end());
  return f;
}

class CniPtpRxTimeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ctx_ = ut_cni_create();
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ut_cni_set_ptp_rx_timestamp(ctx_), 0);
    ut_ptp_set_raw_time(kStampNs + 20 * 1000); /* the PHC 20 us after the sync */
    ut_ptp_set_read_rx_ns(kApiNs);
    ut_ptp_set_read_time_ret(0);
    ut_ptp_set_read_rx_ret(0);
  }
  void TearDown() override {
    ut_cni_destroy(ctx_);
    ut_ptp_set_raw_time(0);
    ut_ptp_set_read_rx_ns(0);
  }
  void Rx(const Frame& f, uint64_t stamp_ns) {
    ut_cni_rx_stamped(ctx_, f.data(), f.size(), stamp_ns);
  }

  ut_cni_ctx* ctx_ = nullptr;
};

/* ice latches no timesync RX stamp for an L4 sync: t2 comes only from the mbuf. */
TEST_F(CniPtpRxTimeTest, L4SyncTakesT2FromTheMbufStamp) {
  Rx(Udp(320, Ptp(kAnnounce, 64)), 0);
  ASSERT_TRUE(ut_cni_ptp_master_set(ctx_));
  Rx(Udp(319, Ptp(kSync, 44)), kStampNs - (8ull << 32));
  EXPECT_EQ(ut_cni_ptp_t2(ctx_), kStampNs);
}

TEST_F(CniPtpRxTimeTest, L2SyncTakesT2FromTheMbufStamp) {
  Rx(L2(Ptp(kAnnounce, 64)), 0);
  ASSERT_TRUE(ut_cni_ptp_master_set(ctx_));
  Rx(L2(Ptp(kSync, 44)), kStampNs);
  EXPECT_EQ(ut_cni_ptp_t2(ctx_), kStampNs);
}

}  // namespace
