/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The numbers of mtl_session_get_status() that the pipelines read from their session and
 * count themselves.
 */

#include <gtest/gtest.h>

#include <memory>

#include "experimental/media_status_harness.h"

namespace {

constexpr uint64_t kNotCounted = MTL_NOT_COUNTED;

void ExpectLegs(const ut_pipe_numbers& n, bool rx) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    EXPECT_EQ(n.leg[i].pkts, UT_NUM_PKTS + i) << i;
    EXPECT_EQ(n.leg[i].bytes, UT_NUM_BYTES + i) << i;
    EXPECT_EQ(n.leg[i].pkts_missing, rx ? uint64_t{UT_NUM_MISSING} + i : kNotCounted)
        << i;
  }
  EXPECT_EQ(n.unrecovered, rx ? uint64_t{UT_NUM_UNRECOVERED} : kNotCounted);
}

template <typename Ctx>
using Own = std::unique_ptr<Ctx, void (*)(Ctx*)>;

TEST(MediaStatusRx, Video) {
  ASSERT_EQ(ut20p_init(), 0);
  Own<ut20p_ctx> c(ut20p_ctx_create(2), ut20p_ctx_destroy);
  ut20p_set_put_framebuff(nullptr, nullptr);
  ut_pipe_numbers n;
  ut20p_media_numbers(c.get(), false, &n);
  ExpectLegs(n, true);
  EXPECT_EQ(n.pkts_no_buffer, kNotCounted);
  EXPECT_EQ(n.incomplete, UT_NUM_INCOMPLETE);
  EXPECT_EQ(n.no_buffer, UT_NUM_NO_FRAME);
  EXPECT_EQ(n.ready, 0u);

  /* the converter plugin refuses a frame, and a third one has no room */
  ut20p_ctx_set_internal_converter(c.get());
  ut20p_set_frame_ready(c.get(), 0);
  auto* f = ut20p_convert_get_frame(c.get());
  ASSERT_NE(f, nullptr);
  ASSERT_EQ(ut20p_convert_put_frame(c.get(), f, -1), 0);
  EXPECT_EQ(ut20p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 1), 0);
  EXPECT_EQ(ut20p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 2), 0);
  EXPECT_LT(ut20p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 3), 0);
  ut20p_media_numbers(c.get(), false, &n);
  EXPECT_EQ(n.ready, 2u);
  EXPECT_EQ(n.codec, 1u);
  EXPECT_EQ(n.no_buffer, UT_NUM_NO_FRAME + 1);
}

TEST(MediaStatusRx, Compressed) {
  ASSERT_EQ(ut22p_init(), 0);
  Own<ut22p_ctx> c(ut22p_ctx_create(2), ut22p_ctx_destroy);
  ut22p_ctx_set_decoder(c.get());
  EXPECT_EQ(ut22p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 1), 0);
  EXPECT_EQ(ut22p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 2), 0);
  EXPECT_LT(ut22p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 3), 0);
  ut_pipe_numbers n;
  ut22p_media_numbers(c.get(), false, &n);
  ExpectLegs(n, true);
  EXPECT_EQ(n.pkts_no_buffer, kNotCounted);
  EXPECT_EQ(n.incomplete, UT_NUM_INCOMPLETE);
  EXPECT_EQ(n.no_buffer, UT_NUM_NO_FRAME + 1);
  EXPECT_EQ(n.ready, 2u);
  EXPECT_EQ(n.codec, 0u);
  ASSERT_EQ(ut22p_decode(c.get(), -1), 0);
  ASSERT_EQ(ut22p_decode(c.get(), 0), 0);
  ut22p_media_numbers(c.get(), false, &n);
  EXPECT_EQ(n.ready, 2u);
  EXPECT_EQ(n.codec, 1u);
}

/* Two cores then write the counters of the session with a plain ++, and the packets of
 * the second one are not counted for the leg. */
TEST(MediaStatusRx, VideoWithASecondPacketCore) {
  ASSERT_EQ(ut20p_init(), 0);
  Own<ut20p_ctx> c20(ut20p_ctx_create(2), ut20p_ctx_destroy);
  Own<ut22p_ctx> c22(ut22p_ctx_create(2), ut22p_ctx_destroy);
  EXPECT_EQ(ut20p_inject_frame(c20.get(), ST_FRAME_STATUS_COMPLETE, 1), 0);
  EXPECT_EQ(ut22p_inject_frame(c22.get(), ST_FRAME_STATUS_COMPLETE, 1), 0);
  ut_pipe_numbers n[2];
  ut20p_media_numbers(c20.get(), true, &n[0]);
  ut22p_media_numbers(c22.get(), true, &n[1]);
  for (auto& v : n) {
    for (auto& leg : v.leg) {
      EXPECT_EQ(leg.pkts, kNotCounted);
      EXPECT_EQ(leg.bytes, kNotCounted);
      EXPECT_EQ(leg.pkts_missing, kNotCounted);
    }
    EXPECT_EQ(v.unrecovered, kNotCounted);
    EXPECT_EQ(v.no_buffer, kNotCounted);
    EXPECT_EQ(v.incomplete, kNotCounted);
    EXPECT_EQ(v.ready, 1u);
  }
}

