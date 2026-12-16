/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <climits>
#include <cstddef>
#include <cstring>
#include <thread>

#include "mtl_common_harness.h"
#define MTL_FFMPEG_UNIT_TEST
#include "../mtl_common.h"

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

TEST_F(FfmpegMtlCommonTest, RxSessionOnlyExplicitPortsRemainSupported) {
  StDevArgs dev_args = {};
  StRxSessionPortArgs rx_args = {};
  rx_args.port[MTL_SESSION_PORT_P] = const_cast<char*>("kernel:eth0");
  rx_args.port[MTL_SESSION_PORT_R] = const_cast<char*>("kernel:eth1");
  st_rx_port rx_port = {};

  ASSERT_EQ(rx_port.num_port, 0);
  ASSERT_EQ(rx_port.port[MTL_SESSION_PORT_P][0], '\0');
  ASSERT_EQ(ut_ffmpeg_parse_rx_port(&dev_args, &rx_args, &rx_port), 0);
  ASSERT_EQ(rx_port.num_port, 2);
  EXPECT_STREQ(rx_port.port[MTL_SESSION_PORT_P], "kernel:eth0");
  EXPECT_STREQ(rx_port.port[MTL_SESSION_PORT_R], "kernel:eth1");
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
