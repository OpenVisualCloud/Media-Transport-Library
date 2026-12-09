/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * ST20p (video) TX ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE: a slot goes back to
 * FREE only once the transport is done with it and the app has called
 * st20p_tx_notify_ext_frame_free() for it, once, from notify_frame_done or later.
 * Without a converter notify_frame_done fires after transmit; with one, internal
 * or plugin, at conversion, before transmit. A release from inside the callback
 * that lets the producer get the same slot again must not cost the next frame
 * its notify_frame_done.
 */

#include <gtest/gtest.h>

#include "pipeline/st20p_tx_harness.h"

namespace {

struct CallbackCtx {
  ut20p_tx_ctx* tx_ctx;
  int call_count = 0;
  struct st_frame* next_cycle_frame = nullptr;
};

int OnFrameDone(void* priv, struct st_frame* frame) {
  auto* cb = static_cast<CallbackCtx*>(priv);
  cb->call_count++;

  /* release the ext buffer, exactly as EXT_FRAME_MANUAL_RELEASE intends. */
  ut20p_tx_notify_ext_frame_free(cb->tx_ctx, ut20p_tx_frame_idx(frame));

  if (cb->call_count == 1) {
    /* pull the next frame immediately, as a tight producer loop would once
     * woken by the release above. */
    cb->next_cycle_frame = ut20p_tx_get_frame(cb->tx_ctx);
  }

  return 0;
}

int OnFrameDoneReleaseOnly(void* priv, struct st_frame* frame) {
  auto* cb = static_cast<CallbackCtx*>(priv);
  cb->call_count++;
  ut20p_tx_notify_ext_frame_free(cb->tx_ctx, ut20p_tx_frame_idx(frame));
  return 0;
}

int OnFrameDoneCountOnly(void* priv, struct st_frame* frame) {
  (void)frame;
  auto* cb = static_cast<CallbackCtx*>(priv);
  cb->call_count++;
  return 0;
}

/* Releases the slot from inside the callback, as the GStreamer sink does. */
struct FreeInCallbackCtx {
  ut20p_tx_ctx* tx_ctx;
  int call_count = 0;
  int free_ret = 0;
};

int OnFrameDoneFree(void* priv, struct st_frame* frame) {
  auto* cb = static_cast<FreeInCallbackCtx*>(priv);
  cb->call_count++;
  cb->free_ret = ut20p_tx_notify_ext_frame_free(cb->tx_ctx, ut20p_tx_frame_idx(frame));
  return 0;
}

}  // namespace

TEST(St20PipelineTxExtFrameRelease, DoneNotSkippedAcrossReusedSlot) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";

  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  ut20p_tx_ctx_set_manual_release(ctx);

  CallbackCtx cb_ctx;
  cb_ctx.tx_ctx = ctx;
  ut20p_tx_set_notify_frame_done(ctx, OnFrameDone, &cb_ctx);

  /* cycle 1: get -> put -> next -> done. done's callback releases the slot
   * and immediately claims it again for cycle 2. */
  struct st_frame* frame1 = ut20p_tx_get_frame(ctx);
  ASSERT_NE(frame1, nullptr);
  ASSERT_EQ(ut20p_tx_put_frame(ctx, frame1), 0);
  uint16_t idx;
  ASSERT_EQ(ut20p_tx_next_frame(ctx, &idx), 0);
  ASSERT_EQ(ut20p_tx_frame_done(ctx, idx), 0);

  ASSERT_EQ(cb_ctx.call_count, 1) << "cycle 1 must notify exactly once";
  ASSERT_NE(cb_ctx.next_cycle_frame, nullptr)
      << "cycle 2 should have claimed the slot cycle 1's callback just freed";

  int idx0 = ut20p_tx_frame_idx(frame1);
  ASSERT_EQ(ut20p_tx_frame_stat(ctx, idx0),
            5 /* IN_USER: reclaimed by cycle 2's get_frame */);

  /* cycle 2: put -> next -> done, using the frame claimed from inside cycle
   * 1's callback. This is a genuinely new, fully-transmitted frame and must
   * get its own notify_frame_done call. */
  struct st_frame* frame2 = cb_ctx.next_cycle_frame;
  ASSERT_EQ(ut20p_tx_put_frame(ctx, frame2), 0);
  ASSERT_EQ(ut20p_tx_next_frame(ctx, &idx), 0);
  ASSERT_EQ(ut20p_tx_frame_done(ctx, idx), 0);

  EXPECT_EQ(cb_ctx.call_count, 2)
      << "cycle 2 completed transmission but notify_frame_done was silently "
         "skipped: frame_done_cb_called was clobbered back to true by cycle "
         "1's post-callback write racing cycle 2's get_frame() reset";
  EXPECT_EQ(ut20p_tx_frame_stat(ctx, idx0),
            0 /* FREE: cycle 2 released, nothing reclaims it */);

  ut20p_tx_ctx_destroy(ctx);
}

