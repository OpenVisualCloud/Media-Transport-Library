/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The payload type and ssrc check of every ST 2110-20/22 RX handler but the frame one
 * (which its own tests cover): a packet the session does not expect returns -EINVAL and
 * counts as a wrong payload type or a wrong ssrc, and nothing as received.
 */

#include <gtest/gtest.h>

#include <string>

#include "session/st20_harness.h"

namespace {

enum class Kind { kSt22, kRtp, kHdrSplit, kDetect };

struct Case {
  const char* name;
  Kind kind;
  bool ssrc; /* the session expects an ssrc, else a payload type */
};

class St20RxRtpCheckTest : public ::testing::TestWithParam<Case> {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    switch (GetParam().kind) {
      case Kind::kSt22:
        ut20_ctx_enable_st22(ctx_);
        break;
      case Kind::kRtp:
        ut20_ctx_enable_rtp(ctx_);
        break;
      case Kind::kHdrSplit:
        ASSERT_EQ(ut20_ctx_enable_hdr_split(ctx_, 4, true), 0);
        break;
      case Kind::kDetect:
        ASSERT_EQ(ut20_ctx_attach_st20(ctx_, true, 1920, 1080, ST_FPS_P59_94), 0);
        /* the packet must reach the detect handler, not fall back to the st20 one */
        ASSERT_STREQ(ut20_handle_burst(ctx_), "detect");
        break;
    }
    /* the packets carry payload type 0 and ssrc 0 */
    if (GetParam().ssrc)
      ut20_ctx_set_ssrc(ctx_, 0x1234);
    else
      ut20_ctx_set_pt(ctx_, 96);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }

  int FeedOne() {
    ut20_pkt p = {};
    p.port = MTL_SESSION_PORT_P;
    p.ts = 1000;
    p.row_length = 1260;
    switch (GetParam().kind) {
      case Kind::kSt22: {
        uint8_t payload[64] = {};
        return ut20_feed_st22_pkt(ctx_, 0, 1000, 0, false, payload, sizeof(payload),
                                  MTL_SESSION_PORT_P);
      }
      case Kind::kRtp:
        return ut20_feed_rtp_pkt(ctx_, 0, 0, 1000, MTL_SESSION_PORT_P);
      case Kind::kHdrSplit:
        return ut20_feed_hdr_split_pkt(ctx_, &p, 0);
      case Kind::kDetect:
        return ut20_feed_burst(ctx_, &p, 1, 1);
    }
    return 0;
  }
};

TEST_P(St20RxRtpCheckTest, UnexpectedPacketDrops) {
  EXPECT_EQ(FeedOne(), -EINVAL);
  EXPECT_EQ(ut20_stat_wrong_pt(ctx_), GetParam().ssrc ? 0u : 1u);
  EXPECT_EQ(ut20_stat_wrong_ssrc(ctx_), GetParam().ssrc ? 1u : 0u);
  EXPECT_EQ(ut20_stat_received(ctx_), 0u);
}

const Case kCases[] = {
    {"st22_pt", Kind::kSt22, false},
    {"st22_ssrc", Kind::kSt22, true},
    {"rtp_pt", Kind::kRtp, false},
    {"rtp_ssrc", Kind::kRtp, true},
    {"hdr_split_pt", Kind::kHdrSplit, false},
    {"hdr_split_ssrc", Kind::kHdrSplit, true},
    {"detect_pt", Kind::kDetect, false},
    {"detect_ssrc", Kind::kDetect, true},
};

INSTANTIATE_TEST_SUITE_P(Handlers, St20RxRtpCheckTest, ::testing::ValuesIn(kCases),
                         [](const ::testing::TestParamInfo<Case>& info) {
                           return std::string(info.param.name);
                         });

}  // namespace
