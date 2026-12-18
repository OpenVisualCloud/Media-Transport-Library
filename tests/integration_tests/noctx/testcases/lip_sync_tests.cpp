/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright(c) 2026 Intel Corporation */

#include "core/test_fixture.hpp"
#include "strategies/st20p_strategies.hpp"
#include "strategies/st40p_strategies.hpp"

namespace {

constexpr enum st_fps kLipSyncFps = ST_FPS_P50;
constexpr uint64_t kLipSyncBeatNs = 20 * (uint64_t)NS_PER_MS;

struct LipSyncPlan {
  uint64_t startNs = 0;
};

/* Frame n of a stream with period P carries the TAI plan->startNs + n * P. Checks on
 * every RX frame, n from its RTP:
 * 1. RTP == the tick of start + n * P at clock_hz
 * 2. n == the n of the frame before + 1
 * 3. software RX time - (start + n * P) in [0, max_late_ns]
 */
template <typename Frame>
class LipSyncOracle : public FrameTestStrategy {
 public:
  LipSyncOracle(Handlers* parent, const char* name, const LipSyncPlan* plan,
                uint64_t period_ns, uint32_t clock_hz, int64_t max_late_ns)
      : FrameTestStrategy(parent, true, true),
        name_(name),
        plan_(plan),
        periodNs_(period_ns),
        clockHz_(clock_hz),
        maxLateNs_(max_late_ns) {
  }

  void txTestFrameModifier(void* frame, size_t /*frame_size*/) override {
    auto* f = static_cast<Frame*>(frame);
    f->tfmt = ST10_TIMESTAMP_FMT_TAI;
    f->timestamp = plan_->startNs + idx_tx++ * periodNs_;
  }

  void rxTestFrameModifier(void* frame, size_t /*frame_size*/) override {
    auto* f = static_cast<Frame*>(frame);
    const uint64_t rtp_ns =
        st10_media_clk_to_tai(f->receive_timestamp, f->rtp_timestamp, clockHz_);
    const uint64_t start = plan_->startNs;
    const uint64_t n = rtp_ns < start ? 0 : (rtp_ns - start + periodNs_ / 2) / periodNs_;
    const uint64_t beat_ns = start + n * periodNs_;

    EXPECT_EQ(f->rtp_timestamp, st10_tai_to_media_clk(beat_ns, clockHz_))
        << name_ << " frame " << n;
    if (idx_rx) {
      EXPECT_EQ(n, lastN_ + 1) << name_;
    }
    const int64_t late_ns = static_cast<int64_t>(f->receive_timestamp - beat_ns);
    EXPECT_GE(late_ns, 0) << name_ << " frame " << n << " arrived before its beat";
    EXPECT_LE(late_ns, maxLateNs_) << name_ << " frame " << n;
    lastN_ = n;
    idx_rx++;
  }

 private:
  const char* name_;
  const LipSyncPlan* plan_;
  uint64_t periodNs_;
  uint32_t clockHz_;
  int64_t maxLateNs_;
  uint64_t lastN_ = 0;
};

}  // namespace

/* st20p_st30p_st40p_fmd_leave_together
 * Config:    initDefaultContext(); each session TX TEST_PORT_1 -> RX TEST_PORT_2:
 *            ST20p 720p50, ST30p PCM16 48 kHz stereo 10 ms buffers, ST40p ANC and
 *            ST40p fast metadata at 50p. ST20p and ST40p USER_PACING | USER_TIMESTAMP,
 *            ST30p USER_PACING (its RTP is the tick of the request).
 * Plan:      one TAI for each beat: frame n of each stream at start + n * 20 ms (audio
 *            buffer k at start + k * 10 ms), start = the epoch at or after PTP now +
 *            kSt20pUserPacingLeadNs.
 * Expect:    on every RX frame of each stream, LipSyncOracle
 *            1. RTP == the 90 kHz (audio: 48 kHz) tick of its beat
 *            2. one frame for each beat, in order
 *            3. software RX time - beat in [0, +1 ms] for ANC and fast metadata
 *               (ST 2110-40:2023 §6.5 (p10)) and audio; in [0, TR_offset + 1 ms] for
 *               video, whose packet 0 leaves at TR_offset - VRX * trs
 * Skip/Fail: none.
 */
