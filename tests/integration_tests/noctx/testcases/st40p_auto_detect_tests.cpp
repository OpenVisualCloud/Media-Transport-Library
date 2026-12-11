/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright(c) 2026 Intel Corporation */

#include "core/test_fixture.hpp"

namespace {

/* Records whether RX auto-detect observed interlaced F bits and both field polarities. */
class St40pInterlaceFlagRecorder : public FrameTestStrategy {
 public:
  St40pInterlaceFlagRecorder() : FrameTestStrategy(nullptr, true, true) {
  }

  void txTestFrameModifier(void* frame, size_t /*frame_size*/) override {
    auto* info = static_cast<st40_frame_info*>(frame);
    ASSERT_NE(info, nullptr);
    ASSERT_NE(info->udw_buff_addr, nullptr);
    ASSERT_GT(info->udw_buffer_fill, 0u);
    info->udw_buff_addr[0] = static_cast<uint8_t>(tx_seq_++ & 1u);
  }

  void rxTestFrameModifier(void* frame, size_t /*frame_size*/) override {
    auto* info = static_cast<st40_frame_info*>(frame);
    ASSERT_NE(info, nullptr);
    ASSERT_NE(info->udw_buff_addr, nullptr);
    ASSERT_GT(info->udw_buffer_fill, 0u);

    if (info->interlaced) {
      saw_interlaced = true;
      EXPECT_EQ(info->second_field, (info->udw_buff_addr[0] & 1u) != 0u)
          << "Auto-detect inverted second_field polarity relative to TX field index";
      if (info->second_field)
        saw_second_field = true;
      else
        saw_first_field = true;
    }
  }

  uint32_t tx_seq_ = 0;
  bool saw_interlaced = false;
  bool saw_first_field = false;
  bool saw_second_field = false;
};

}  // namespace

/* st40p_rx_auto_detect_interlace
 * Config:    initDefaultContext(); one session TX TEST_PORT_1 -> RX TEST_PORT_2, 60p,
 *            4 buffers (fillSt40pOps()); TX kTxInterlaced (sets F bits), RX
 *            kRxInterlaced = false, left to auto-detect.
 * Plan:      default pacing.
 * Expect:    after stop:
 *            1. txFrames() > 0, rxFrames() > 0, equal
 *            2. some RX frame reported interlaced   St40pInterlaceFlagRecorder
 *            Every TX and RX frame also passes the St40pHandler thread checks.
 * Skip/Fail: none.
 */
MTL_MARK(NoCtxTest, st40p_rx_auto_detect_interlace, "st40p_tx,st40p_rx",
         "ST40_INTERLACED,AUTO_DETECT_INTERLACE", "integrity,lifecycle",
         "Sends interlaced ST40p to a progressive-configured RX for 5 s and verifies "
         "auto-detection of interlaced F bits and both fields.");
TEST_F(NoCtxTest, st40p_rx_auto_detect_interlace) {
  initDefaultContext();

  auto bundle = createSt40pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [](St40pHandler*) { return new St40pInterlaceFlagRecorder(); },
      [](St40pHandler* handler) {
        handler->sessionsOpsTx.interlaced = true;
        handler->sessionsOpsRx.interlaced = false;
      });

  auto* handler = bundle.handler;
  auto* strategy = static_cast<St40pInterlaceFlagRecorder*>(bundle.strategy);

  StartFakePtpClock();
  handler->startSession();
  ASSERT_EQ(mtl_start(ctx->handle), 0);

  /* 5 s at 60 fields/s delivers ~300 fields to verify interlaced F-bit detection. */
  sleepUntilFailure(5);

  handler->stopSession();

  ASSERT_GT(handler->txFrames(), 0u) << "No frames transmitted";
  ASSERT_GT(handler->rxFrames(), 0u) << "No frames received";
  EXPECT_EQ(handler->txFrames(), handler->rxFrames()) << "TX/RX frame count mismatch";
  EXPECT_TRUE(strategy->saw_interlaced) << "Auto-detect did not see interlaced F bits";
  EXPECT_TRUE(strategy->saw_first_field) << "Auto-detect did not see first field";
  EXPECT_TRUE(strategy->saw_second_field) << "Auto-detect did not see second field";
}
