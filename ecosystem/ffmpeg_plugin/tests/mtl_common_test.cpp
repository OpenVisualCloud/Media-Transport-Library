/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <climits>
#include <cstddef>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "mtl_common_harness.h"
#define MTL_FFMPEG_UNIT_TEST
extern "C" {
#include "../mtl_common.h"
}

static timespec g_clock_time;
static clockid_t g_clock_id;
static int g_clock_result;

int ut_ffmpeg_clock_gettime(clockid_t clock_id, struct timespec* ts) {
  g_clock_id = clock_id;
  if (g_clock_result) return g_clock_result;
  *ts = g_clock_time;
  return 0;
}

struct FfmpegOptionContext {
  StDevArgs devArgs;
  StTxSessionPortArgs portArgs;
};

struct FfmpegRxOptionContext {
  StDevArgs devArgs;
  StRxSessionPortArgs portArgs;
};

static constexpr int kEncodingOptionFlag = UT_FFMPEG_ENC_FLAG;
static const AVOption* const kTxOptions = ut_ffmpeg_tx_options;

static constexpr int kDecodingOptionFlag = UT_FFMPEG_DEC_FLAG;
static const AVOption* const kRxOptions = ut_ffmpeg_rx_options;

class FfmpegMtlCommonTest : public testing::Test {
 protected:
  void SetUp() override {
    ut_ffmpeg_reset();
    g_clock_time = {};
    g_clock_id = CLOCK_REALTIME;
    g_clock_result = 0;
  }
};

TEST_F(FfmpegMtlCommonTest, SparsePortsCompactWithPairedAddressesAndQueues) {
  StDevArgs args = {};
  args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  args.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.1");
  args.tx_queues_cnt[MTL_PORT_P] = 11;
  args.rx_queues_cnt[MTL_PORT_P] = 12;
  args.port[MTL_PORT_4] = const_cast<char*>("0000:04:00.0");
  args.sip[MTL_PORT_4] = const_cast<char*>("198.51.100.4");
  args.tx_queues_cnt[MTL_PORT_4] = 41;
  args.rx_queues_cnt[MTL_PORT_4] = 42;
  args.port[MTL_PORT_7] = const_cast<char*>("0000:07:00.0");
  args.sip[MTL_PORT_7] = const_cast<char*>("203.0.113.7");
  args.tx_queues_cnt[MTL_PORT_7] = 71;
  args.rx_queues_cnt[MTL_PORT_7] = 72;

  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  ASSERT_EQ(params->num_ports, 3);
  EXPECT_STREQ(params->port[0], "0000:01:00.0");
  EXPECT_STREQ(params->port[1], "0000:04:00.0");
  EXPECT_STREQ(params->port[2], "0000:07:00.0");
  EXPECT_EQ(params->tx_queues_cnt[0], 11);
  EXPECT_EQ(params->rx_queues_cnt[0], 12);
  EXPECT_EQ(params->tx_queues_cnt[1], 41);
  EXPECT_EQ(params->rx_queues_cnt[1], 42);
  EXPECT_EQ(params->tx_queues_cnt[2], 71);
  EXPECT_EQ(params->rx_queues_cnt[2], 72);
  EXPECT_EQ(params->sip_addr[1][0], 198);
  EXPECT_EQ(params->sip_addr[1][3], 4);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, PrimaryAndPort7CompactWithPairedValues) {
  StDevArgs args = {};
  args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  args.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.1");
  args.tx_queues_cnt[MTL_PORT_P] = 11;
  args.rx_queues_cnt[MTL_PORT_P] = 12;
  args.port[MTL_PORT_7] = const_cast<char*>("0000:07:00.0");
  args.sip[MTL_PORT_7] = const_cast<char*>("203.0.113.7");
  args.tx_queues_cnt[MTL_PORT_7] = 71;
  args.rx_queues_cnt[MTL_PORT_7] = 72;

  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 1);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  ASSERT_EQ(params->num_ports, 2);
  EXPECT_STREQ(params->port[0], "0000:01:00.0");
  EXPECT_EQ(params->sip_addr[0][0], 192);
  EXPECT_EQ(params->sip_addr[0][1], 0);
  EXPECT_EQ(params->sip_addr[0][2], 2);
  EXPECT_EQ(params->sip_addr[0][3], 1);
  EXPECT_EQ(params->tx_queues_cnt[0], 11);
  EXPECT_EQ(params->rx_queues_cnt[0], 12);
  EXPECT_STREQ(params->port[1], "0000:07:00.0");
  EXPECT_EQ(params->sip_addr[1][0], 203);
  EXPECT_EQ(params->sip_addr[1][1], 0);
  EXPECT_EQ(params->sip_addr[1][2], 113);
  EXPECT_EQ(params->sip_addr[1][3], 7);
  EXPECT_EQ(params->tx_queues_cnt[1], 71);
  EXPECT_EQ(params->rx_queues_cnt[1], 72);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, TxSessionPrimaryAndPort7CompactWithPairedValues) {
  StDevArgs dev_args = {};
  dev_args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  dev_args.port[MTL_PORT_7] = const_cast<char*>("0000:07:00.0");
  StTxSessionPortArgs args = {};
  args.dip[MTL_SESSION_PORT_P] = const_cast<char*>("239.1.1.1");
  args.dip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.7");
  args.udp_port = 20000;
  args.payload_type = 112;
  st_tx_port port = {};

  ASSERT_EQ(port.num_port, 0);
  ASSERT_EQ(port.port[MTL_SESSION_PORT_P][0], '\0');
  ASSERT_EQ(ut_ffmpeg_parse_tx_port(&dev_args, &args, &port), 0);
  ASSERT_EQ(port.num_port, 2);
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_P], "0000:01:00.0");
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_R], "0000:07:00.0");
  EXPECT_EQ(port.dip_addr[MTL_SESSION_PORT_P][0], 239);
  EXPECT_EQ(port.dip_addr[MTL_SESSION_PORT_P][1], 1);
  EXPECT_EQ(port.dip_addr[MTL_SESSION_PORT_P][2], 1);
  EXPECT_EQ(port.dip_addr[MTL_SESSION_PORT_P][3], 1);
  EXPECT_EQ(port.dip_addr[MTL_SESSION_PORT_R][0], 239);
  EXPECT_EQ(port.dip_addr[MTL_SESSION_PORT_R][1], 1);
  EXPECT_EQ(port.dip_addr[MTL_SESSION_PORT_R][2], 1);
  EXPECT_EQ(port.dip_addr[MTL_SESSION_PORT_R][3], 7);
  EXPECT_EQ(port.udp_port[MTL_SESSION_PORT_P], 20000);
  EXPECT_EQ(port.udp_port[MTL_SESSION_PORT_R], 20000);
  EXPECT_EQ(port.payload_type, 112);
}

TEST_F(FfmpegMtlCommonTest, RxSessionPrimaryAndPort7CompactWithPairedValues) {
  StDevArgs dev_args = {};
  dev_args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  dev_args.port[MTL_PORT_7] = const_cast<char*>("0000:07:00.0");
  StRxSessionPortArgs args = {};
  args.sip[MTL_SESSION_PORT_P] = const_cast<char*>("239.1.1.1");
  args.sip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.7");
  args.udp_port = 20000;
  args.payload_type = 112;
  st_rx_port port = {};

  ASSERT_EQ(port.num_port, 0);
  ASSERT_EQ(port.port[MTL_SESSION_PORT_P][0], '\0');
  ASSERT_EQ(ut_ffmpeg_parse_rx_port(&dev_args, &args, &port), 0);
  ASSERT_EQ(port.num_port, 2);
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_P], "0000:01:00.0");
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_R], "0000:07:00.0");
  EXPECT_EQ(port.ip_addr[MTL_SESSION_PORT_P][0], 239);
  EXPECT_EQ(port.ip_addr[MTL_SESSION_PORT_P][1], 1);
  EXPECT_EQ(port.ip_addr[MTL_SESSION_PORT_P][2], 1);
  EXPECT_EQ(port.ip_addr[MTL_SESSION_PORT_P][3], 1);
  EXPECT_EQ(port.ip_addr[MTL_SESSION_PORT_R][0], 239);
  EXPECT_EQ(port.ip_addr[MTL_SESSION_PORT_R][1], 1);
  EXPECT_EQ(port.ip_addr[MTL_SESSION_PORT_R][2], 1);
  EXPECT_EQ(port.ip_addr[MTL_SESSION_PORT_R][3], 7);
  EXPECT_EQ(port.udp_port[MTL_SESSION_PORT_P], 20000);
  EXPECT_EQ(port.udp_port[MTL_SESSION_PORT_R], 20000);
  EXPECT_EQ(port.payload_type, 112);
}

TEST_F(FfmpegMtlCommonTest, SessionSecondPortOverridesCompactedDevicePort) {
  StDevArgs dev_args = {};
  dev_args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  dev_args.port[MTL_PORT_4] = const_cast<char*>("0000:04:00.0");
  dev_args.port[MTL_PORT_7] = const_cast<char*>("0000:07:00.0");
  StTxSessionPortArgs args = {};
  args.port[MTL_SESSION_PORT_R] = const_cast<char*>("0000:07:00.0");
  args.dip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  st_tx_port port = {};

  ASSERT_EQ(port.num_port, 0);
  ASSERT_EQ(port.port[MTL_SESSION_PORT_P][0], '\0');
  ASSERT_EQ(ut_ffmpeg_parse_tx_port(&dev_args, &args, &port), 0);
  ASSERT_EQ(port.num_port, 2);
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_P], "0000:01:00.0");
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_R], "0000:07:00.0");
}

TEST_F(FfmpegMtlCommonTest, LonePort7CompactsToSessionPrimary) {
  StDevArgs dev_args = {};
  dev_args.port[MTL_PORT_7] = const_cast<char*>("0000:07:00.0");
  StTxSessionPortArgs args = {};
  st_tx_port port = {};

  ASSERT_EQ(port.num_port, 0);
  ASSERT_EQ(port.port[MTL_SESSION_PORT_P][0], '\0');
  ASSERT_EQ(ut_ffmpeg_parse_tx_port(&dev_args, &args, &port), 0);
  ASSERT_EQ(port.num_port, 1);
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_P], "0000:07:00.0");
}

TEST_F(FfmpegMtlCommonTest, RxSessionRejectsExplicitPortsWithNoLoadedPort) {
  StDevArgs dev_args = {};
  StRxSessionPortArgs rx_args = {};
  rx_args.port[MTL_SESSION_PORT_P] = const_cast<char*>("kernel:eth0");
  rx_args.port[MTL_SESSION_PORT_R] = const_cast<char*>("kernel:eth1");
  rx_args.sip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  st_rx_port rx_port = {};

  EXPECT_EQ(ut_ffmpeg_parse_rx_port(&dev_args, &rx_args, &rx_port), AVERROR(EINVAL));
}

TEST_F(FfmpegMtlCommonTest, TxSessionRejectsInvalidDestinationIp) {
  StDevArgs dev_args = {};
  dev_args.port[MTL_PORT_P] = const_cast<char*>("kernel:eth0");
  StTxSessionPortArgs args = {};
  args.port[MTL_SESSION_PORT_P] = const_cast<char*>("kernel:eth0");
  args.dip[MTL_SESSION_PORT_P] = const_cast<char*>("239.1.1.999");
  st_tx_port port = {};

  ASSERT_EQ(port.num_port, 0);
  ASSERT_EQ(port.port[MTL_SESSION_PORT_P][0], '\0');
  EXPECT_EQ(ut_ffmpeg_parse_tx_port(&dev_args, &args, &port), AVERROR(EINVAL));
}