TEST(St20PipelineTxExtFrameRelease, NotifyFreeOnNonInUserFrameReturnsError) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";

  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  ut20p_tx_ctx_set_manual_release(ctx);

  /* freshly created framebuffer starts FREE, not IN_USER. */
  EXPECT_LT(ut20p_tx_notify_ext_frame_free(ctx, 0), 0);

  ut20p_tx_ctx_destroy(ctx);
}

TEST(St20PipelineTxExtFrameRelease, NCycleReuseNoDrift) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";

  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  ut20p_tx_ctx_set_manual_release(ctx);

  CallbackCtx cb_ctx;
  cb_ctx.tx_ctx = ctx;
  ut20p_tx_set_notify_frame_done(ctx, OnFrameDoneReleaseOnly, &cb_ctx);

  constexpr int kCycles = 5;
  for (int c = 0; c < kCycles; c++) {
    struct st_frame* frame = ut20p_tx_get_frame(ctx);
    ASSERT_NE(frame, nullptr) << "cycle " << c;
    int idx0 = ut20p_tx_frame_idx(frame);

    ASSERT_EQ(ut20p_tx_put_frame(ctx, frame), 0) << "cycle " << c;
    uint16_t idx;
    ASSERT_EQ(ut20p_tx_next_frame(ctx, &idx), 0) << "cycle " << c;
    ASSERT_EQ(ut20p_tx_frame_done(ctx, idx), 0) << "cycle " << c;

    EXPECT_EQ(cb_ctx.call_count, c + 1) << "cycle " << c;
    EXPECT_EQ(ut20p_tx_frame_stat(ctx, idx0), 0 /* FREE */) << "cycle " << c;
  }

  ut20p_tx_ctx_destroy(ctx);
}

namespace {

constexpr int kFree = 0;
constexpr int kConverted = 3;
constexpr int kInUser = 5;

enum class Converter { kInternal, kPlugin };

/* A one-framebuffer converting session, internal converter or converter plugin. */
class St20PipelineTxConverterRelease : public ::testing::TestWithParam<Converter> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";
    ctx_ = ut20p_tx_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    if (GetParam() == Converter::kInternal)
      ut20p_tx_ctx_set_internal_converter(ctx_);
    else
      ut20p_tx_ctx_set_plugin_converter(ctx_);
    ut20p_tx_wire_frame(ctx_, 0)->data_size = 256;
    count_.tx_ctx = ctx_;
    free_.tx_ctx = ctx_;
  }

  void TearDown() override {
    if (!ctx_) return;
    ut20p_tx_set_notify_frame_done(ctx_, nullptr, nullptr);
    ut20p_tx_ctx_destroy(ctx_);
  }

  void CountDone() {
    ut20p_tx_set_notify_frame_done(ctx_, OnFrameDoneCountOnly, &count_);
  }

  void FreeInDone() {
    ut20p_tx_set_notify_frame_done(ctx_, OnFrameDoneFree, &free_);
  }

  /* get_frame, then put and convert it as the session's converter does */
  void Put(int result = 0) {
    struct st_frame* frame = ut20p_tx_get_frame(ctx_);
    ASSERT_NE(frame, nullptr);
    frame->tfmt = ST10_TIMESTAMP_FMT_TAI;
    frame->timestamp = 0;
    if (GetParam() == Converter::kInternal) {
      struct st_ext_frame ext_frame = {};
      ext_frame.addr[0] = buf_;
      ext_frame.linesize[0] = 128; /* UYVY, 64px * 2 bytes/px */
      ext_frame.size = sizeof(buf_);
      ASSERT_EQ(ut20p_tx_put_ext_frame(ctx_, frame, &ext_frame), 0);
    } else {
      ut20p_tx_set_frame_ready(ctx_, ut20p_tx_frame_idx(frame));
      struct st20_convert_frame_meta* meta = ut20p_tx_convert_get_frame(ctx_);
      ASSERT_NE(meta, nullptr);
      ASSERT_EQ(ut20p_tx_convert_put_frame(ctx_, meta, result), 0);
    }
  }

  void Transmit() {
    uint16_t idx = 1;
    ASSERT_EQ(ut20p_tx_next_frame(ctx_, &idx), 0);
    ASSERT_EQ(idx, 0);
    ASSERT_EQ(ut20p_tx_frame_done(ctx_, idx), 0);
  }

  ut20p_tx_ctx* ctx_ = nullptr;
  CallbackCtx count_;
  FreeInCallbackCtx free_;
  uint8_t buf_[256] = {};
};

}  // namespace

