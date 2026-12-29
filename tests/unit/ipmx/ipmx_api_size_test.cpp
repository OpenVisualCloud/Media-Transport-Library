/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The size argument of the public IPMX getters: an application built with an older or a
 * newer ipmx_api.h than the library passes a struct of another size. The library writes
 * nothing past that size and zeroes the members only the application knows.
 */

#include <errno.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#include "ipmx/ipmx_api.h"
#include "ipmx/ipmx_sr_harness.h"
#include "ipmx/ipmx_sr_rx_harness.h"
#include "session/st20/st20_rx_test_base.h"

namespace {

using Bytes = std::vector<uint8_t>;
/* a getter, its struct at buf */
using Getter = std::function<int(void* buf, size_t size)>;

constexpr uint8_t kUntouched = 0xee;
constexpr size_t kGuard = 32;
constexpr uint8_t kSip[4] = {192, 168, 1, 10};
constexpr uint32_t kSsrc = 0x12345678;
constexpr uint16_t kUdpPort = 20000;

bool AllAre(const Bytes& buf, size_t from, size_t to, uint8_t value) {
  return std::all_of(buf.begin() + from, buf.begin() + to,
                     [value](uint8_t b) { return b == value; });
}

/* get, whose struct has full bytes in this library, returns ret for every size but 0 */
void ExpectSizeHonoured(const Getter& get, size_t full, int ret = 0) {
  Bytes now(full);
  ASSERT_EQ(get(now.data(), full), ret);

  for (size_t size : {(size_t)1, full / 2, full - 1, full, full + 1, full + 24}) {
    SCOPED_TRACE(size);
    const size_t known = std::min(size, full);
    Bytes buf(full + kGuard, kUntouched);
    EXPECT_EQ(get(buf.data(), size), ret);
    EXPECT_TRUE(std::equal(now.begin(), now.begin() + known, buf.begin()));
    EXPECT_TRUE(AllAre(buf, known, size, 0));
    EXPECT_TRUE(AllAre(buf, size, buf.size(), kUntouched));
  }

  Bytes buf(full, kUntouched);
  EXPECT_EQ(get(buf.data(), 0), -EINVAL);
  EXPECT_TRUE(AllAre(buf, 0, full, kUntouched));
  EXPECT_EQ(get(nullptr, full), -EINVAL);
}

/* false for the session API, true for the pipeline API */
class IpmxApiSizeTest : public ::testing::TestWithParam<bool> {};

TEST_P(IpmxApiSizeTest, St20TxInfo) {
  ut_sr_ctx* ctx = ut_sr_create(kSip, kSsrc, kUdpPort);
  ASSERT_NE(ctx, nullptr);
  ASSERT_EQ(ut_sr_attach(ctx), 0);
  ExpectSizeHonoured(
      [&](void* buf, size_t size) {
        return ut_sr_api_get_info(ctx, GetParam(), (struct ipmx_tx_info*)buf, size);
      },
      sizeof(struct ipmx_tx_info));
  ut_sr_destroy(ctx);
}

TEST_P(IpmxApiSizeTest, St22TxInfo) {
  ut_sr_ctx* ctx = ut_sr_create(kSip, kSsrc, kUdpPort);
  ASSERT_NE(ctx, nullptr);
  ASSERT_EQ(ut_sr_set_st22(ctx, ST20_FMT_RGB_10BIT, 1920 * 1080 * 3 / 8, 1200), 0);
  ASSERT_EQ(ut_sr_attach(ctx), 0);
  ExpectSizeHonoured(
      [&](void* buf, size_t size) {
        return ut_sr_api_st22_get_info(ctx, GetParam(), true, (struct ipmx_tx_info*)buf,
                                       size);
      },
      sizeof(struct ipmx_tx_info));
  ut_sr_destroy(ctx);
}

/* -EBUSY comes with the counters, here of one malformed packet */
TEST_P(IpmxApiSizeTest, RxSrInfo) {
  ut_srrx_ctx* ctx = ut_srrx_create(1, ST20_RX_FLAG_IPMX);
  ASSERT_NE(ctx, nullptr);
  ASSERT_EQ(ut_srrx_attach(ctx), 0);
  const uint8_t not_rtcp[8] = {0};
  ASSERT_EQ(ut_srrx_push(ctx, 0, not_rtcp, sizeof(not_rtcp)), 0);
  ASSERT_EQ(ut_srrx_poll(ctx, 0), 1);
  ExpectSizeHonoured(
      [&](void* buf, size_t size) {
        auto* get = GetParam() ? ut_srrx_api_get_pipeline : ut_srrx_api_get;
        return get(ctx, 0, (struct ipmx_rx_sr_info*)buf, size, true);
      },
      sizeof(struct ipmx_rx_sr_info), -EBUSY);
  ExpectSizeHonoured(
      [&](void* buf, size_t size) {
        auto* get = GetParam() ? ut_srrx_api_get_st22p : ut_srrx_api_get_st22;
        return get(ctx, 0, (struct ipmx_rx_sr_info*)buf, size, true);
      },
      sizeof(struct ipmx_rx_sr_info), -EBUSY);
  ut_srrx_destroy(ctx);
}

class IpmxApiTpSizeTest : public St20RxBaseTest {
 protected:
  int num_port() const override {
    return 1;
  }
};

TEST_F(IpmxApiTpSizeTest, RxTpStat) {
  ut20_ctx_add_flags(ctx_, ST20_RX_FLAG_IPMX);
  ASSERT_EQ(ut20_ctx_enable_timing_parser(ctx_, /*interlaced=*/false), 0);
  for (bool pipeline : {false, true}) {
    SCOPED_TRACE(pipeline);
    ExpectSizeHonoured(
        [&](void* buf, size_t size) {
          return ut20_ipmx_api_tp_stat(ctx_, pipeline, MTL_SESSION_PORT_P,
                                       (struct ipmx_rx_tp_stat*)buf, size);
        },
        sizeof(struct ipmx_rx_tp_stat));
  }
}

INSTANTIATE_TEST_SUITE_P(Apis, IpmxApiSizeTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return std::string(info.param ? "Pipeline" : "Session");
                         });

}  // namespace