TEST_F(FfmpegMtlCommonTest, RxSessionRejectsInvalidSourceIp) {
  StDevArgs dev_args = {};
  StRxSessionPortArgs args = {};
  args.port[MTL_SESSION_PORT_P] = const_cast<char*>("kernel:eth0");
  args.sip[MTL_SESSION_PORT_P] = const_cast<char*>("239.1.1.999");
  st_rx_port port = {};

  ASSERT_EQ(port.num_port, 0);
  ASSERT_EQ(port.port[MTL_SESSION_PORT_P][0], '\0');
  EXPECT_EQ(ut_ffmpeg_parse_rx_port(&dev_args, &args, &port), AVERROR(EINVAL));
}

TEST_F(FfmpegMtlCommonTest, TxSessionValidatesUdpAndPayloadBoundaries) {
  struct ValidationCase {
    int udp_port;
    int payload_type;
    int expected;
  } cases[] = {
      {0, 0, 0},
      {0xFFFF, 0x7F, 0},
      {-1, 0, AVERROR(EINVAL)},
      {0x10000, 0, AVERROR(EINVAL)},
      {0, -1, AVERROR(EINVAL)},
      {0, 0x80, AVERROR(EINVAL)},
  };
  StDevArgs dev_args = {};
  dev_args.port[MTL_PORT_P] = const_cast<char*>("kernel:eth0");

  for (const ValidationCase& test : cases) {
    SCOPED_TRACE(testing::Message()
                 << "udp=" << test.udp_port << " payload=" << test.payload_type);
    StTxSessionPortArgs args = {};
    args.port[MTL_SESSION_PORT_P] = const_cast<char*>("kernel:eth0");
    args.udp_port = test.udp_port;
    args.payload_type = test.payload_type;
    st_tx_port port = {};

    ASSERT_EQ(port.num_port, 0);
    ASSERT_EQ(port.port[MTL_SESSION_PORT_P][0], '\0');
    EXPECT_EQ(ut_ffmpeg_parse_tx_port(&dev_args, &args, &port), test.expected);
  }
}

TEST_F(FfmpegMtlCommonTest, RxSessionValidatesUdpAndPayloadBoundaries) {
  struct ValidationCase {
    int udp_port;
    int payload_type;
    int expected;
  } cases[] = {
      {0, 0, 0},
      {0xFFFF, 0x7F, 0},
      {-1, 0, AVERROR(EINVAL)},
      {0x10000, 0, AVERROR(EINVAL)},
      {0, -1, AVERROR(EINVAL)},
      {0, 0x80, AVERROR(EINVAL)},
  };
  StDevArgs dev_args = {};
  dev_args.port[MTL_PORT_P] = const_cast<char*>("kernel:eth0");

  for (const ValidationCase& test : cases) {
    SCOPED_TRACE(testing::Message()
                 << "udp=" << test.udp_port << " payload=" << test.payload_type);
    StRxSessionPortArgs args = {};
    args.port[MTL_SESSION_PORT_P] = const_cast<char*>("kernel:eth0");
    args.udp_port = test.udp_port;
    args.payload_type = test.payload_type;
    st_rx_port port = {};

    ASSERT_EQ(port.num_port, 0);
    ASSERT_EQ(port.port[MTL_SESSION_PORT_P][0], '\0');
    EXPECT_EQ(ut_ffmpeg_parse_rx_port(&dev_args, &args, &port), test.expected);
  }
}

TEST_F(FfmpegMtlCommonTest, AllEightSourceIndexesReachMtlInit) {
  StDevArgs args = {};
  char ports[MTL_PORT_MAX][16];
  for (int i = 0; i < MTL_PORT_MAX; i++) {
    snprintf(ports[i], sizeof(ports[i]), "0000:%02x:00.0", i);
    args.port[i] = ports[i];
    args.tx_queues_cnt[i] = 100 + i;
    args.rx_queues_cnt[i] = 200 + i;
  }

  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  ASSERT_EQ(params->num_ports, MTL_PORT_MAX);
  EXPECT_STREQ(params->port[MTL_PORT_7], ports[MTL_PORT_7]);
  EXPECT_EQ(params->tx_queues_cnt[MTL_PORT_7], 100 + MTL_PORT_7);
  EXPECT_EQ(params->rx_queues_cnt[MTL_PORT_7], 200 + MTL_PORT_7);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, P2ThroughP7OptionsTargetMatchingSourceIndexes) {
  for (int source = MTL_PORT_2; source <= MTL_PORT_7; source++) {
    char option_name[32];
    const AVOption* port_option = nullptr;
    snprintf(option_name, sizeof(option_name), "p%d_port", source);
    for (size_t i = 0; i < ut_ffmpeg_tx_options_cnt; i++) {
      if (!strcmp(kTxOptions[i].name, option_name)) port_option = &kTxOptions[i];
    }
    ASSERT_NE(port_option, nullptr) << option_name;
    EXPECT_EQ(port_option->offset,
              static_cast<int>(offsetof(FfmpegOptionContext, devArgs.port) +
                               source * sizeof(char*)));

    snprintf(option_name, sizeof(option_name), "p%d_sip", source);
    const AVOption* sip_option = nullptr;
    for (size_t i = 0; i < ut_ffmpeg_tx_options_cnt; i++) {
      if (!strcmp(kTxOptions[i].name, option_name)) sip_option = &kTxOptions[i];
    }
    ASSERT_NE(sip_option, nullptr) << option_name;
    EXPECT_EQ(sip_option->offset,
              static_cast<int>(offsetof(FfmpegOptionContext, devArgs.sip) +
                               source * sizeof(char*)));

    snprintf(option_name, sizeof(option_name), "p%d_tx_queues", source);
    const AVOption* tx_option = nullptr;
    for (size_t i = 0; i < ut_ffmpeg_tx_options_cnt; i++) {
      if (!strcmp(kTxOptions[i].name, option_name)) tx_option = &kTxOptions[i];
    }
    ASSERT_NE(tx_option, nullptr) << option_name;
    EXPECT_EQ(tx_option->offset,
              static_cast<int>(offsetof(FfmpegOptionContext, devArgs.tx_queues_cnt) +
                               source * sizeof(int)));

    snprintf(option_name, sizeof(option_name), "p%d_rx_queues", source);
    const AVOption* rx_option = nullptr;
    for (size_t i = 0; i < ut_ffmpeg_tx_options_cnt; i++) {
      if (!strcmp(kTxOptions[i].name, option_name)) rx_option = &kTxOptions[i];
    }
    ASSERT_NE(rx_option, nullptr) << option_name;
    EXPECT_EQ(rx_option->offset,
              static_cast<int>(offsetof(FfmpegOptionContext, devArgs.rx_queues_cnt) +
                               source * sizeof(int)));
  }
}

TEST_F(FfmpegMtlCommonTest, PrimaryAndRedundantPortsPreservePairing) {
  StDevArgs args = {};
  args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  args.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.1");
  args.tx_queues_cnt[MTL_PORT_P] = 11;
  args.rx_queues_cnt[MTL_PORT_P] = 12;
  args.port[MTL_PORT_R] = const_cast<char*>("0000:02:00.0");
  args.sip[MTL_PORT_R] = const_cast<char*>("198.51.100.2");
  args.tx_queues_cnt[MTL_PORT_R] = 21;
  args.rx_queues_cnt[MTL_PORT_R] = 22;

  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  ASSERT_EQ(params->num_ports, 2);
  EXPECT_STREQ(params->port[MTL_PORT_P], "0000:01:00.0");
  EXPECT_STREQ(params->port[MTL_PORT_R], "0000:02:00.0");
  EXPECT_EQ(params->tx_queues_cnt[MTL_PORT_P], 11);
  EXPECT_EQ(params->rx_queues_cnt[MTL_PORT_P], 12);
  EXPECT_EQ(params->tx_queues_cnt[MTL_PORT_R], 21);
  EXPECT_EQ(params->rx_queues_cnt[MTL_PORT_R], 22);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, InvalidSparseIpRejectsBeforeMtlInit) {
  StDevArgs args = {};
  args.port[MTL_PORT_6] = const_cast<char*>("0000:06:00.0");
  args.sip[MTL_PORT_6] = const_cast<char*>("999.2.3.4");

  int idx = -1;
  EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 0);
}

TEST_F(FfmpegMtlCommonTest, SoftwareClockReturnsTaiNanoseconds) {
  StDevArgs args = {};
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  EXPECT_FALSE(params->flags & MTL_FLAG_PTP_ENABLE);
  ASSERT_NE(params->ptp_get_time_fn, nullptr);
  g_clock_time = {1700000037, 123456789};
  EXPECT_EQ(params->ptp_get_time_fn(params->priv), UINT64_C(1700000037123456789));
  EXPECT_EQ(g_clock_id, CLOCK_TAI);
  g_clock_time = {1700000099, 987654321};
  EXPECT_EQ(params->ptp_get_time_fn(params->priv), UINT64_C(1700000099987654321));
  EXPECT_EQ(g_clock_id, CLOCK_TAI);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, SoftwareClockReadFailureReturnsZero) {
  StDevArgs args = {};
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  ASSERT_NE(params->ptp_get_time_fn, nullptr);
  g_clock_result = -1;
  EXPECT_EQ(params->ptp_get_time_fn(params->priv), 0u);
  EXPECT_EQ(g_clock_id, CLOCK_TAI);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, PtpEnableLeavesDefaultPacing) {
  StDevArgs args = {};
  args.ptp_enable = 1;
  args.ptp_pi = 1;
  args.ptp_unicast = 1;

  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  EXPECT_TRUE(params->flags & MTL_FLAG_PTP_ENABLE);
  EXPECT_TRUE(params->flags & MTL_FLAG_PTP_PI);
  EXPECT_TRUE(params->flags & MTL_FLAG_PTP_UNICAST_ADDR);
  EXPECT_EQ(params->pacing, ST21_TX_PACING_WAY_AUTO);
  EXPECT_EQ(params->ptp_get_time_fn, nullptr);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, Phc2sysEnableSetsFlagWithPtp) {
  StDevArgs args = {};
  args.ptp_enable = 1;
  args.phc2sys_enable = 1;

  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  EXPECT_TRUE(params->flags & MTL_FLAG_PTP_ENABLE);
  EXPECT_TRUE(params->flags & MTL_FLAG_PHC2SYS_ENABLE);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, Phc2sysWithoutPtpRejectsBeforeMtlInit) {
  StDevArgs args = {};
  args.phc2sys_enable = 1;

  int idx = -1;
  EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 0);
}

TEST_F(FfmpegMtlCommonTest, PacingWayMapsCanonicalValues) {
  struct PacingWayCase {
    const char* name;
    enum st21_tx_pacing_way pacing;
  } cases[] = {
      {"auto", ST21_TX_PACING_WAY_AUTO},
      {"rl", ST21_TX_PACING_WAY_RL},
      {"tsn", ST21_TX_PACING_WAY_TSN},
      {"tsc", ST21_TX_PACING_WAY_TSC},
      {"tsc_narrow", ST21_TX_PACING_WAY_TSC_NARROW},
      {"ptp", ST21_TX_PACING_WAY_PTP},
      {"be", ST21_TX_PACING_WAY_BE},
  };

  for (const PacingWayCase& test_case : cases) {
    ut_ffmpeg_reset();
    StDevArgs args = {};
    args.pacing_way = const_cast<char*>(test_case.name);
    int idx = -1;
    mtl_handle handle = ut_ffmpeg_get(&args, &idx);
    ASSERT_NE(handle, nullptr) << test_case.name;
    const mtl_init_params* params = ut_ffmpeg_last_init_params();
    EXPECT_EQ(params->pacing, test_case.pacing) << test_case.name;
    EXPECT_FALSE(params->flags & MTL_FLAG_PTP_ENABLE) << test_case.name;
    ASSERT_EQ(ut_ffmpeg_put(handle), 0) << test_case.name;
  }
}

TEST_F(FfmpegMtlCommonTest, InvalidPacingWayRejectsBeforeMtlInit) {
  StDevArgs args = {};
  args.pacing_way = const_cast<char*>("PTP");

  int idx = -1;
  EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 0);
}