MTL_MARK(NoCtxTest, st20p_st30p_st40p_fmd_leave_together,
         "st20p_tx,st20p_rx,st30p_tx,st30p_rx,st40p_tx,st40p_rx",
         "MULTI_ESSENCE_SYNC,USER_PACING,USER_TIMESTAMP,ST40_FMD",
         "timing,pacing,compliance_oracle",
         "Sends video, audio, ANC and fast metadata with USER_PACING from one TAI per "
         "beat and verifies that each stream carries the tick of the beat and leaves "
         "within its bound of the beat.");
MTL_NEEDS(NoCtxTest, st20p_st30p_st40p_fmd_leave_together, "isolated_cpus");
TEST_F(NoCtxTest, st20p_st30p_st40p_fmd_leave_together) {
  initDefaultContext();
  if (HasFatalFailure()) return;

  LipSyncPlan plan;
  constexpr uint32_t kSt40TxFlags =
      ST40P_TX_FLAG_USER_PACING | ST40P_TX_FLAG_USER_TIMESTAMP;

  auto video = createSt20pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [&plan](St20pHandler* handler) -> FrameTestStrategy* {
        double tr_offset_ns = 0, trs_ns = 0;
        uint32_t vrx_pkts = 0;
        EXPECT_EQ(st20p_tx_get_pacing_params(handler->sessionsHandleTx, &tr_offset_ns,
                                             &trs_ns, &vrx_pkts),
                  0);
        return new LipSyncOracle<st_frame>(
            handler, "video", &plan, kLipSyncBeatNs, VIDEO_CLOCK_HZ,
            static_cast<int64_t>(tr_offset_ns) + kSt40pMaxLateNs);
      },
      [](St20pHandler* handler) {
        handler->fillSt20Ops(20000, 3, ST20_FMT_YUV_422_10BIT, 1280, 720, 112,
                             kLipSyncFps);
        handler->sessionsOpsTx.flags |=
            ST20P_TX_FLAG_USER_PACING | ST20P_TX_FLAG_USER_TIMESTAMP;
      });
  auto audio = createSt30pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [&plan](St30pHandler* handler) -> FrameTestStrategy* {
        return new LipSyncOracle<st30_frame>(
            handler, "audio", &plan, handler->nsFramebuffTime,
            st30_get_sample_rate(handler->sessionsOpsRx.sampling), kSt40pMaxLateNs);
      },
      [](St30pHandler* handler) {
        handler->sessionsOpsTx.flags |= ST30P_TX_FLAG_USER_PACING;
      });
  auto anc = createSt40pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [&plan](St40pHandler* handler) -> FrameTestStrategy* {
        return new LipSyncOracle<st40_frame_info>(handler, "anc", &plan, kLipSyncBeatNs,
                                                  VIDEO_CLOCK_HZ, kSt40pMaxLateNs);
      },
      [](St40pHandler* handler) {
        handler->sessionsOpsTx.fps = kLipSyncFps;
        handler->sessionsOpsTx.flags |= kSt40TxFlags;
      });
  auto fmd = createSt40pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [&plan](St40pHandler* handler) -> FrameTestStrategy* {
        return new LipSyncOracle<st40_frame_info>(handler, "fmd", &plan, kLipSyncBeatNs,
                                                  VIDEO_CLOCK_HZ, kSt40pMaxLateNs);
      },
      [](St40pHandler* handler) {
        handler->fillSt40pOps(31100, 4, 113, kLipSyncFps);
        handler->sessionsOpsTx.flags |= kSt40TxFlags;
        handler->enableFastMetadata();
      });

  const St20pFrameRate rate = st20pFrameRate(kLipSyncFps);
  const uint64_t lead = mtl_ptp_read_time(ctx->handle) + kSt20pUserPacingLeadNs;
  uint64_t epoch = st20pNearestEpoch(rate, lead);
  if (st20pEpochTaiNs(rate, epoch) < lead) epoch++;
  plan.startNs = st20pEpochTaiNs(rate, epoch);

  video.handler->startSession();
  audio.handler->startSession();
  anc.handler->startSession();
  fmd.handler->startSession();
  ASSERT_EQ(mtl_start(ctx->handle), 0);
  sleepUntilFailure();
  video.handler->stopSession();
  audio.handler->stopSession();
  anc.handler->stopSession();
  fmd.handler->stopSession();

  for (auto* strategy : {video.strategy, audio.strategy, anc.strategy, fmd.strategy})
    EXPECT_GT(strategy->idx_rx, 0u);
}
