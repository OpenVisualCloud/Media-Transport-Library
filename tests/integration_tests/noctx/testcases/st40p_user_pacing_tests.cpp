/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright(c) 2025 Intel Corporation */

#include <algorithm>
#include <vector>

#include "core/test_fixture.hpp"
#include "strategies/st40p_strategies.hpp"

/* Common to every test here:
 * Config:    initDefaultContext(); one session TX TEST_PORT_1 -> RX TEST_PORT_2,
 *            60p (T = 16.67 ms) unless noted, one 255-byte ANC packet per frame,
 *            4 buffers, TX and RX BLOCK_GET (fillSt40pOps()).
 * Plan:      St40pUserPacingOracle, t_user(n) = (70 + n + offset[n % size]) * T
 *            from PTP zero (kSt40pUserPacingStartFrames; StartFakePtpClock() before
 *            the sessions start).
 * Expect:    on every frame, St40pUserPacingOracle
 *            1. software RX time - expected TX in [0, +1 ms]  verifyReceiveTiming(),
 *               kSt40pMaxLateNs
 *            2. RTP == tick90k(expected TX)                   verifyMediaClock()
 *            3. RTP step from the planned grid                verifyTimestampStep()
 *            Every TX and RX frame also passes the St40pHandler thread checks.
 * Skip/Fail: none.
 */

static_assert(kSt40pMaxLateNs == 1 * NS_PER_MS, "comments quote +1 ms");
static_assert(kSt40pUserPacingStartFrames == 70.0, "comments quote 70 frames");

namespace {

void runSt40pPacingCase(NoCtxTest* test, st_tests_context* ctx, const char* name,
                        enum st_fps fps, bool exact, std::vector<double> offsets = {}) {
  test->initDefaultContext();
  if (::testing::Test::HasFatalFailure()) return;

  uint32_t tx_flags = ST40P_TX_FLAG_USER_PACING;
  if (exact) tx_flags |= ST40P_TX_FLAG_EXACT_USER_PACING;
  const size_t min_frames = std::max<size_t>(1, offsets.size());

  auto bundle = test->createSt40pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [exact, offsets](St40pHandler* handler) -> FrameTestStrategy* {
        if (exact) return new St40pExactUserPacingOracle(handler, offsets);
        return new St40pUserPacingOracle(handler, offsets);
      },
      [tx_flags, fps](St40pHandler* handler) {
        handler->sessionsOpsTx.flags |= tx_flags;
        handler->sessionsOpsTx.fps = fps;
      });

  auto* handler = bundle.handler;
  auto* strategy = static_cast<St40pUserPacingOracle*>(bundle.strategy);

  NoCtxTest::StartFakePtpClock();
  handler->startSession();
  ASSERT_EQ(mtl_start(ctx->handle), 0);

  test->sleepUntilFailure();
  handler->stopSession();

  ASSERT_GE(handler->txFrames(), min_frames) << name << " TX frames below expectation";
  ASSERT_GE(handler->rxFrames(), min_frames) << name << " RX frames below expectation";
  EXPECT_EQ(handler->txFrames(), handler->rxFrames())
      << name << " TX/RX frame count mismatch";
  ASSERT_GE(strategy->idx_tx, min_frames)
      << name << " strategy TX frames below expectation";
  ASSERT_GE(strategy->idx_rx, min_frames)
      << name << " strategy RX frames below expectation";
  EXPECT_EQ(strategy->idx_tx, strategy->idx_rx) << name << " strategy TX/RX mismatch";
}

/* Every fourth TX frame is 6 ANCs of 255 bytes, 1912 bytes on the wire: over one packet,
 * which TX refuses without ST40P_TX_FLAG_SPLIT_ANC_BY_PKT. Checks on every RX frame: it
 * is the next one-packet frame (its first UDW, populateFrame()), then the checks 1 and 2
 * of St40pUserPacingOracle for that frame's own request.
 */
class RefusedFrameOracle : public St40pUserPacingOracle {
 public:
  static constexpr uint32_t kPeriod = 4;
  static constexpr uint16_t kAncs = 6;
  static constexpr uint16_t kUdwPerAnc = 255;

  using St40pUserPacingOracle::St40pUserPacingOracle;

  static bool refused(uint32_t idx) {
    return idx % kPeriod == kPeriod - 1;
  }

  void txTestFrameModifier(void* frame, size_t frame_size) override {
    auto* info = static_cast<st40_frame_info*>(frame);
    if (refused(idx_tx)) {
      ASSERT_GE(info->udw_buffer_size, static_cast<size_t>(kAncs * kUdwPerAnc));
      for (uint16_t i = 1; i < kAncs; i++) {
        info->meta[i] = info->meta[0];
        info->meta[i].udw_offset = i * kUdwPerAnc;
      }
      info->meta_num = kAncs;
      info->udw_buffer_fill = kAncs * kUdwPerAnc;
    } else {
      accepted++;
    }
    St40pUserPacingOracle::txTestFrameModifier(frame, frame_size);
  }