TEST_F(FfmpegMtlCommonTest, PacingWayOptionTargetsBothDeviceDirections) {
  for (const AVOption* options : {kTxOptions, kRxOptions}) {
    size_t count =
        options == kTxOptions ? ut_ffmpeg_tx_options_cnt : ut_ffmpeg_rx_options_cnt;
    int expected_flags =
        options == kTxOptions ? kEncodingOptionFlag : kDecodingOptionFlag;
    const AVOption* pacing_option = nullptr;
    for (size_t i = 0; i < count; i++) {
      if (!strcmp(options[i].name, "pacing_way")) pacing_option = &options[i];
    }
    ASSERT_NE(pacing_option, nullptr);
    EXPECT_EQ(pacing_option->offset,
              static_cast<int>(offsetof(FfmpegOptionContext, devArgs.pacing_way)));
    EXPECT_EQ(pacing_option->type, AV_OPT_TYPE_STRING);
    EXPECT_EQ(pacing_option->default_val.str, nullptr);
    EXPECT_EQ(pacing_option->flags, expected_flags);
  }
}

TEST_F(FfmpegMtlCommonTest, St22QualityMapsCanonicalValues) {
  enum st22_quality_mode quality = ST22_QUALITY_MODE_QUALITY;
  EXPECT_EQ(ut_ffmpeg_parse_st22_quality("speed", &quality), 0);
  EXPECT_EQ(quality, ST22_QUALITY_MODE_SPEED);
  EXPECT_EQ(ut_ffmpeg_parse_st22_quality("quality", &quality), 0);
  EXPECT_EQ(quality, ST22_QUALITY_MODE_QUALITY);
}

TEST_F(FfmpegMtlCommonTest, NullSt22QualityKeepsCallerValue) {
  enum st22_quality_mode quality = ST22_QUALITY_MODE_QUALITY;
  EXPECT_EQ(ut_ffmpeg_parse_st22_quality(nullptr, &quality), 0);
  EXPECT_EQ(quality, ST22_QUALITY_MODE_QUALITY);
}

TEST_F(FfmpegMtlCommonTest, InvalidSt22QualityRejectsAndKeepsCallerValue) {
  for (const char* name : {"Quality", "SPEED", "ultra", "", "speed "}) {
    enum st22_quality_mode quality = ST22_QUALITY_MODE_MAX;
    EXPECT_EQ(ut_ffmpeg_parse_st22_quality(name, &quality), AVERROR(EINVAL))
        << "'" << name << "'";
    EXPECT_EQ(quality, ST22_QUALITY_MODE_MAX) << "'" << name << "'";
  }
}

TEST_F(FfmpegMtlCommonTest, PtpDependenciesRejectBeforeMtlInit) {
  for (int pi = 0; pi <= 1; pi++) {
    for (int unicast = 0; unicast <= 1; unicast++) {
      if (!pi && !unicast) continue;
      StDevArgs args = {};
      args.ptp_pi = pi;
      args.ptp_unicast = unicast;
      int idx = -1;
      EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr);
    }
  }
  EXPECT_EQ(ut_ffmpeg_init_calls(), 0);
}

