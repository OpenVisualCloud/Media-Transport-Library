/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <chrono>
#include <string>

#include "core/test_fixture.hpp"
#include "handlers/st20p_handler.hpp"
#include "test_harness.hpp"

namespace {

/* The fake PTP clock 100 s on, so a TAI shifted back 10 s stays positive. */
uint64_t fakePtpClockAhead(void* priv) {
  return NoCtxTest::FakePtpClockNow(priv) + 100ull * NS_PER_S;
}

}  // namespace

/* st20p_rx_accepts_a_restart_behind
 * Why NoCtx: it restarts a TX against a running RX, which the NoCtx handlers do with
 *            their own threads and frame counters.
 * Config:    initDefaultContext(fakePtpClockAhead); one session TX TEST_PORT_1 -> RX
 *            TEST_PORT_2, 640x480p50, default pacing.
 * Plan:      TX A runs until the RX has kWarmupFrames. A is freed and TX B is created
 *            to the same destination with rtp_timestamp_delta_us = kBehindUs. Stopping
 *            A takes 0.5 s, so B is ~9.5 s (~475 frames) behind the RX slot.
 * Expect:    at least kRestartFrames - 2 of B's frames dropped as no-slot packets (B was
 *            behind; the RX drops kRestartFrames - 1, less any B loses on the wire), then
 *            kResumeFrames of B within kResumeBudgetMs of B's first frame:
 *            ST_SESSION_REDUNDANT_ERROR_THRESHOLD frames behind (0.4 s) open the slot.
 * Skip/Fail: none.
 */
MTL_MARK(NoCtxTest, st20p_rx_accepts_a_restart_behind, "st20p_tx,st20p_rx",
         "STREAM_RESTART", "stats,lifecycle",
         "Restarts a 640x480p50 ST20p TX ~9.5 s behind a running RX, verifying that RX "
         "drops its first frames as behind, then takes 10 frames within 1.5 s.");
TEST_F(NoCtxTest, st20p_rx_accepts_a_restart_behind) {
  constexpr int32_t kBehindUs = -10 * 1000 * 1000;
  constexpr uint64_t kRestartFrames = 20; /* ST_SESSION_REDUNDANT_ERROR_THRESHOLD */
  constexpr uint32_t kWarmupFrames = 50;
  constexpr uint32_t kResumeFrames = 10;
  constexpr int kResumeBudgetMs = 1500;

  initDefaultContext(fakePtpClockAhead);
  ASSERT_FALSE(HasFatalFailure());

  auto fill = [](St20pHandler* handler) {
    handler->fillSt20Ops(20000, 3, ST20_FMT_YUV_422_10BIT, 640, 480, 112, ST_FPS_P50);
  };
  auto rx =
      createSt20pHandlerBundle(/*createTx=*/false, /*createRx=*/true, nullptr, fill);
  auto tx =
      createSt20pHandlerBundle(/*createTx=*/true, /*createRx=*/false, nullptr, fill);
  ASSERT_NE(rx.handler->sessionsHandleRx, nullptr);
  ASSERT_NE(tx.handler->sessionsHandleTx, nullptr);

  rx.handler->startSessionRx();
  tx.handler->startSessionTx();
  ASSERT_GE(mtl_start(ctx->handle), 0);
  ASSERT_TRUE(
      mtl_test::wait_until([&] { return rx.handler->rxFrames() >= kWarmupFrames; }, 5000))
      << "A reached the RX with " << rx.handler->rxFrames() << " frames only";

  tx.handler->stopSession();
  tx.handler->sessionsOpsTx.rtp_timestamp_delta_us = kBehindUs;
  tx.handler->createSessionTx();
  ASSERT_NE(tx.handler->sessionsHandleTx, nullptr);
  st20_rx_user_stats statsA = {};
  ASSERT_EQ(st20p_rx_get_session_stats(rx.handler->sessionsHandleRx, &statsA), 0);
  /* A's last frame can still be open on the slot, its packets counted but not the frame,
   * so this can read up to a frame over framesA high */
  const uint64_t framesA =
      statsA.common.port[MTL_SESSION_PORT_P].frames + statsA.stat_frames_incomplete;
  ASSERT_GT(framesA, 0u);
  const uint64_t pktsPerFrame = statsA.common.stat_pkts_received / framesA;
  const uint32_t rxBefore = rx.handler->rxFrames();
  const uint32_t txBefore = tx.handler->txFrames();
  tx.handler->startSessionTx();
  ASSERT_TRUE(
      mtl_test::wait_until([&] { return tx.handler->txFrames() > txBefore; }, 2000))
      << "B put no frame in 2 s";

  const auto start = std::chrono::steady_clock::now();
  const bool resumed = mtl_test::wait_until(
      [&] { return rx.handler->rxFrames() >= rxBefore + kResumeFrames; },
      kResumeBudgetMs);
  const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
  const uint32_t gotFrames = rx.handler->rxFrames() - rxBefore;
  st20_rx_user_stats statsB = {};
  ASSERT_EQ(st20p_rx_get_session_stats(rx.handler->sessionsHandleRx, &statsB), 0);
  const uint64_t droppedPkts = statsB.stat_pkts_no_slot - statsA.stat_pkts_no_slot;
  RecordProperty("resume_ms", std::to_string(waitedMs));
  RecordProperty("pkts_per_frame", std::to_string(pktsPerFrame));
  RecordProperty("no_slot_delta", std::to_string(droppedPkts));
  tx.handler->stopSession();
  rx.handler->stopSession();

  EXPECT_GE(droppedPkts, (kRestartFrames - 2) * pktsPerFrame)
      << "B was not behind the RX slot: " << droppedPkts << " no-slot pkts, "
      << pktsPerFrame << " pkts a frame";
  EXPECT_TRUE(resumed) << "the RX got " << gotFrames << " of B's frames in " << waitedMs
                       << " ms";
}