TEST_P(St20PipelineTxConverterRelease, TransmittedFrameWaitsForRelease) {
  ut20p_tx_ctx_set_manual_release(ctx_);
  CountDone();
  Put();
  ASSERT_EQ(count_.call_count, 1);
  Transmit();

  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kInUser);
  EXPECT_EQ(ut20p_tx_get_frame(ctx_), nullptr) << "slot handed out before its release";
  EXPECT_EQ(ut20p_tx_notify_ext_frame_free(ctx_, 0), 0);
  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kFree);
  EXPECT_EQ(count_.call_count, 1);
}

TEST_P(St20PipelineTxConverterRelease, ReleaseInCallbackFreesSlotAtTransmit) {
  ut20p_tx_ctx_set_manual_release(ctx_);
  FreeInDone();
  Put();
  ASSERT_EQ(free_.call_count, 1);
  EXPECT_EQ(free_.free_ret, 0);
  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kConverted);

  Transmit();
  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kFree);
  EXPECT_EQ(free_.call_count, 1) << "frame_done must not notify again";
}

TEST_P(St20PipelineTxConverterRelease, SecondReleaseAfterTransmitFails) {
  ut20p_tx_ctx_set_manual_release(ctx_);
  CountDone();
  Put();
  Transmit();
  ASSERT_EQ(ut20p_tx_notify_ext_frame_free(ctx_, 0), 0);

  EXPECT_EQ(ut20p_tx_notify_ext_frame_free(ctx_, 0), -EIO);
  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kFree);
}

TEST_P(St20PipelineTxConverterRelease, SecondReleaseBeforeTransmitFails) {
  ut20p_tx_ctx_set_manual_release(ctx_);
  FreeInDone();
  Put();
  ASSERT_EQ(free_.free_ret, 0);

  EXPECT_EQ(ut20p_tx_notify_ext_frame_free(ctx_, 0), -EIO);
  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kConverted) << "freed before transmit";
  Transmit();
  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kFree);
}

TEST_P(St20PipelineTxConverterRelease, LateDroppedFrameWaitsForRelease) {
  ut20p_tx_ctx_set_manual_release(ctx_);
  ut20p_tx_ctx_set_drop_when_late(ctx_, 1000, 1000);
  CountDone();
  Put();
  uint16_t idx;
  ASSERT_EQ(ut20p_tx_next_frame(ctx_, &idx), -EBUSY) << "late frame not dropped";

  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kInUser);
  EXPECT_EQ(ut20p_tx_notify_ext_frame_free(ctx_, 0), 0);
  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kFree);
  EXPECT_EQ(count_.call_count, 1);
}

TEST_P(St20PipelineTxConverterRelease, ReleaseInCallbackFreesLateDroppedSlot) {
  ut20p_tx_ctx_set_manual_release(ctx_);
  ut20p_tx_ctx_set_drop_when_late(ctx_, 1000, 1000);
  FreeInDone();
  Put();
  ASSERT_EQ(free_.free_ret, 0);
  uint16_t idx;
  ASSERT_EQ(ut20p_tx_next_frame(ctx_, &idx), -EBUSY) << "late frame not dropped";

  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kFree);
  EXPECT_EQ(free_.call_count, 1);
}

TEST_P(St20PipelineTxConverterRelease, WithoutManualReleaseSlotFreesAtTransmit) {
  CountDone();
  Put();
  Transmit();

  EXPECT_EQ(ut20p_tx_frame_stat(ctx_, 0), kFree);
  EXPECT_EQ(ut20p_tx_notify_ext_frame_free(ctx_, 0), 0);
  EXPECT_EQ(count_.call_count, 1);
}