TEST_F(FfmpegMtlCommonTest,
       SharedHandleRejectsUnsupportedLateRequestWithoutRefcountChange) {
  StDevArgs plain = {};
  int first_idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&plain, &first_idx);
  ASSERT_NE(handle, nullptr);

  StDevArgs late_ptp = {};
  late_ptp.ptp_enable = 1;
  int rejected_idx = -1;
  EXPECT_EQ(ut_ffmpeg_get(&late_ptp, &rejected_idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleComparesPacingWay) {
  StDevArgs first = {};
  first.pacing_way = const_cast<char*>("tsc");
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  StDevArgs same = {};
  same.pacing_way = const_cast<char*>("tsc");
  EXPECT_EQ(ut_ffmpeg_get(&same, &idx), handle);

  StDevArgs different = {};
  different.pacing_way = const_cast<char*>("ptp");
  EXPECT_EQ(ut_ffmpeg_get(&different, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsDifferentPortConfiguration) {
  StDevArgs first = {};
  first.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  StDevArgs second = first;
  second.port[MTL_PORT_P] = const_cast<char*>("0000:02:00.0");
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    EXPECT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsDifferentSipConfiguration) {
  StDevArgs first = {};
  first.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  first.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.1");
  StDevArgs second = first;
  second.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.2");
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    EXPECT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsDifferentQueueConfiguration) {
  StDevArgs first = {};
  first.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  first.tx_queues_cnt[MTL_PORT_P] = 16;
  first.rx_queues_cnt[MTL_PORT_P] = 16;
  StDevArgs second = first;
  second.tx_queues_cnt[MTL_PORT_P] = 17;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    EXPECT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsDifferentDmaConfiguration) {
  StDevArgs first = {};
  first.dma_dev = const_cast<char*>("0000:80:04.0");
  StDevArgs second = first;
  second.dma_dev = const_cast<char*>("0000:80:04.1");
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    EXPECT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleAcceptsActivePtpForNonPtpRequester) {
  StDevArgs first = {};
  first.ptp_enable = 1;
  first.ptp_pi = 1;
  first.ptp_unicast = 1;
  StDevArgs second = {};
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle shared = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(shared, handle);
  if (shared) {
    EXPECT_EQ(ut_ffmpeg_put(shared), 0);
  }
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsPtpPiDisabledToEnabled) {
  StDevArgs first = {};
  first.ptp_enable = 1;
  StDevArgs second = first;
  second.ptp_pi = 1;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    ASSERT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsPtpPiEnabledToDisabled) {
  StDevArgs first = {};
  first.ptp_enable = 1;
  first.ptp_pi = 1;
  StDevArgs second = first;
  second.ptp_pi = 0;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    ASSERT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsPhc2sysDisabledToEnabled) {
  StDevArgs first = {};
  first.ptp_enable = 1;
  StDevArgs second = first;
  second.phc2sys_enable = 1;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    ASSERT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsPtpUnicastDisabledToEnabled) {
  StDevArgs first = {};
  first.ptp_enable = 1;
  StDevArgs second = first;
  second.ptp_unicast = 1;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    ASSERT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsPtpUnicastEnabledToDisabled) {
  StDevArgs first = {};
  first.ptp_enable = 1;
  first.ptp_unicast = 1;
  StDevArgs second = first;
  second.ptp_unicast = 0;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  mtl_handle rejected = ut_ffmpeg_get(&second, &idx);
  EXPECT_EQ(rejected, nullptr);
  if (rejected) {
    ASSERT_EQ(ut_ffmpeg_put(rejected), 0);
  }
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, ConcurrentGetsCreateOneSharedHandle) {
  StDevArgs args = {};
  int first_idx = -1;
  int second_idx = -1;
  mtl_handle first = nullptr;
  mtl_handle second = nullptr;
  ut_ffmpeg_block_first_init();

  std::thread first_thread([&] { first = ut_ffmpeg_get(&args, &first_idx); });
  bool first_started = ut_ffmpeg_wait_for_init_calls(1);
  std::thread second_thread([&] { second = ut_ffmpeg_get(&args, &second_idx); });
  bool second_entered = ut_ffmpeg_wait_for_lifecycle_lock_calls(2);
  ut_ffmpeg_release_init();
  first_thread.join();
  second_thread.join();

  ASSERT_TRUE(first_started);
  ASSERT_TRUE(second_entered);
  ASSERT_NE(first, nullptr);
  ASSERT_EQ(second, first);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_put(first), 0);
  EXPECT_EQ(ut_ffmpeg_put(second), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, OverlongPortNameRejectsBeforePmdDetection) {
  char port[MTL_PORT_MAX_LEN + 1];
  memset(port, 'a', sizeof(port) - 1);
  port[sizeof(port) - 1] = '\0';
  StDevArgs args = {};
  args.port[MTL_PORT_P] = port;
  int idx = -1;

  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  EXPECT_EQ(handle, nullptr);
  if (handle) {
    EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  }
  EXPECT_EQ(ut_ffmpeg_init_calls(), 0);
}

TEST_F(FfmpegMtlCommonTest, QueueOptionsUseInitParameterRange) {
  for (const AVOption* options : {kTxOptions, kRxOptions}) {
    size_t count =
        options == kTxOptions ? ut_ffmpeg_tx_options_cnt : ut_ffmpeg_rx_options_cnt;
    for (size_t i = 0; i < count; i++) {
      if (!strstr(options[i].name, "queues")) continue;
      EXPECT_EQ(options[i].min, 0) << options[i].name;
      EXPECT_EQ(options[i].max, UINT16_MAX) << options[i].name;
    }
  }
}

TEST_F(FfmpegMtlCommonTest, InvalidQueueCountRejectsBeforeMtlInit) {
  for (int count : {-1, static_cast<int>(UINT16_MAX) + 1}) {
    ut_ffmpeg_reset();
    StDevArgs args = {};
    args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
    args.tx_queues_cnt[MTL_PORT_P] = count;
    int idx = -1;

    mtl_handle handle = ut_ffmpeg_get(&args, &idx);
    EXPECT_EQ(handle, nullptr) << count;
    if (handle) {
      EXPECT_EQ(ut_ffmpeg_put(handle), 0);
    }
    EXPECT_EQ(ut_ffmpeg_init_calls(), 0) << count;
  }
}

TEST_F(FfmpegMtlCommonTest, EmptyDmaDeviceEntryRejectsBeforeMtlInit) {
  for (const char* devices : {"", ",0000:80:04.0", "0000:80:04.0,", "0000:80:04.0,,x"}) {
    ut_ffmpeg_reset();
    StDevArgs args = {};
    args.dma_dev = const_cast<char*>(devices);
    int idx = -1;

    EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr) << devices;
    EXPECT_EQ(ut_ffmpeg_init_calls(), 0) << devices;
  }
}

TEST_F(FfmpegMtlCommonTest, SharedHandleAcceptsInitiallyEnabledCapabilities) {
  StDevArgs args = {};
  args.ptp_enable = 1;
  args.ptp_pi = 1;
  args.ptp_unicast = 1;
  int first_idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &first_idx);
  ASSERT_NE(handle, nullptr);

  int second_idx = -1;
  EXPECT_EQ(ut_ffmpeg_get(&args, &second_idx), handle);
  EXPECT_EQ(first_idx, 0);
  EXPECT_EQ(second_idx, 1);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, LastPutResetsCapabilitiesForNextHandle) {
  StDevArgs ptp = {};
  ptp.ptp_enable = 1;
  ptp.ptp_pi = 1;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&ptp, &idx);
  ASSERT_NE(handle, nullptr);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);

  StDevArgs plain = {};
  handle = ut_ffmpeg_get(&plain, &idx);
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(ut_ffmpeg_get(&ptp, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 2);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

static StDevArgs TwoLoadedPorts() {
  StDevArgs args = {};
  args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  args.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.1");
  args.tx_queues_cnt[MTL_PORT_P] = 16;
  args.port[MTL_PORT_R] = const_cast<char*>("0000:02:00.0");
  args.sip[MTL_PORT_R] = const_cast<char*>("192.0.2.2");
  args.tx_queues_cnt[MTL_PORT_R] = 16;
  return args;
}

TEST_F(FfmpegMtlCommonTest, SharedHandleAcceptsLaterSessionOnOneLoadedPort) {
  StDevArgs first = TwoLoadedPorts();
  StDevArgs second = {};
  second.port[MTL_PORT_P] = first.port[MTL_PORT_R];
  second.sip[MTL_PORT_P] = first.sip[MTL_PORT_R];
  second.tx_queues_cnt[MTL_PORT_P] = 16;
  int first_idx = -1, second_idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &first_idx);
  ASSERT_NE(handle, nullptr);

  EXPECT_EQ(ut_ffmpeg_get(&second, &second_idx), handle);
  EXPECT_EQ(second_idx, 1);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsLoadedPortWithDifferentSettings) {
  StDevArgs first = TwoLoadedPorts();
  StDevArgs other_sip = {};
  other_sip.port[MTL_PORT_P] = first.port[MTL_PORT_R];
  other_sip.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.9");
  other_sip.tx_queues_cnt[MTL_PORT_P] = 16;
  StDevArgs other_queues = other_sip;
  other_queues.sip[MTL_PORT_P] = first.sip[MTL_PORT_R];
  other_queues.tx_queues_cnt[MTL_PORT_P] = 8;
  StDevArgs other_pacing = other_queues;
  other_pacing.tx_queues_cnt[MTL_PORT_P] = 16;
  other_pacing.pacing_way = const_cast<char*>("tsc");
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  EXPECT_EQ(ut_ffmpeg_get(&other_sip, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_get(&other_queues, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_get(&other_pacing, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsPortNotLoaded) {
  StDevArgs first = TwoLoadedPorts();
  StDevArgs second = first;
  second.port[MTL_PORT_2] = const_cast<char*>("0000:03:00.0");
  second.sip[MTL_PORT_2] = const_cast<char*>("192.0.2.3");
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  EXPECT_EQ(ut_ffmpeg_get(&second, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, SessionUsesLoadedSecondPortOnlyWithRedundantAddress) {
  StDevArgs dev_args = TwoLoadedPorts();
  StTxSessionPortArgs tx_args = {};
  tx_args.dip[MTL_SESSION_PORT_P] = const_cast<char*>("239.1.1.1");
  st_tx_port tx_port = {};
  StRxSessionPortArgs rx_args = {};
  rx_args.sip[MTL_SESSION_PORT_P] = const_cast<char*>("239.1.1.1");
  st_rx_port rx_port = {};

  ASSERT_EQ(ut_ffmpeg_parse_tx_port(&dev_args, &tx_args, &tx_port), 0);
  ASSERT_EQ(tx_port.num_port, 1);
  EXPECT_STREQ(tx_port.port[MTL_SESSION_PORT_P], "0000:01:00.0");
  ASSERT_EQ(ut_ffmpeg_parse_rx_port(&dev_args, &rx_args, &rx_port), 0);
  ASSERT_EQ(rx_port.num_port, 1);
  EXPECT_STREQ(rx_port.port[MTL_SESSION_PORT_P], "0000:01:00.0");

  tx_args.dip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  tx_port = {};
  ASSERT_EQ(ut_ffmpeg_parse_tx_port(&dev_args, &tx_args, &tx_port), 0);
  ASSERT_EQ(tx_port.num_port, 2);
  EXPECT_STREQ(tx_port.port[MTL_SESSION_PORT_R], "0000:02:00.0");
  rx_args.sip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  rx_port = {};
  ASSERT_EQ(ut_ffmpeg_parse_rx_port(&dev_args, &rx_args, &rx_port), 0);
  ASSERT_EQ(rx_port.num_port, 2);
  EXPECT_STREQ(rx_port.port[MTL_SESSION_PORT_R], "0000:02:00.0");
}
static bool SetTxOption(FfmpegOptionContext* ctx, const char* name, const char* value) {
  for (size_t i = 0; i < ut_ffmpeg_tx_options_cnt; i++) {
    if (strcmp(kTxOptions[i].name, name)) continue;
    *reinterpret_cast<const char**>(reinterpret_cast<char*>(ctx) + kTxOptions[i].offset) =
        value;
    return true;
  }
  return false;
}

static FfmpegOptionContext ThreeLoadedPortsOutput() {
  FfmpegOptionContext ctx = {};
  ctx.devArgs.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  ctx.devArgs.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.1");
  ctx.devArgs.port[MTL_PORT_2] = const_cast<char*>("0000:02:00.0");
  ctx.devArgs.sip[MTL_PORT_2] = const_cast<char*>("192.0.2.2");
  ctx.devArgs.port[MTL_PORT_3] = const_cast<char*>("0000:03:00.0");
  ctx.devArgs.sip[MTL_PORT_3] = const_cast<char*>("192.0.2.3");
  ctx.portArgs.dip[MTL_SESSION_PORT_P] = const_cast<char*>("239.1.1.1");
  ctx.portArgs.udp_port = 20000;
  ctx.portArgs.payload_type = 112;
  return ctx;
}

TEST_F(FfmpegMtlCommonTest, TxSessionPortOptionsTargetSessionPorts) {
  struct {
    const char* name;
    int session_port;
  } cases[] = {{"p_tx_port", MTL_SESSION_PORT_P}, {"r_tx_port", MTL_SESSION_PORT_R}};

  for (const auto& test : cases) {
    const AVOption* option = nullptr;
    for (size_t i = 0; i < ut_ffmpeg_tx_options_cnt; i++) {
      if (!strcmp(kTxOptions[i].name, test.name)) option = &kTxOptions[i];
    }
    ASSERT_NE(option, nullptr) << test.name;
    EXPECT_EQ(option->offset,
              static_cast<int>(offsetof(FfmpegOptionContext, portArgs.port) +
                               test.session_port * sizeof(char*)))
        << test.name;
    EXPECT_EQ(option->type, AV_OPT_TYPE_STRING) << test.name;
    EXPECT_EQ(option->default_val.str, nullptr) << test.name;
    EXPECT_EQ(option->flags, kEncodingOptionFlag) << test.name;
  }
}

TEST_F(FfmpegMtlCommonTest, OutputsWithSameDeviceArgsSelectOwnPortInAnyOpenOrder) {
  for (int first : {0, 1}) {
    SCOPED_TRACE(testing::Message() << "output " << first << " opens first");
    ut_ffmpeg_reset();
    FfmpegOptionContext outputs[2] = {ThreeLoadedPortsOutput(), ThreeLoadedPortsOutput()};
    ASSERT_TRUE(SetTxOption(&outputs[0], "p_tx_port", "0000:01:00.0"));
    ASSERT_TRUE(SetTxOption(&outputs[1], "p_tx_port", "0000:03:00.0"));
    int idx = -1;

    mtl_handle handle = ut_ffmpeg_get(&outputs[first].devArgs, &idx);
    ASSERT_NE(handle, nullptr);
    EXPECT_EQ(ut_ffmpeg_get(&outputs[1 - first].devArgs, &idx), handle);
    EXPECT_EQ(ut_ffmpeg_init_calls(), 1);
    st_tx_port ports[2] = {};
    for (int i : {first, 1 - first}) {
      ASSERT_EQ(
          ut_ffmpeg_parse_tx_port(&outputs[i].devArgs, &outputs[i].portArgs, &ports[i]),
          0);
      EXPECT_EQ(ports[i].num_port, 1);
    }
    EXPECT_STREQ(ports[0].port[MTL_SESSION_PORT_P], "0000:01:00.0");
    EXPECT_STREQ(ports[1].port[MTL_SESSION_PORT_P], "0000:03:00.0");
    EXPECT_EQ(ut_ffmpeg_put(handle), 0);
    EXPECT_EQ(ut_ffmpeg_put(handle), 0);
    EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
  }
}

TEST_F(FfmpegMtlCommonTest, TxSessionRejectsSessionPortNotLoaded) {
  for (const char* name : {"p_tx_port", "r_tx_port"}) {
    FfmpegOptionContext output = ThreeLoadedPortsOutput();
    output.portArgs.dip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
    ASSERT_TRUE(SetTxOption(&output, "p_tx_port", "0000:01:00.0")) << name;
    ASSERT_TRUE(SetTxOption(&output, "r_tx_port", "0000:02:00.0")) << name;
    ASSERT_TRUE(SetTxOption(&output, name, "0000:09:00.0")) << name;
    st_tx_port port = {};

    EXPECT_EQ(ut_ffmpeg_parse_tx_port(&output.devArgs, &output.portArgs, &port),
              AVERROR(EINVAL))
        << name;
  }
}

TEST_F(FfmpegMtlCommonTest, TxSessionRejectsSelectedPrimaryWithImplicitRedundantPort) {
  FfmpegOptionContext output = ThreeLoadedPortsOutput();
  output.portArgs.dip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  ASSERT_TRUE(SetTxOption(&output, "p_tx_port", "0000:02:00.0"));
  st_tx_port port = {};

  EXPECT_EQ(ut_ffmpeg_parse_tx_port(&output.devArgs, &output.portArgs, &port),
            AVERROR(EINVAL));
}

TEST_F(FfmpegMtlCommonTest, TxSessionRejectsRedundantPortWithoutRedundantIp) {
  FfmpegOptionContext output = ThreeLoadedPortsOutput();
  ASSERT_TRUE(SetTxOption(&output, "r_tx_port", "0000:02:00.0"));
  st_tx_port port = {};

  EXPECT_EQ(ut_ffmpeg_parse_tx_port(&output.devArgs, &output.portArgs, &port),
            AVERROR(EINVAL));
}

TEST_F(FfmpegMtlCommonTest, TxSessionRejectsSamePortForPrimaryAndRedundant) {
  {
    SCOPED_TRACE("p_tx_port == r_tx_port");
    FfmpegOptionContext output = ThreeLoadedPortsOutput();
    output.portArgs.dip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
    ASSERT_TRUE(SetTxOption(&output, "p_tx_port", "0000:02:00.0"));
    ASSERT_TRUE(SetTxOption(&output, "r_tx_port", "0000:02:00.0"));
    st_tx_port port = {};

    EXPECT_EQ(ut_ffmpeg_parse_tx_port(&output.devArgs, &output.portArgs, &port),
              AVERROR(EINVAL));
  }
  {
    SCOPED_TRACE("r_tx_port is the default primary port");
    FfmpegOptionContext output = ThreeLoadedPortsOutput();
    output.portArgs.dip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
    ASSERT_TRUE(SetTxOption(&output, "r_tx_port", "0000:01:00.0"));
    st_tx_port port = {};

    EXPECT_EQ(ut_ffmpeg_parse_tx_port(&output.devArgs, &output.portArgs, &port),
              AVERROR(EINVAL));
  }
}

TEST_F(FfmpegMtlCommonTest, TxSessionSendsOnBothSelectedPorts) {
  FfmpegOptionContext output = ThreeLoadedPortsOutput();
  output.portArgs.dip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  ASSERT_TRUE(SetTxOption(&output, "p_tx_port", "0000:03:00.0"));
  ASSERT_TRUE(SetTxOption(&output, "r_tx_port", "0000:01:00.0"));
  st_tx_port port = {};

  ASSERT_EQ(ut_ffmpeg_parse_tx_port(&output.devArgs, &output.portArgs, &port), 0);
  ASSERT_EQ(port.num_port, 2);
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_P], "0000:03:00.0");
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_R], "0000:01:00.0");
}

/* -lcores gives the MTL scheduler threads their CPUs. With no value MTL takes
 * any CPU, and two FFmpeg processes in two Windows sessions do not see each
 * other's lcores, so both can take the same shared CPU. */
TEST_F(FfmpegMtlCommonTest, LcoresGoToTheInitParams) {
  StDevArgs args = {};
  args.lcores = const_cast<char*>("12-13");

  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  ASSERT_NE(params->lcores, nullptr);
  EXPECT_STREQ(params->lcores, "12-13");
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, NoLcoresLetsMtlSelect) {
  StDevArgs args = {};

  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(ut_ffmpeg_last_init_params()->lcores, nullptr);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

/* Each AVFormatContext holds its own copy of an option string */
TEST_F(FfmpegMtlCommonTest, SharedHandleAcceptsSameLcoresOfAnotherContext) {
  char first_lcores[] = "12-13";
  char second_lcores[] = "12-13";
  StDevArgs first = {};
  first.lcores = first_lcores;
  StDevArgs second = {};
  second.lcores = second_lcores;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  EXPECT_EQ(ut_ffmpeg_get(&second, &idx), handle);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsDifferentLcores) {
  StDevArgs first = {};
  first.lcores = const_cast<char*>("12-13");
  StDevArgs second = {};
  second.lcores = const_cast<char*>("14-15");
  StDevArgs none = {};
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  EXPECT_EQ(ut_ffmpeg_get(&second, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_get(&none, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

/* The first context may close while a later one still holds the handle */
TEST_F(FfmpegMtlCommonTest, SharedHandleKeepsLcoresOfAClosedContext) {
  char first_lcores[] = "12-13";
  StDevArgs first = {};
  first.lcores = first_lcores;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);
  first_lcores[0] = '\0';

  StDevArgs second = {};
  second.lcores = const_cast<char*>("12-13");
  EXPECT_EQ(ut_ffmpeg_get(&second, &idx), handle);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, OverlongLcoresRejectsBeforeMtlInit) {
  std::string lcores(256, '1');
  StDevArgs args = {};
  args.lcores = &lcores[0];
  int idx = -1;
  EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 0);
}

struct DevTuningOption {
  const char* name;
  size_t offset;
  int type;
  double max;
};

static const DevTuningOption kDevTuningOptions[] = {
    {"sch_session_quota", offsetof(FfmpegOptionContext, devArgs.sch_session_quota),
     AV_OPT_TYPE_INT, 99},
    {"dedicated_sys_lcore", offsetof(FfmpegOptionContext, devArgs.dedicated_sys_lcore),
     AV_OPT_TYPE_BOOL, 1},
    {"rxtx_simd_512", offsetof(FfmpegOptionContext, devArgs.rxtx_simd_512),
     AV_OPT_TYPE_BOOL, 1},
    {"nb_tx_desc", offsetof(FfmpegOptionContext, devArgs.nb_tx_desc), AV_OPT_TYPE_INT,
     UINT16_MAX},
    {"nb_rx_desc", offsetof(FfmpegOptionContext, devArgs.nb_rx_desc), AV_OPT_TYPE_INT,
     UINT16_MAX},
    {"stat_period", offsetof(FfmpegOptionContext, devArgs.stat_period), AV_OPT_TYPE_INT,
     UINT16_MAX},
};

TEST_F(FfmpegMtlCommonTest, TuningOptionsTargetBothDeviceDirections) {
  for (const AVOption* options : {kTxOptions, kRxOptions}) {
    size_t count =
        options == kTxOptions ? ut_ffmpeg_tx_options_cnt : ut_ffmpeg_rx_options_cnt;
    int expected_flags =
        options == kTxOptions ? kEncodingOptionFlag : kDecodingOptionFlag;
    for (const DevTuningOption& expected : kDevTuningOptions) {
      const AVOption* option = nullptr;
      for (size_t i = 0; i < count; i++) {
        if (!strcmp(options[i].name, expected.name)) option = &options[i];
      }
      ASSERT_NE(option, nullptr) << expected.name;
      EXPECT_EQ(option->offset, static_cast<int>(expected.offset)) << expected.name;
      EXPECT_EQ(option->type, expected.type) << expected.name;
      EXPECT_EQ(option->default_val.i64, 0) << expected.name;
      EXPECT_EQ(option->min, 0) << expected.name;
      EXPECT_EQ(option->max, expected.max) << expected.name;
      EXPECT_EQ(option->flags, expected_flags) << expected.name;
    }
  }
}

/* The unit of sch_session_quota is one 1080p59.94 stream, as in RxTxApp */
TEST_F(FfmpegMtlCommonTest, SchSessionQuotaCountsIn1080p59Streams) {
  StDevArgs args = {};
  args.sch_session_quota = 60;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(ut_ffmpeg_last_init_params()->data_quota_mbs_per_sch,
            60u * UT_FFMPEG_1080P59_MBPS);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, TuningOptionsGoToTheInitParams) {
  StDevArgs args = {};
  args.dedicated_sys_lcore = 1;
  args.rxtx_simd_512 = 1;
  args.nb_tx_desc = 1024;
  args.nb_rx_desc = 4096;
  args.stat_period = 2;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  EXPECT_TRUE(params->flags & MTL_FLAG_DEDICATED_SYS_LCORE);
  EXPECT_TRUE(params->flags & MTL_FLAG_RXTX_SIMD_512);
  EXPECT_EQ(params->nb_tx_desc, 1024);
  EXPECT_EQ(params->nb_rx_desc, 4096);
  EXPECT_EQ(params->dump_period_s, 2);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, NoTuningOptionsLeaveTheLibDefaults) {
  StDevArgs args = {};
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  EXPECT_FALSE(params->flags & MTL_FLAG_DEDICATED_SYS_LCORE);
  EXPECT_FALSE(params->flags & MTL_FLAG_RXTX_SIMD_512);
  EXPECT_EQ(params->data_quota_mbs_per_sch, 0u);
  EXPECT_EQ(params->nb_tx_desc, 0);
  EXPECT_EQ(params->nb_rx_desc, 0);
  EXPECT_EQ(params->dump_period_s, 0);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsDifferentTuning) {
  void (*const changes[])(StDevArgs*) = {
      [](StDevArgs* a) { a->sch_session_quota = 30; },
      [](StDevArgs* a) { a->dedicated_sys_lcore = 0; },
      [](StDevArgs* a) { a->rxtx_simd_512 = 0; },
      [](StDevArgs* a) { a->nb_tx_desc = 2048; },
      [](StDevArgs* a) { a->nb_rx_desc = 2048; },
      [](StDevArgs* a) { a->stat_period = 5; },
      [](StDevArgs* a) { a->video_migrate = 0; },
  };
  StDevArgs first = {};
  first.sch_session_quota = 60;
  first.dedicated_sys_lcore = 1;
  first.rxtx_simd_512 = 1;
  first.nb_tx_desc = 1024;
  first.nb_rx_desc = 4096;
  first.stat_period = 2;
  first.video_migrate = 1;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);

  StDevArgs same = first;
  EXPECT_EQ(ut_ffmpeg_get(&same, &idx), handle);
  for (size_t i = 0; i < MTL_ARRAY_SIZE(changes); i++) {
    StDevArgs different = first;
    changes[i](&different);
    EXPECT_EQ(ut_ffmpeg_get(&different, &idx), nullptr) << i;
  }
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

static st_frame LatencyFrame(enum st10_timestamp_fmt tfmt, uint64_t timestamp,
                             uint64_t receive_timestamp) {
  st_frame frame = {};
  frame.tfmt = tfmt;
  frame.timestamp = timestamp;
  frame.receive_timestamp = receive_timestamp;
  return frame;
}

static std::string FormatLatency(const MtlLatencyStat& stat) {
  char line[256];
  mtl_latency_stat_format(&stat, line, sizeof(line));
  return line;
}

TEST_F(FfmpegMtlCommonTest, LatencyStatTakesATaiTimestampAsTheEpoch) {
  MtlLatencyStat stat = {};
  st_frame frame = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, 1000000000, 1000700000);
  mtl_latency_stat_add(&stat, &frame, 1034000000);

  EXPECT_EQ(FormatLatency(stat),
            "latency frames 1 first_pkt avg 700 min 700 max 700 us, "
            "app avg 34000 min 34000 max 34000 us");
  EXPECT_EQ(ut_ffmpeg_media_clk_to_tai_calls(), 0);
}

TEST_F(FfmpegMtlCommonTest, LatencyStatUnwrapsTheMediaClockAtTheReadTime) {
  ut_ffmpeg_set_media_clk_tai(5000000000);
  MtlLatencyStat stat = {};
  st_frame frame = LatencyFrame(ST10_TIMESTAMP_FMT_MEDIA_CLK, 12345, 5000650000);
  mtl_latency_stat_add(&stat, &frame, 5033800000);

  EXPECT_EQ(ut_ffmpeg_media_clk_to_tai_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_media_clk_anchor(), 5033800000u);
  EXPECT_EQ(ut_ffmpeg_media_clk_ts(), 12345u);
  EXPECT_EQ(ut_ffmpeg_media_clk_rate(),
            static_cast<uint32_t>(ST10_VIDEO_SAMPLING_RATE_90K));
  EXPECT_EQ(FormatLatency(stat),
            "latency frames 1 first_pkt avg 650 min 650 max 650 us, "
            "app avg 33800 min 33800 max 33800 us");
}

TEST_F(FfmpegMtlCommonTest, LatencyStatSkipsAFrameWithoutTimestamps) {
  MtlLatencyStat stat = {};
  st_frame no_epoch = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, 0, 1000700000);
  st_frame no_first_pkt = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, 1000000000, 0);
  mtl_latency_stat_add(&stat, &no_epoch, 1034000000);
  mtl_latency_stat_add(&stat, &no_first_pkt, 1034000000);

  EXPECT_EQ(stat.frames, 0u);
}

TEST_F(FfmpegMtlCommonTest, LatencyStatGivesAvgMinMaxInMicroseconds) {
  MtlLatencyStat stat = {};
  const uint64_t epoch = 2000000000;
  st_frame fast = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, epoch, epoch + 650000);
  st_frame slow = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, epoch, epoch + 980000);
  st_frame mid = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, epoch, epoch + 712000);
  mtl_latency_stat_add(&stat, &fast, epoch + 33800000);
  mtl_latency_stat_add(&stat, &slow, epoch + 36200000);
  mtl_latency_stat_add(&stat, &mid, epoch + 34000000);

  EXPECT_EQ(FormatLatency(stat),
            "latency frames 3 first_pkt avg 780 min 650 max 980 us, "
            "app avg 34666 min 33800 max 36200 us");
}