TEST(MediaStatusRx, Audio) {
  ASSERT_EQ(ut30p_init(), 0);
  Own<ut30p_ctx> c(ut30p_ctx_create(2), ut30p_ctx_destroy);
  EXPECT_EQ(ut30p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 1), 0);
  EXPECT_EQ(ut30p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 2), 0);
  EXPECT_LT(ut30p_inject_frame(c.get(), ST_FRAME_STATUS_COMPLETE, 3), 0);
  ut_pipe_numbers n;
  ut30p_media_numbers(c.get(), false, &n);
  ExpectLegs(n, true);
  EXPECT_EQ(n.pkts_no_buffer, UT_NUM_NO_FRAME);
  EXPECT_EQ(n.incomplete, UT_NUM_INCOMPLETE);
  EXPECT_EQ(n.ready, 2u);
  EXPECT_EQ(n.no_buffer, 1u);
}

TEST(MediaStatusRx, Anc) {
  ASSERT_EQ(ut40p_init(), 0);
  Own<ut40p_ctx> c(ut40p_ctx_create(2), ut40p_ctx_destroy);
  uint8_t udw[8] = {};
  for (uint32_t i = 0; i < 3; i++) {
    int ret = ut40p_inject_frame(c.get(), udw, ST_FRAME_STATUS_COMPLETE, false, i);
    EXPECT_EQ(ret < 0, i == 2);
  }
  ut_pipe_numbers n;
  ut40p_media_numbers(c.get(), false, &n);
  ExpectLegs(n, true);
  EXPECT_EQ(n.pkts_no_buffer, UT_NUM_NO_FRAME);
  EXPECT_EQ(n.incomplete, 0u);
  EXPECT_EQ(n.ready, 2u);
  EXPECT_EQ(n.no_buffer, 1u);
}

TEST(MediaStatusTx, EachPipeline) {
  ASSERT_EQ(ut20p_tx_init(), 0);
  Own<ut20p_tx_ctx> c20(ut20p_tx_ctx_create(2), ut20p_tx_ctx_destroy);
  Own<ut22p_tx_ctx> c22(ut22p_tx_ctx_create(2), ut22p_tx_ctx_destroy);
  Own<ut30p_tx_ctx> c30(ut30p_tx_ctx_create(2), ut30p_tx_ctx_destroy);
  Own<ut40p_tx_ctx> c40(ut40p_tx_ctx_create(2), ut40p_tx_ctx_destroy);
  ut_pipe_numbers n[4];
  ut20p_tx_media_numbers(c20.get(), false, &n[0]);
  ut22p_tx_media_numbers(c22.get(), false, &n[1]);
  ut30p_tx_media_numbers(c30.get(), false, &n[2]);
  ut40p_tx_media_numbers(c40.get(), false, &n[3]);
  for (int i = 0; i < 4; i++) {
    SCOPED_TRACE(i);
    ExpectLegs(n[i], false);
    EXPECT_EQ(n[i].pkts_no_buffer, kNotCounted);
  }

  /* with rate limit the packets and bytes of the session have the padding too */
  ut30p_tx_media_numbers(c30.get(), true, &n[2]);
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    EXPECT_EQ(n[2].leg[i].pkts, UT_NUM_BUILT + i);
    EXPECT_EQ(n[2].leg[i].bytes, uint64_t{UT_NUM_PKT_SIZE} * (UT_NUM_BUILT + i));
  }
}

TEST(MediaStatusTx, APluginThatFailsIsTheCause) {
  ASSERT_EQ(ut20p_tx_init(), 0);
  Own<ut22p_tx_ctx> c22(ut22p_tx_ctx_create(2), ut22p_tx_ctx_destroy);
  ut22p_tx_ctx_set_encoder(c22.get());
  ut22p_tx_count_ends(c22.get());
  auto* f = ut22p_tx_get_frame(c22.get());
  ASSERT_NE(f, nullptr);
  ASSERT_EQ(ut22p_tx_put_frame(c22.get(), f), 0);
  ASSERT_EQ(ut22p_tx_encode(c22.get(), -1), 0);
  EXPECT_EQ(ut22p_tx_ended(c22.get(), MTL_CAUSE_CODEC), 1u);
  EXPECT_EQ(ut22p_tx_ended(c22.get(), MTL_CAUSE_NONE), 0u);

  Own<ut20p_tx_ctx> c20(ut20p_tx_ctx_create(2), ut20p_tx_ctx_destroy);
  ut20p_tx_ctx_set_plugin_converter(c20.get());
  ut20p_tx_count_ends(c20.get());
  f = ut20p_tx_get_frame(c20.get());
  ASSERT_NE(f, nullptr);
  ut20p_tx_set_frame_ready(c20.get(), ut20p_tx_frame_idx(f));
  auto* convert = ut20p_tx_convert_get_frame(c20.get());
  ASSERT_NE(convert, nullptr);
  ASSERT_EQ(ut20p_tx_convert_put_frame(c20.get(), convert, -1), 0);
  EXPECT_EQ(ut20p_tx_ended(c20.get(), MTL_CAUSE_CODEC), 1u);
  EXPECT_EQ(ut20p_tx_ended(c20.get(), MTL_CAUSE_NONE), 0u);
}

}  // namespace