INSTANTIATE_TEST_SUITE_P(Converters, St20PipelineTxConverterRelease,
                         ::testing::Values(Converter::kInternal, Converter::kPlugin),
                         [](const ::testing::TestParamInfo<Converter>& info) {
                           return info.param == Converter::kInternal ? "Internal"
                                                                     : "Plugin";
                         });

TEST(St20PipelineTxExtFrameRelease, PluginConvertFailureWaitsForRelease) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  ut20p_tx_ctx_set_plugin_converter(ctx);
  ut20p_tx_ctx_set_manual_release(ctx);

  struct st_frame* frame = ut20p_tx_get_frame(ctx);
  ASSERT_NE(frame, nullptr);
  ut20p_tx_set_frame_ready(ctx, 0);
  struct st20_convert_frame_meta* meta = ut20p_tx_convert_get_frame(ctx);
  ASSERT_NE(meta, nullptr);
  ASSERT_EQ(ut20p_tx_convert_put_frame(ctx, meta, -EIO), 0);

  EXPECT_EQ(ut20p_tx_frame_stat(ctx, 0), kInUser);
  EXPECT_EQ(ut20p_tx_notify_ext_frame_free(ctx, 0), 0);
  EXPECT_EQ(ut20p_tx_frame_stat(ctx, 0), kFree);

  ut20p_tx_ctx_destroy(ctx);
}

TEST(St20PipelineTxExtFrameRelease, InternalConverterPutFrameWaitsForRelease) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  struct st20p_tx_ops ops = {};
  ops.input_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
  ops.width = 64;
  ops.height = 2;
  ops.flags = ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE;
  ut20p_tx_ctx_set_spr_tuning(ctx, false);
  ASSERT_EQ(ut20p_tx_ctx_set_wire_frames(ctx, &ops), 0);
  CallbackCtx cb_ctx;
  cb_ctx.tx_ctx = ctx;
  ut20p_tx_set_notify_frame_done(ctx, OnFrameDoneCountOnly, &cb_ctx);

  struct st_frame* frame = ut20p_tx_get_frame(ctx);
  ASSERT_NE(frame, nullptr);
  ASSERT_EQ(ut20p_tx_put_frame(ctx, frame), 0);
  uint16_t idx;
  ASSERT_EQ(ut20p_tx_next_frame(ctx, &idx), 0);
  ASSERT_EQ(ut20p_tx_frame_done(ctx, idx), 0);
  ASSERT_EQ(cb_ctx.call_count, 1);

  EXPECT_EQ(ut20p_tx_frame_stat(ctx, 0), kInUser);
  EXPECT_EQ(ut20p_tx_notify_ext_frame_free(ctx, 0), 0);
  EXPECT_EQ(ut20p_tx_frame_stat(ctx, 0), kFree);

  ut20p_tx_set_notify_frame_done(ctx, nullptr, nullptr);
  ut20p_tx_ctx_destroy(ctx);
}

TEST(St20PipelineTxExtFrameRelease, DeriveReleaseInCallbackFreesLateDroppedSlot) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(1);
  ASSERT_NE(ctx, nullptr);
  ut20p_tx_ctx_set_manual_release(ctx);
  ut20p_tx_ctx_set_drop_when_late(ctx, 1000, 1000);
  FreeInCallbackCtx free_ctx;
  free_ctx.tx_ctx = ctx;
  ut20p_tx_set_notify_frame_done(ctx, OnFrameDoneFree, &free_ctx);

  struct st_frame* frame = ut20p_tx_get_frame(ctx);
  ASSERT_NE(frame, nullptr);
  frame->tfmt = ST10_TIMESTAMP_FMT_TAI;
  frame->timestamp = 0;
  ASSERT_EQ(ut20p_tx_put_frame(ctx, frame), 0);
  uint16_t idx;
  ASSERT_EQ(ut20p_tx_next_frame(ctx, &idx), -EBUSY) << "late frame not dropped";

  EXPECT_EQ(free_ctx.call_count, 1);
  EXPECT_EQ(free_ctx.free_ret, 0) << "release inside the DROPPED callback failed";
  EXPECT_EQ(ut20p_tx_frame_stat(ctx, 0), kFree) << "late-dropped slot lost";

  ut20p_tx_set_notify_frame_done(ctx, nullptr, nullptr);
  ut20p_tx_ctx_destroy(ctx);
}