TEST_F(FfmpegMtlCommonTest, LatencyStatIsDueEachStatPeriod) {
  MtlLatencyStat stat = {};
  st_frame frame = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, 1000000000, 1000700000);
  mtl_latency_stat_add(&stat, &frame, 1034000000);

  EXPECT_FALSE(mtl_latency_stat_due(&stat, 1034000000 + 1999999999ull, 2));
  EXPECT_TRUE(mtl_latency_stat_due(&stat, 1034000000 + 2000000000ull, 2));
  EXPECT_FALSE(mtl_latency_stat_due(&stat, 1034000000 + 9999999999ull, 0));
  EXPECT_TRUE(mtl_latency_stat_due(&stat, 1034000000 + 10000000000ull, 0));
}

TEST_F(FfmpegMtlCommonTest, LatencyStatResetStartsANewPeriod) {
  MtlLatencyStat stat = {};
  st_frame frame = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, 1000000000, 1000700000);
  mtl_latency_stat_add(&stat, &frame, 1034000000);
  mtl_latency_stat_reset(&stat, 3034000000);

  EXPECT_EQ(stat.frames, 0u);
  EXPECT_FALSE(mtl_latency_stat_due(&stat, 4034000000, 2));
  EXPECT_TRUE(mtl_latency_stat_due(&stat, 5034000000, 2));
}

static bool SetRxOption(FfmpegRxOptionContext* ctx, const char* name, const char* value) {
  for (size_t i = 0; i < ut_ffmpeg_rx_options_cnt; i++) {
    if (strcmp(kRxOptions[i].name, name)) continue;
    *reinterpret_cast<const char**>(reinterpret_cast<char*>(ctx) + kRxOptions[i].offset) =
        value;
    return true;
  }
  return false;
}

static FfmpegRxOptionContext TwoLoadedPortsInput() {
  FfmpegRxOptionContext ctx = {};
  ctx.devArgs.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  ctx.devArgs.sip[MTL_PORT_P] = const_cast<char*>("192.0.2.1");
  ctx.devArgs.port[MTL_PORT_R] = const_cast<char*>("0000:02:00.0");
  ctx.devArgs.sip[MTL_PORT_R] = const_cast<char*>("192.0.2.2");
  ctx.portArgs.sip[MTL_SESSION_PORT_P] = const_cast<char*>("239.1.1.1");
  ctx.portArgs.udp_port = 20000;
  ctx.portArgs.payload_type = 112;
  return ctx;
}

