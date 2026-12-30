/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * A frame the transport could not send is told to the app as dropped and counts in
 * stat_frames_dropped, not in stat_frames_sent.
 */

#include <gtest/gtest.h>

#include <vector>

#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st22p_tx_harness.h"
#include "pipeline/st30p_tx_harness.h"
#include "pipeline/st40p_tx_harness.h"

namespace {

using Statuses = std::vector<enum st_frame_status>;
const Statuses kSentThenDropped = {ST_FRAME_STATUS_COMPLETE, ST_FRAME_STATUS_DROPPED,
                                   ST_FRAME_STATUS_DROPPED};

template <typename Frame>
int OnFrameDone(void* priv, Frame* frame) {
  static_cast<Statuses*>(priv)->push_back(frame->status);
  return 0;
}

template <typename Ctx, typename Frame>
void PutAndEnd(Ctx* ctx, Frame* (*get_frame)(Ctx*), int (*put_frame)(Ctx*, Frame*),
               int (*next_frame)(Ctx*, uint16_t*),
               int (*frame_done)(Ctx*, uint16_t, enum st_frame_status)) {
  for (enum st_frame_status status : kSentThenDropped) {
    Frame* frame = get_frame(ctx);
    ASSERT_NE(frame, nullptr);
    ASSERT_EQ(put_frame(ctx, frame), 0);
    uint16_t idx;
    ASSERT_EQ(next_frame(ctx, &idx), 0);
    ASSERT_EQ(frame_done(ctx, idx, status), 0);
  }
}

}  // namespace

TEST(PipelineTxFrameStatus, St20pTellsAndCountsAnUnsentFrameAsDropped) {
  ASSERT_EQ(ut20p_tx_init(), 0) << "EAL init failed";
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(2);
  ASSERT_NE(ctx, nullptr);
  Statuses told;
  ut20p_tx_set_notify_frame_done(ctx, OnFrameDone<struct st_frame>, &told);

  PutAndEnd(ctx, ut20p_tx_get_frame, ut20p_tx_put_frame, ut20p_tx_next_frame,
            ut20p_tx_frame_done_status);

  EXPECT_EQ(told, kSentThenDropped);
  uint64_t sent, dropped;
  ut20p_tx_frames_counted(ctx, &sent, &dropped);
  EXPECT_EQ(sent, 1u);
  EXPECT_EQ(dropped, 2u);
  ut20p_tx_ctx_destroy(ctx);
}

TEST(PipelineTxFrameStatus, St22pTellsAnUnsentFrameAsDropped) {
  ASSERT_EQ(ut22p_tx_init(), 0) << "EAL init failed";
  ut22p_tx_ctx* ctx = ut22p_tx_ctx_create(2);
  ASSERT_NE(ctx, nullptr);
  Statuses told;
  ut22p_tx_set_notify_frame_done(ctx, OnFrameDone<struct st_frame>, &told);

  PutAndEnd(ctx, ut22p_tx_get_frame, ut22p_tx_put_frame, ut22p_tx_next_frame,
            ut22p_tx_frame_done_status);

  EXPECT_EQ(told, kSentThenDropped);
  ut22p_tx_ctx_destroy(ctx);
}

TEST(PipelineTxFrameStatus, St30pTellsAndCountsAnUnsentFrameAsDropped) {
  ASSERT_EQ(ut30p_tx_init(), 0) << "EAL init failed";
  ut30p_tx_ctx* ctx = ut30p_tx_ctx_create(2);
  ASSERT_NE(ctx, nullptr);
  Statuses told;
  ut30p_tx_set_notify_frame_done(ctx, OnFrameDone<struct st30_frame>, &told);

  PutAndEnd(ctx, ut30p_tx_get_frame, ut30p_tx_put_frame, ut30p_tx_next_frame,
            ut30p_tx_frame_done_status);

  EXPECT_EQ(told, kSentThenDropped);
  uint64_t sent, dropped;
  ut30p_tx_frames_counted(ctx, &sent, &dropped);
  EXPECT_EQ(sent, 1u);
  EXPECT_EQ(dropped, 2u);
  ut30p_tx_ctx_destroy(ctx);
}

TEST(PipelineTxFrameStatus, St40pTellsAndCountsAnUnsentFrameAsDropped) {
  ASSERT_EQ(ut40p_tx_init(), 0) << "EAL init failed";
  ut40p_tx_ctx* ctx = ut40p_tx_ctx_create(2);
  ASSERT_NE(ctx, nullptr);
  Statuses told;
  ut40p_tx_set_notify_frame_done(ctx, OnFrameDone<struct st40_frame_info>, &told);

  PutAndEnd(ctx, ut40p_tx_get_frame, ut40p_tx_put_frame, ut40p_tx_next_frame,
            ut40p_tx_frame_done_status);

  EXPECT_EQ(told, kSentThenDropped);
  uint64_t sent, dropped;
  ut40p_tx_frames_counted(ctx, &sent, &dropped);
  EXPECT_EQ(sent, 1u);
  EXPECT_EQ(dropped, 2u);
  ut40p_tx_ctx_destroy(ctx);
}

static int OnEvent(void* priv, enum st_event event, void* args) {
  (void)args;
  static_cast<std::vector<enum st_event>*>(priv)->push_back(event);
  return 0;
}

TEST(PipelineTxEvent, St30pForwardsTheTransportEvent) {
  ASSERT_EQ(ut30p_tx_init(), 0) << "EAL init failed";
  ut30p_tx_ctx* ctx = ut30p_tx_ctx_create(2);
  ASSERT_NE(ctx, nullptr);
  std::vector<enum st_event> events;

  EXPECT_EQ(ut30p_tx_transport_event(ctx, true, OnEvent, &events, ST_EVENT_FATAL_ERROR),
            0);
  EXPECT_EQ(events, std::vector<enum st_event>{ST_EVENT_FATAL_ERROR});
  EXPECT_EQ(ut30p_tx_transport_event(ctx, true, nullptr, nullptr, ST_EVENT_FATAL_ERROR),
            -ENOENT);
  /* an app built before the field: what the library finds there is no callback */
  EXPECT_EQ(ut30p_tx_transport_event(ctx, false, OnEvent, &events, ST_EVENT_FATAL_ERROR),
            -ENOENT);
  ut30p_tx_ctx_destroy(ctx);
}

TEST(PipelineTxEvent, St40pForwardsTheTransportEvent) {
  ASSERT_EQ(ut40p_tx_init(), 0) << "EAL init failed";
  ut40p_tx_ctx* ctx = ut40p_tx_ctx_create(2);
  ASSERT_NE(ctx, nullptr);
  std::vector<enum st_event> events;

  EXPECT_EQ(ut40p_tx_transport_event(ctx, true, OnEvent, &events, ST_EVENT_FATAL_ERROR),
            0);
  EXPECT_EQ(events, std::vector<enum st_event>{ST_EVENT_FATAL_ERROR});
  EXPECT_EQ(ut40p_tx_transport_event(ctx, true, nullptr, nullptr, ST_EVENT_FATAL_ERROR),
            -ENOENT);
  /* an app built before the field: what the library finds there is no callback */
  EXPECT_EQ(ut40p_tx_transport_event(ctx, false, OnEvent, &events, ST_EVENT_FATAL_ERROR),
            -ENOENT);
  ut40p_tx_ctx_destroy(ctx);
}
