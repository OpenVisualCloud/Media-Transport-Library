/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The st22p pipelines keep the order of the frames when the codec is slower than the
 * stream and the buffers come free in another order.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='St22pFrameOrder*'
 */

#include <gtest/gtest.h>

#include <vector>

#include "pipeline/st22p_harness.h"
#include "pipeline/st22p_tx_harness.h"

namespace {

constexpr int kFrames = 3;

/* Frame 0 is sent and its buffer, the first one, takes frame 3. Frames 1 and 2 still
 * wait for the encoder. */
TEST(St22pFrameOrderTest, TxEncodesAndSendsInOrder) {
  ASSERT_EQ(0, ut22p_tx_init());
  ut22p_tx_ctx* ctx = ut22p_tx_ctx_create(kFrames);
  ASSERT_NE(nullptr, ctx);
  ut22p_tx_ctx_set_encoder(ctx);

  uint64_t next = 0;
  auto put = [&] {
    struct st_frame* frame = ut22p_tx_get_frame(ctx);
    ASSERT_NE(nullptr, frame);
    frame->timestamp = next++;
    ASSERT_EQ(0, ut22p_tx_put_frame(ctx, frame));
  };
  std::vector<uint64_t> encoded;
  std::vector<uint16_t> sent;
  auto encode_and_send = [&] {
    struct st22_encode_frame_meta* meta = ut22p_tx_encode_get_meta(ctx);
    ASSERT_NE(nullptr, meta);
    encoded.push_back(meta->src->timestamp);
    ASSERT_EQ(0, ut22p_tx_encode_put_meta(ctx, meta));
    uint16_t idx;
    ASSERT_EQ(0, ut22p_tx_next_frame(ctx, &idx));
    sent.push_back(idx);
    ASSERT_EQ(0, ut22p_tx_frame_done(ctx, idx));
  };

  for (int i = 0; i < kFrames; i++) put();
  encode_and_send();
  put();
  for (int i = 0; i < kFrames; i++) encode_and_send();
  EXPECT_EQ((std::vector<uint64_t>{0, 1, 2, 3}), encoded);
  EXPECT_EQ((std::vector<uint16_t>{0, 1, 2, 0}), sent);
  ut22p_tx_ctx_destroy(ctx);
}

/* The app holds the second buffer while frames 3 and 4 take the others. Then it comes
 * free for frame 5, between those two. */
class St22pFrameOrderRxTest : public ::testing::TestWithParam<bool> {};

TEST_P(St22pFrameOrderRxTest, AppGetsTheFramesInOrder) {
  const bool decoder = GetParam();
  ASSERT_EQ(0, ut22p_init());
  ut22p_ctx* ctx = ut22p_ctx_create(kFrames);
  ASSERT_NE(nullptr, ctx);
  if (decoder) ut22p_ctx_set_decoder(ctx);

  uint32_t next = 0;
  auto receive = [&] {
    ASSERT_EQ(0, ut22p_inject_frame(ctx, ST_FRAME_STATUS_COMPLETE, next++));
  };
  std::vector<uint64_t> decoded, got;
  auto decode = [&] {
    if (!decoder) return;
    struct st22_decode_frame_meta* meta = ut22p_decode_get_meta(ctx);
    ASSERT_NE(nullptr, meta);
    decoded.push_back(meta->src->timestamp);
    ASSERT_EQ(0, ut22p_decode_put_meta(ctx, meta));
  };
  auto get = [&] {
    struct st_frame* frame = ut22p_get_frame(ctx);
    if (frame) got.push_back(frame->timestamp);
    return frame;
  };

  struct st_frame* frames[kFrames];
  for (auto& frame : frames) {
    receive();
    decode();
    frame = get();
    ASSERT_NE(nullptr, frame);
  }
  ASSERT_EQ(0, ut22p_put_frame(ctx, frames[0]));
  receive();
  ASSERT_EQ(0, ut22p_put_frame(ctx, frames[2]));
  receive();
  ASSERT_EQ(0, ut22p_put_frame(ctx, frames[1]));
  receive();

  for (int i = 0; i < kFrames; i++) decode();
  for (int i = 0; i < kFrames; i++) ASSERT_NE(nullptr, get());
  const std::vector<uint64_t> in_order{0, 1, 2, 3, 4, 5};
  if (decoder) {
    EXPECT_EQ(in_order, decoded);
  }
  EXPECT_EQ(in_order, got);
  ut22p_ctx_destroy(ctx);
}

INSTANTIATE_TEST_SUITE_P(Path, St22pFrameOrderRxTest, ::testing::Bool(),
                         [](const auto& info) {
                           return info.param ? "Decoder" : "NoDecoder";
                         });

}  // namespace