TEST_F(FfmpegMtlCommonTest, RxSessionPortOptionsTargetSessionPorts) {
  struct {
    const char* name;
    int session_port;
  } cases[] = {{"p_rx_port", MTL_SESSION_PORT_P}, {"r_rx_port", MTL_SESSION_PORT_R}};

  for (const auto& test : cases) {
    const AVOption* option = nullptr;
    for (size_t i = 0; i < ut_ffmpeg_rx_options_cnt; i++) {
      if (!strcmp(kRxOptions[i].name, test.name)) option = &kRxOptions[i];
    }
    ASSERT_NE(option, nullptr) << test.name;
    EXPECT_EQ(option->offset,
              static_cast<int>(offsetof(FfmpegRxOptionContext, portArgs.port) +
                               test.session_port * sizeof(char*)))
        << test.name;
    EXPECT_EQ(option->type, AV_OPT_TYPE_STRING) << test.name;
    EXPECT_EQ(option->default_val.str, nullptr) << test.name;
    EXPECT_EQ(option->flags, kDecodingOptionFlag) << test.name;
  }
}

TEST_F(FfmpegMtlCommonTest, InputsWithSameDeviceArgsSelectOwnPortOnOneInstance) {
  FfmpegRxOptionContext inputs[2] = {TwoLoadedPortsInput(), TwoLoadedPortsInput()};
  ASSERT_TRUE(SetRxOption(&inputs[0], "p_rx_port", "0000:02:00.0"));
  ASSERT_TRUE(SetRxOption(&inputs[1], "p_rx_port", "0000:01:00.0"));
  int idx = -1;

  mtl_handle handle = ut_ffmpeg_get(&inputs[0].devArgs, &idx);
  ASSERT_NE(handle, nullptr);
  EXPECT_EQ(ut_ffmpeg_get(&inputs[1].devArgs, &idx), handle);
  EXPECT_EQ(ut_ffmpeg_init_calls(), 1);
  st_rx_port ports[2] = {};
  for (int i : {0, 1}) {
    ASSERT_EQ(ut_ffmpeg_parse_rx_port(&inputs[i].devArgs, &inputs[i].portArgs, &ports[i]),
              0);
    EXPECT_EQ(ports[i].num_port, 1);
  }
  EXPECT_STREQ(ports[0].port[MTL_SESSION_PORT_P], "0000:02:00.0");
  EXPECT_STREQ(ports[1].port[MTL_SESSION_PORT_P], "0000:01:00.0");
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, RxSessionRejectsSessionPortNotLoaded) {
  for (const char* name : {"p_rx_port", "r_rx_port"}) {
    FfmpegRxOptionContext input = TwoLoadedPortsInput();
    input.portArgs.sip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
    ASSERT_TRUE(SetRxOption(&input, "p_rx_port", "0000:01:00.0")) << name;
    ASSERT_TRUE(SetRxOption(&input, "r_rx_port", "0000:02:00.0")) << name;
    ASSERT_TRUE(SetRxOption(&input, name, "0000:09:00.0")) << name;
    st_rx_port port = {};

    EXPECT_EQ(ut_ffmpeg_parse_rx_port(&input.devArgs, &input.portArgs, &port),
              AVERROR(EINVAL))
        << name;
  }
}

TEST_F(FfmpegMtlCommonTest, RxSessionRejectsSelectedPrimaryWithImplicitRedundantPort) {
  FfmpegRxOptionContext input = TwoLoadedPortsInput();
  input.portArgs.sip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  ASSERT_TRUE(SetRxOption(&input, "p_rx_port", "0000:02:00.0"));
  st_rx_port port = {};

  EXPECT_EQ(ut_ffmpeg_parse_rx_port(&input.devArgs, &input.portArgs, &port),
            AVERROR(EINVAL));
}

TEST_F(FfmpegMtlCommonTest, RxSessionRejectsRedundantPortWithoutRedundantIp) {
  FfmpegRxOptionContext input = TwoLoadedPortsInput();
  ASSERT_TRUE(SetRxOption(&input, "r_rx_port", "0000:02:00.0"));
  st_rx_port port = {};

  EXPECT_EQ(ut_ffmpeg_parse_rx_port(&input.devArgs, &input.portArgs, &port),
            AVERROR(EINVAL));
}

TEST_F(FfmpegMtlCommonTest, RxSessionRejectsSamePortForPrimaryAndRedundant) {
  FfmpegRxOptionContext input = TwoLoadedPortsInput();
  input.portArgs.sip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  ASSERT_TRUE(SetRxOption(&input, "r_rx_port", "0000:01:00.0"));
  st_rx_port port = {};

  EXPECT_EQ(ut_ffmpeg_parse_rx_port(&input.devArgs, &input.portArgs, &port),
            AVERROR(EINVAL));
}

TEST_F(FfmpegMtlCommonTest, RxSessionReceivesOnBothSelectedPorts) {
  FfmpegRxOptionContext input = TwoLoadedPortsInput();
  input.portArgs.sip[MTL_SESSION_PORT_R] = const_cast<char*>("239.1.1.2");
  ASSERT_TRUE(SetRxOption(&input, "p_rx_port", "0000:02:00.0"));
  ASSERT_TRUE(SetRxOption(&input, "r_rx_port", "0000:01:00.0"));
  st_rx_port port = {};

  ASSERT_EQ(ut_ffmpeg_parse_rx_port(&input.devArgs, &input.portArgs, &port), 0);
  ASSERT_EQ(port.num_port, 2);
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_P], "0000:02:00.0");
  EXPECT_STREQ(port.port[MTL_SESSION_PORT_R], "0000:01:00.0");
}

TEST_F(FfmpegMtlCommonTest, PtpOptionsTargetBothDeviceDirections) {
  struct {
    const char* name;
    size_t offset;
  } cases[] = {
      {"ptp_enable", offsetof(FfmpegOptionContext, devArgs.ptp_enable)},
      {"ptp_pi", offsetof(FfmpegOptionContext, devArgs.ptp_pi)},
      {"ptp_unicast", offsetof(FfmpegOptionContext, devArgs.ptp_unicast)},
  };

  for (const AVOption* options : {kTxOptions, kRxOptions}) {
    size_t count =
        options == kTxOptions ? ut_ffmpeg_tx_options_cnt : ut_ffmpeg_rx_options_cnt;
    int expected_flags =
        options == kTxOptions ? kEncodingOptionFlag : kDecodingOptionFlag;
    for (const auto& expected : cases) {
      const AVOption* option = nullptr;
      for (size_t i = 0; i < count; i++) {
        if (!strcmp(options[i].name, expected.name)) option = &options[i];
      }
      ASSERT_NE(option, nullptr) << expected.name;
      EXPECT_EQ(option->offset, static_cast<int>(expected.offset)) << expected.name;
      EXPECT_EQ(option->type, AV_OPT_TYPE_BOOL) << expected.name;
      EXPECT_EQ(option->default_val.i64, 0) << expected.name;
      EXPECT_EQ(option->min, 0) << expected.name;
      EXPECT_EQ(option->max, 1) << expected.name;
      EXPECT_EQ(option->flags, expected_flags) << expected.name;
    }
  }
}

/* An input and an output of one process share one MTL instance */
TEST_F(FfmpegMtlCommonTest, PtpInputAndPtpOutputShareOneHandle) {
  StDevArgs output = {};
  output.ptp_enable = 1;
  output.ptp_pi = 1;
  StDevArgs input = output;
  StDevArgs input_without_pi = output;
  input_without_pi.ptp_pi = 0;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&output, &idx);
  ASSERT_NE(handle, nullptr);

  EXPECT_EQ(ut_ffmpeg_get(&input, &idx), handle);
  EXPECT_EQ(ut_ffmpeg_get(&input_without_pi, &idx), nullptr);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_put(handle), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

static constexpr AVRational kNoRate = {0, 0};
static constexpr AVRational kRate2997 = {30000, 1001};
static constexpr AVRational kRate5994 = {60000, 1001};

static void ExpectRate(AVRational rate, AVRational expected) {
  EXPECT_EQ(rate.num, expected.num);
  EXPECT_EQ(rate.den, expected.den);
}

TEST_F(FfmpegMtlCommonTest, StreamFramerateTakesTheAverageRateFirst) {
  ExpectRate(mtl_stream_framerate(kRate2997, kRate5994, kRate5994, {1, 90000}),
             kRate2997);
}

/* A stream copy leaves avg_frame_rate 0/0 */
TEST_F(FfmpegMtlCommonTest, StreamFramerateOfAStreamCopyTakesTheCodecRate) {
  ExpectRate(mtl_stream_framerate(kNoRate, kRate2997, kRate5994, {1, 90000}), kRate2997);
}

TEST_F(FfmpegMtlCommonTest, StreamFramerateTakesTheRealRateThird) {
  ExpectRate(mtl_stream_framerate(kNoRate, {0, 1}, kRate2997, {1, 90000}), kRate2997);
}

TEST_F(FfmpegMtlCommonTest, StreamFramerateTakesTheTimeBaseOfAFrameLast) {
  ExpectRate(mtl_stream_framerate(kNoRate, kNoRate, kNoRate, {1001, 30000}), kRate2997);
}

TEST_F(FfmpegMtlCommonTest, StreamFramerateRejectsATimeBaseThatIsNoFrameRate) {
  AVRational rate = mtl_stream_framerate(kNoRate, kNoRate, kNoRate, {1, 90000});
  EXPECT_LE(rate.num, 0);
}

static const st20p_rx_handle kRxHandle = reinterpret_cast<st20p_rx_handle>(0x20);

static MtlSt20pRxRef* NewRxRef() {
  StDevArgs args = {};
  int idx = -1;
  mtl_handle dev = ut_ffmpeg_get(&args, &idx);
  return dev ? mtl_st20p_rx_ref_new(dev, kRxHandle) : nullptr;
}

TEST_F(FfmpegMtlCommonTest, RxRefCloseWithNoFrameOutFreesTheSession) {
  MtlSt20pRxRef* ref = NewRxRef();
  ASSERT_NE(ref, nullptr);

  mtl_st20p_rx_ref_close(ref);
  EXPECT_EQ(ut_ffmpeg_rx_free_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_rx_freed_handle(), kRxHandle);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, RxRefFrameFreeBeforeCloseOnlyPutsTheFrame) {
  MtlSt20pRxRef* ref = NewRxRef();
  ASSERT_NE(ref, nullptr);
  st_frame frame = {};

  mtl_st20p_rx_ref_hold(ref, &frame);
  mtl_st20p_rx_frame_free(&frame, nullptr);
  EXPECT_EQ(ut_ffmpeg_rx_put_frame_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_rx_free_calls(), 0);
  mtl_st20p_rx_ref_close(ref);
  EXPECT_EQ(ut_ffmpeg_rx_free_calls(), 1);
}