  void rxTestFrameModifier(void* frame, size_t frame_size) override {
    auto* info = static_cast<st40_frame_info*>(frame);
    if (refused(idx_rx)) idx_rx++; /* never on the wire */
    EXPECT_EQ(info->meta_num, 1u) << "a refused frame was sent, before frame " << idx_rx;
    EXPECT_EQ(info->udw_buff_addr[0], idx_rx & 0xff);
    St40pUserPacingOracle::rxTestFrameModifier(frame, frame_size);
  }

  uint32_t accepted = 0;

 protected:
  /* A step over a refused frame is two periods; check 2 already has each RTP. */
  void verifyTimestampStep(uint64_t /*frame_idx*/, uint64_t /*ts*/) override {
  }
};

}  // namespace

/* st40p_user_pacing: on-epoch requests at 60p (RTP step 1500). */
MTL_MARK(NoCtxTest, st40p_user_pacing, "st40p_tx,st40p_rx", "USER_PACING",
         "timing,pacing,compliance_oracle",
         "Runs 60p ST40p USER_PACING on-epoch and verifies 0/+1 ms software RX timing, "
         "exact 90 kHz RTP ticks, and 1500-tick RTP steps.");
TEST_F(NoCtxTest, st40p_user_pacing) {
  runSt40pPacingCase(this, ctx, "st40p_user_pacing", ST_FPS_P60, /*exact=*/false);
}

/* st40p_user_pacing_59fps: on-epoch requests at 59.94p (RTP steps 1501/1502). */
MTL_MARK(NoCtxTest, st40p_user_pacing_59fps, "st40p_tx,st40p_rx", "USER_PACING",
         "timing,pacing,compliance_oracle",
         "Runs 59.94p ST40p USER_PACING on-epoch and verifies 0/+1 ms software RX "
         "timing, exact 90 kHz RTP ticks, and 1501/1502 RTP steps.");
TEST_F(NoCtxTest, st40p_user_pacing_59fps) {
  runSt40pPacingCase(this, ctx, "st40p_user_pacing_59fps", ST_FPS_P59_94,
                     /*exact=*/false);
}

/* st40p_user_pacing_offset_jitter: offsets inside +-T/2 snap back to each epoch. */
MTL_MARK(NoCtxTest, st40p_user_pacing_offset_jitter, "st40p_tx,st40p_rx",
         "USER_PACING,OFFSET_JITTER", "timing,pacing,compliance_oracle",
         "Runs 60p ST40p USER_PACING with +-0.49T jittered offsets and verifies epoch "
         "snapping, 0/+1 ms RX timing, and 1500-tick RTP steps.");
TEST_F(NoCtxTest, st40p_user_pacing_offset_jitter) {
  runSt40pPacingCase(this, ctx, "st40p_user_pacing_offset_jitter", ST_FPS_P60,
                     /*exact=*/false, {0, 0.3, 0.1, -0.49, 0.37, -0.14, 0.0, 0.44});
}

/* st40p_exact_user_pacing: unsnapped offsets (-0.25..+0.8 T), no step check. */
MTL_MARK(NoCtxTest, st40p_exact_user_pacing, "st40p_tx,st40p_rx", "EXACT_USER_PACING",
         "timing,pacing,compliance_oracle",
         "Runs 60p ST40p EXACT_USER_PACING with unsnapped -0.25T..+0.8T offsets and "
         "verifies 0/+1 ms RX timing and exact 90 kHz RTP ticks.");
TEST_F(NoCtxTest, st40p_exact_user_pacing) {
  runSt40pPacingCase(this, ctx, "st40p_exact_user_pacing", ST_FPS_P60, /*exact=*/true,
                     {0.2, 0.7, -0.1, 0.8, -0.05, 0.33, -0.25, 0.51});
}

/* st40p_user_pacing_refused_frame: a frame that needs more than one packet goes back to
 * the app unsent, and the frame after it still leaves at its own time. 4 buffers: a
 * refused frame that is not handed back stops TX within 16 frames.
 * 2 s: 70 frames of lead, then 50 frames, 12 of them refused. */
MTL_MARK(NoCtxTest, st40p_user_pacing_refused_frame, "st40p_tx,st40p_rx", "USER_PACING",
         "timing,pacing,negative,compliance_oracle",
         "Runs 60p ST40p USER_PACING where every fourth frame needs more than one packet "
         "and verifies that only the others arrive, each at its own 0/+1 ms RX time and "
         "exact 90 kHz RTP tick.");
TEST_F(NoCtxTest, st40p_user_pacing_refused_frame) {
  initDefaultContext();
  if (HasFatalFailure()) return;

  auto bundle = createSt40pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [](St40pHandler* handler) { return new RefusedFrameOracle(handler); },
      [](St40pHandler* handler) {
        handler->sessionsOpsTx.flags |= ST40P_TX_FLAG_USER_PACING;
        handler->sessionsOpsTx.max_udw_buff_size =
            RefusedFrameOracle::kAncs * RefusedFrameOracle::kUdwPerAnc;
      });
  auto* handler = bundle.handler;
  auto* oracle = static_cast<RefusedFrameOracle*>(bundle.strategy);

  StartFakePtpClock();
  handler->startSession();
  ASSERT_EQ(mtl_start(ctx->handle), 0);
  sleepUntilFailure(2);
  handler->stopSession();

  EXPECT_GE(handler->txFrames(), 40u);
  EXPECT_EQ(handler->rxFrames(), oracle->accepted);
}