/* A decoder or a muxer can free the packet after the input closes */
TEST_F(FfmpegMtlCommonTest, RxRefFrameOutKeepsTheSessionAfterClose) {
  MtlSt20pRxRef* ref = NewRxRef();
  ASSERT_NE(ref, nullptr);
  st_frame frame = {};

  mtl_st20p_rx_ref_hold(ref, &frame);
  mtl_st20p_rx_ref_close(ref);
  EXPECT_EQ(ut_ffmpeg_rx_free_calls(), 0);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 0);

  mtl_st20p_rx_frame_free(&frame, nullptr);
  EXPECT_EQ(ut_ffmpeg_rx_put_frame_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_rx_puts_before_free(), 1);
  EXPECT_EQ(ut_ffmpeg_rx_free_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, RxRefFreesTheSessionOnceWhenOtherThreadsFreeTheFrames) {
  MtlSt20pRxRef* ref = NewRxRef();
  ASSERT_NE(ref, nullptr);
  static constexpr int kThreads = 4;
  static constexpr int kFramesPerThread = 2000;
  static st_frame frames[kThreads][kFramesPerThread];
  for (auto& thread_frames : frames) {
    for (st_frame& frame : thread_frames) {
      frame = {};
      mtl_st20p_rx_ref_hold(ref, &frame);
    }
  }

  std::vector<std::thread> threads;
  for (auto& thread_frames : frames) {
    threads.emplace_back([&thread_frames] {
      for (st_frame& frame : thread_frames) mtl_st20p_rx_frame_free(&frame, nullptr);
    });
  }
  mtl_st20p_rx_ref_close(ref);
  for (std::thread& thread : threads) thread.join();

  EXPECT_EQ(ut_ffmpeg_rx_put_frame_calls(), kThreads * kFramesPerThread);
  EXPECT_EQ(ut_ffmpeg_rx_puts_before_free(), kThreads * kFramesPerThread);
  EXPECT_EQ(ut_ffmpeg_rx_free_calls(), 1);
  EXPECT_EQ(ut_ffmpeg_uninit_calls(), 1);
}

TEST_F(FfmpegMtlCommonTest, FramePlanesGiveEachPlaneOfAPlanarFrame) {
  uint8_t buf[3][16];
  st_frame frame = {};
  frame.fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  for (int i = 0; i < 3; i++) {
    frame.addr[i] = buf[i];
    frame.linesize[i] = 7680 >> (i ? 1 : 0);
  }
  uint8_t* data[4];
  int linesize[4];

  ASSERT_EQ(mtl_st_frame_planes(&frame, data, linesize), 0);
  for (int i = 0; i < 3; i++) {
    EXPECT_EQ(data[i], buf[i]) << i;
    EXPECT_EQ(linesize[i], static_cast<int>(frame.linesize[i])) << i;
  }
  EXPECT_EQ(data[3], nullptr);
  EXPECT_EQ(linesize[3], 0);
}

TEST_F(FfmpegMtlCommonTest, FramePlanesGiveOnePlaneOfAPackedFrame) {
  uint8_t buf[16];
  st_frame frame = {};
  frame.fmt = ST_FRAME_FMT_UYVY;
  frame.addr[0] = buf;
  frame.addr[1] = buf;
  frame.linesize[0] = 7680;
  frame.linesize[1] = 7680;
  uint8_t* data[4];
  int linesize[4];

  ASSERT_EQ(mtl_st_frame_planes(&frame, data, linesize), 0);
  EXPECT_EQ(data[0], buf);
  EXPECT_EQ(linesize[0], 7680);
  EXPECT_EQ(data[1], nullptr);
  EXPECT_EQ(linesize[1], 0);
}

TEST_F(FfmpegMtlCommonTest, FramePlanesRejectALineSizeOverIntMax) {
  uint8_t buf[16];
  st_frame frame = {};
  frame.fmt = ST_FRAME_FMT_UYVY;
  frame.addr[0] = buf;
  frame.linesize[0] = static_cast<size_t>(INT_MAX) + 1;
  uint8_t* data[4];
  int linesize[4];

  EXPECT_EQ(mtl_st_frame_planes(&frame, data, linesize), AVERROR(EINVAL));
}

static const uint8_t* const kSrcData[4] = {
    reinterpret_cast<const uint8_t*>(0x1000), reinterpret_cast<const uint8_t*>(0x2000),
    reinterpret_cast<const uint8_t*>(0x3000), nullptr};
static const int kSrcLinesize[4] = {1984, 992, 992, 0};

/* YUV420CUSTOM8 is one plane that holds Y, then U, then V, as a rawvideo packet */
TEST_F(FfmpegMtlCommonTest, WrappedFrameFillsAOnePlaneFrameWithEachPlaneInTurn) {
  uint8_t buf[16];
  st_frame frame = {};
  frame.fmt = ST_FRAME_FMT_YUV420CUSTOM8;
  frame.addr[0] = buf;
  frame.linesize[0] = 2880;
  frame.data_size = 1920 * 1080 * 3 / 2;

  ASSERT_EQ(mtl_st_frame_copy_avframe(&frame, kSrcData, kSrcLinesize, AV_PIX_FMT_YUV420P,
                                      1920, 1080),
            0);
  EXPECT_EQ(ut_ffmpeg_image_copy()->calls, 0);
  const UtFfmpegImageCopy* copy = ut_ffmpeg_image_copy_to_buffer();
  EXPECT_EQ(copy->calls, 1);
  EXPECT_EQ(copy->dst_data[0], buf);
  EXPECT_EQ(copy->dst_size, 1920 * 1080 * 3 / 2);
  EXPECT_EQ(copy->pix_fmt, AV_PIX_FMT_YUV420P);
  EXPECT_EQ(copy->width, 1920);
  EXPECT_EQ(copy->height, 1080);
  EXPECT_EQ(copy->align, 1);
}

TEST_F(FfmpegMtlCommonTest, WrappedFrameCopiesEachPlaneOfAPlanarFrame) {
  uint8_t buf[3][16];
  st_frame frame = {};
  frame.fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  for (int i = 0; i < 3; i++) {
    frame.addr[i] = buf[i];
    frame.linesize[i] = 3840 >> (i ? 1 : 0);
  }

  ASSERT_EQ(mtl_st_frame_copy_avframe(&frame, kSrcData, kSrcLinesize,
                                      AV_PIX_FMT_YUV422P10LE, 1920, 1080),
            0);
  EXPECT_EQ(ut_ffmpeg_image_copy_to_buffer()->calls, 0);
  const UtFfmpegImageCopy* copy = ut_ffmpeg_image_copy();
  EXPECT_EQ(copy->calls, 1);
  for (int i = 0; i < 3; i++) {
    EXPECT_EQ(copy->dst_data[i], buf[i]) << i;
    EXPECT_EQ(copy->dst_linesize[i], static_cast<int>(frame.linesize[i])) << i;
  }
}

TEST_F(FfmpegMtlCommonTest, WrappedFrameRejectsAOnePlaneFrameOverIntMax) {
  uint8_t buf[16];
  st_frame frame = {};
  frame.fmt = ST_FRAME_FMT_YUV420CUSTOM8;
  frame.addr[0] = buf;
  frame.data_size = static_cast<size_t>(INT_MAX) + 1;

  EXPECT_EQ(mtl_st_frame_copy_avframe(&frame, kSrcData, kSrcLinesize, AV_PIX_FMT_YUV420P,
                                      1920, 1080),
            AVERROR(EINVAL));
  EXPECT_EQ(ut_ffmpeg_image_copy_to_buffer()->calls, 0);
}

TEST_F(FfmpegMtlCommonTest, NumaSocketForcesTheSocketOfTheSession) {
  for (uint32_t force : {static_cast<uint32_t>(ST20P_RX_FLAG_FORCE_NUMA),
                         static_cast<uint32_t>(ST20P_TX_FLAG_FORCE_NUMA)}) {
    SCOPED_TRACE(force);
    uint32_t flags = MTL_BIT32(0);
    int socket_id = 0;

    mtl_session_numa_socket(1, force, &flags, &socket_id);
    EXPECT_EQ(flags, MTL_BIT32(0) | force);
    EXPECT_EQ(socket_id, 1);
  }
}

TEST_F(FfmpegMtlCommonTest, NumaSocketMinusOneKeepsTheNicSocket) {
  uint32_t flags = MTL_BIT32(0);
  int socket_id = 0;

  mtl_session_numa_socket(-1, ST20P_RX_FLAG_FORCE_NUMA, &flags, &socket_id);
  EXPECT_EQ(flags, MTL_BIT32(0));
  EXPECT_EQ(socket_id, 0);
}

TEST_F(FfmpegMtlCommonTest, VideoMigrateOptionIsOnByDefaultInBothDirections) {
  for (const AVOption* options : {kTxOptions, kRxOptions}) {
    size_t count =
        options == kTxOptions ? ut_ffmpeg_tx_options_cnt : ut_ffmpeg_rx_options_cnt;
    const AVOption* option = nullptr;
    for (size_t i = 0; i < count; i++) {
      if (!strcmp(options[i].name, "video_migrate")) option = &options[i];
    }
    ASSERT_NE(option, nullptr);
    EXPECT_EQ(option->offset,
              static_cast<int>(offsetof(FfmpegOptionContext, devArgs.video_migrate)));
    EXPECT_EQ(option->type, AV_OPT_TYPE_BOOL);
    EXPECT_EQ(option->default_val.i64, 1);
    EXPECT_EQ(option->flags,
              options == kTxOptions ? kEncodingOptionFlag : kDecodingOptionFlag);
  }
}

TEST_F(FfmpegMtlCommonTest, VideoMigrateSetsBothMigrateFlags) {
  for (int migrate : {0, 1}) {
    SCOPED_TRACE(migrate);
    ut_ffmpeg_reset();
    StDevArgs args = {};
    args.video_migrate = migrate;
    int idx = -1;
    mtl_handle handle = ut_ffmpeg_get(&args, &idx);
    ASSERT_NE(handle, nullptr);
    uint64_t flags = ut_ffmpeg_last_init_params()->flags;
    EXPECT_EQ(!!(flags & MTL_FLAG_TX_VIDEO_MIGRATE), !!migrate);
    EXPECT_EQ(!!(flags & MTL_FLAG_RX_VIDEO_MIGRATE), !!migrate);
    ASSERT_EQ(ut_ffmpeg_put(handle), 0);
  }
}

TEST_F(FfmpegMtlCommonTest, StFpsRationalIsTheExactRate) {
  struct {
    enum st_fps fps;
    AVRational rate;
  } cases[] = {
      {ST_FPS_P59_94, {60000, 1001}},
      {ST_FPS_P50, {50, 1}},
      {ST_FPS_P29_97, {30000, 1001}},
      {ST_FPS_P25, {25, 1}},
      {ST_FPS_P119_88, {120000, 1001}},
      {ST_FPS_P120, {120, 1}},
      {ST_FPS_P100, {100, 1}},
      {ST_FPS_P60, {60, 1}},
      {ST_FPS_P30, {30, 1}},
      {ST_FPS_P24, {24, 1}},
      {ST_FPS_P23_98, {24000, 1001}},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.fps);
    ExpectRate(mtl_st_fps_rational(test.fps), test.rate);
  }
  EXPECT_LE(mtl_st_fps_rational(ST_FPS_MAX).num, 0);
}

TEST_F(FfmpegMtlCommonTest, FrameEpochIsTheTaiTimestampOrTheUnwrappedMediaClock) {
  st_frame tai = LatencyFrame(ST10_TIMESTAMP_FMT_TAI, 1000000000, 1);
  EXPECT_EQ(mtl_frame_epoch_ns(&tai, 1034000000), 1000000000u);
  EXPECT_EQ(ut_ffmpeg_media_clk_to_tai_calls(), 0);

  ut_ffmpeg_set_media_clk_tai(5000000000);
  st_frame media_clk = LatencyFrame(ST10_TIMESTAMP_FMT_MEDIA_CLK, 12345, 1);
  EXPECT_EQ(mtl_frame_epoch_ns(&media_clk, 5033800000), 5000000000u);
  EXPECT_EQ(ut_ffmpeg_media_clk_anchor(), 5033800000u);
  EXPECT_EQ(ut_ffmpeg_media_clk_ts(), 12345u);

  st_frame none = LatencyFrame(ST10_TIMESTAMP_FMT_MEDIA_CLK, 0, 1);
  EXPECT_EQ(mtl_frame_epoch_ns(&none, 5033800000), 0u);
}

/* 2026-12-09 is about 1.8e18 ns of TAI: the index must not overflow */
TEST_F(FfmpegMtlCommonTest, RxPtsIsTheEpochIndexInTheFrameTimeBase) {
  const AVRational fps = {30000, 1001};
  const int64_t epoch = 54000000000ll;
  const uint64_t tai_ns = 18000000000ull * 100100000; /* epoch * 1001e9 / 30000 */
  MtlRxPts last = MTL_RX_PTS_INIT;

  EXPECT_EQ(mtl_rx_pts(&last, tai_ns, fps), epoch);
  EXPECT_EQ(last.last, epoch);
  EXPECT_EQ(mtl_rx_pts(&last, tai_ns + 33366667 + 4000, fps), epoch + 1);
}

TEST_F(FfmpegMtlCommonTest, RxPtsRoundsToTheNearestEpoch) {
  const AVRational fps = {60000, 1001};
  MtlRxPts last = MTL_RX_PTS_INIT;

  /* epoch 3 starts at 50.05 ms */
  EXPECT_EQ(mtl_rx_pts(&last, 50050000 - 8000000, fps), 3);
  last = MTL_RX_PTS_INIT;
  EXPECT_EQ(mtl_rx_pts(&last, 50050000 + 8000000, fps), 3);
}

TEST_F(FfmpegMtlCommonTest, RxPtsOfALostFrameIsAGapNotALag) {
  const AVRational fps = {25, 1};
  MtlRxPts last = MTL_RX_PTS_INIT;

  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * 100, fps), 100);
  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * 102, fps), 102);
}

TEST_F(FfmpegMtlCommonTest, RxPtsNeverRepeatsOrStepsBack) {
  const AVRational fps = {25, 1};
  MtlRxPts last = MTL_RX_PTS_INIT;

  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * 100, fps), 100);
  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * 100, fps), 101);
  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * 90, fps), 102);
  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * 110, fps), 110);
}

/* the CLI duplicates frames to fill a pts gap, so an outage must not be one */
TEST_F(FfmpegMtlCommonTest, RxPtsAfterAGapOfMoreThanASecondGoesOnFromTheLastPts) {
  const AVRational fps = {25, 1};
  MtlRxPts last = MTL_RX_PTS_INIT;

  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * 100, fps), 100);
  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * 101, fps), 101);
  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * (101 + 26), fps), 102);
  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * (101 + 27), fps), 103);
  EXPECT_EQ(mtl_rx_pts(&last, 40000000ull * (101 + 29), fps), 105);
}

TEST_F(FfmpegMtlCommonTest, RxPtsKeepsAGapOfUpToASecond) {
  const AVRational fps = {60000, 1001};
  MtlRxPts last = MTL_RX_PTS_INIT;

  EXPECT_EQ(mtl_rx_pts(&last, 1001000000ull / 60 * 100, fps), 100);
  EXPECT_EQ(mtl_rx_pts(&last, 1001000000ull / 60 * 160, fps), 160);
  EXPECT_EQ(mtl_rx_pts(&last, 1001000000ull / 60 * 221, fps), 161);
}

TEST_F(FfmpegMtlCommonTest, RxPtsWithNoEpochCountsFrames) {
  const AVRational fps = {25, 1};
  MtlRxPts last = MTL_RX_PTS_INIT;

  EXPECT_EQ(mtl_rx_pts(&last, 0, fps), 0);
  EXPECT_EQ(mtl_rx_pts(&last, 0, fps), 1);
  EXPECT_EQ(mtl_rx_pts(&last, 0, fps), 2);
}

TEST_F(FfmpegMtlCommonTest, RlBurstSizeOptionsOfBothPortsInBothDirections) {
  const struct {
    const char* name;
    size_t offset;
  } names[] = {
      {"rl_burst_size", offsetof(FfmpegOptionContext, devArgs.rl_burst_size[MTL_PORT_P])},
      {"r_rl_burst_size",
       offsetof(FfmpegOptionContext, devArgs.rl_burst_size[MTL_PORT_R])},
  };
  for (const AVOption* options : {kTxOptions, kRxOptions}) {
    size_t count =
        options == kTxOptions ? ut_ffmpeg_tx_options_cnt : ut_ffmpeg_rx_options_cnt;
    for (const auto& n : names) {
      SCOPED_TRACE(n.name);
      const AVOption* option = nullptr;
      for (size_t i = 0; i < count; i++) {
        if (!strcmp(options[i].name, n.name)) option = &options[i];
      }
      ASSERT_NE(option, nullptr);
      EXPECT_EQ(option->offset, static_cast<int>(n.offset));
      EXPECT_EQ(option->type, AV_OPT_TYPE_INT);
      EXPECT_EQ(option->default_val.i64, 0);
      EXPECT_EQ(option->min, 0);
      EXPECT_EQ(option->max, 2096128); /* ICE_MAX_BURST_SIZE_ALLOWED */
    }
  }
}

TEST_F(FfmpegMtlCommonTest, RlBurstSizeGoesToItsPortOnly) {
  StDevArgs args = {};
  args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  args.port[MTL_PORT_R] = const_cast<char*>("0000:01:01.0");
  args.rl_burst_size[MTL_PORT_P] = 65536;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  EXPECT_EQ(params->port_params[0].rl_burst_size, 65536u);
  EXPECT_EQ(params->port_params[1].rl_burst_size, 0u);

  StDevArgs other = args;
  other.rl_burst_size[MTL_PORT_P] = 0;
  other.rl_burst_size[MTL_PORT_R] = 65536;
  EXPECT_EQ(ut_ffmpeg_get(&other, &idx), nullptr);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, RlBurstSizeOutOfTheIceRangeFails) {
  for (int burst : {63, 2096129, -1}) {
    SCOPED_TRACE(burst);
    ut_ffmpeg_reset();
    StDevArgs args = {};
    args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
    args.rl_burst_size[MTL_PORT_P] = burst;
    int idx = -1;
    EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr);
  }
  for (int burst : {64, 2096128}) {
    SCOPED_TRACE(burst);
    ut_ffmpeg_reset();
    StDevArgs args = {};
    args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
    args.rl_burst_size[MTL_PORT_P] = burst;
    int idx = -1;
    mtl_handle handle = ut_ffmpeg_get(&args, &idx);
    ASSERT_NE(handle, nullptr);
    ASSERT_EQ(ut_ffmpeg_put(handle), 0);
  }
}

static int g_interrupted;

static int InterruptCallback(void* opaque) {
  return *static_cast<int*>(opaque);
}

/* -init_retry and -timeout_s give the time an input waits for a frame */
TEST_F(FfmpegMtlCommonTest, NoFrameInTheBlockTimeoutEndsTheInput) {
  g_interrupted = 0;
  AVIOInterruptCB cb = {InterruptCallback, &g_interrupted};
  EXPECT_EQ(mtl_rx_no_frame(&cb), AVERROR(EIO));
  AVIOInterruptCB none = {nullptr, nullptr};
  EXPECT_EQ(mtl_rx_no_frame(&none), AVERROR(EIO));
}

TEST_F(FfmpegMtlCommonTest, NoFrameAfterAnInterruptStopsTheInput) {
  g_interrupted = 1;
  AVIOInterruptCB cb = {InterruptCallback, &g_interrupted};
  EXPECT_EQ(mtl_rx_no_frame(&cb), AVERROR_EXIT);
}

static const AVOption* FindOption(const AVOption* options, const char* name) {
  size_t count =
      options == kTxOptions ? ut_ffmpeg_tx_options_cnt : ut_ffmpeg_rx_options_cnt;
  for (size_t i = 0; i < count; i++) {
    if (!strcmp(options[i].name, name)) return &options[i];
  }
  return nullptr;
}

TEST_F(FfmpegMtlCommonTest, OptInOptionsInBothDirections) {
  const struct {
    const char* name;
    size_t offset;
    int type;
  } names[] = {
      {"ptp_shared_memory", offsetof(FfmpegOptionContext, devArgs.ptp_shared_memory),
       AV_OPT_TYPE_BOOL},
      {"phc2sys_enable", offsetof(FfmpegOptionContext, devArgs.phc2sys_enable),
       AV_OPT_TYPE_BOOL},
      {"mac", offsetof(FfmpegOptionContext, devArgs.mac[MTL_PORT_P]), AV_OPT_TYPE_STRING},
      {"r_mac", offsetof(FfmpegOptionContext, devArgs.mac[MTL_PORT_R]),
       AV_OPT_TYPE_STRING},
  };
  for (const AVOption* options : {kTxOptions, kRxOptions}) {
    for (const auto& n : names) {
      SCOPED_TRACE(n.name);
      const AVOption* option = FindOption(options, n.name);
      ASSERT_NE(option, nullptr);
      EXPECT_EQ(option->offset, static_cast<int>(n.offset));
      EXPECT_EQ(option->type, n.type);
      if (n.type == AV_OPT_TYPE_BOOL) {
        EXPECT_EQ(option->default_val.i64, 0);
      }
      EXPECT_EQ(option->flags,
                options == kTxOptions ? kEncodingOptionFlag : kDecodingOptionFlag);
    }
  }
}

TEST_F(FfmpegMtlCommonTest, PtpSharedMemorySetsTheFlagAndNoTimeFunction) {
  StDevArgs args = {};
  args.ptp_shared_memory = 1;
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  EXPECT_TRUE(params->flags & MTL_FLAG_PTP_SHARED_MEMORY);
  EXPECT_FALSE(params->flags & MTL_FLAG_PTP_ENABLE);
  EXPECT_EQ(params->ptp_get_time_fn, nullptr);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, PtpSharedMemoryWithPtpEnableFails) {
  StDevArgs args = {};
  args.ptp_shared_memory = 1;
  args.ptp_enable = 1;
  int idx = -1;
  EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr);
}

TEST_F(FfmpegMtlCommonTest, MacGoesToTheMacAddrOfItsPort) {
  StDevArgs args = {};
  args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  args.port[MTL_PORT_R] = const_cast<char*>("0000:01:01.0");
  args.mac[MTL_PORT_R] = const_cast<char*>("02:4d:39:00:01:0A");
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&args, &idx);
  ASSERT_NE(handle, nullptr);
  const mtl_init_params* params = ut_ffmpeg_last_init_params();
  const uint8_t zero[MTL_MAC_ADDR_LEN] = {};
  const uint8_t mac[MTL_MAC_ADDR_LEN] = {0x02, 0x4d, 0x39, 0x00, 0x01, 0x0a};
  EXPECT_EQ(memcmp(params->port_params[0].mac_addr, zero, sizeof(zero)), 0);
  EXPECT_EQ(memcmp(params->port_params[1].mac_addr, mac, sizeof(mac)), 0);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}

TEST_F(FfmpegMtlCommonTest, AMacThatIsNotSixOctetsFails) {
  for (const char* mac : {"02:4d:39:00:01", "02:4d:39:00:01:0a:00", "02-4d-39-00-01-0a",
                          "02:4d:39:00:01:0g", "02:4d:39:00:01:0a ", ""}) {
    SCOPED_TRACE(mac);
    ut_ffmpeg_reset();
    StDevArgs args = {};
    args.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
    args.mac[MTL_PORT_P] = const_cast<char*>(mac);
    int idx = -1;
    EXPECT_EQ(ut_ffmpeg_get(&args, &idx), nullptr);
  }
}

TEST_F(FfmpegMtlCommonTest, SharedHandleRejectsDifferentOptIns) {
  StDevArgs first = {};
  first.port[MTL_PORT_P] = const_cast<char*>("0000:01:00.0");
  int idx = -1;
  mtl_handle handle = ut_ffmpeg_get(&first, &idx);
  ASSERT_NE(handle, nullptr);
  StDevArgs shared_memory = first;
  shared_memory.ptp_shared_memory = 1;
  EXPECT_EQ(ut_ffmpeg_get(&shared_memory, &idx), nullptr);
  StDevArgs mac = first;
  mac.mac[MTL_PORT_P] = const_cast<char*>("02:4d:39:00:01:0a");
  EXPECT_EQ(ut_ffmpeg_get(&mac, &idx), nullptr);
  ASSERT_EQ(ut_ffmpeg_put(handle), 0);
}
