/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins three things in st_tx_video_build.c:
 *  1. The cursor-derivation math in `tv_pacing_sync()`: normal tsc/ptp cursor
 *     derivation, the ST20_TX_FLAG_EXACT_USER_PACING bypass, and the negative
 *     time_to_tx_ns clamp.
 *  2. `tv_pacing_rtp_stamp()`'s contract that the TAI instant it returns
 *     (reported to the app as frame->timestamp / frame->tx_st22_meta.timestamp)
 *     always reconstructs frame->rtp_timestamp via st10_tai_to_media_clk(),
 *     across USER_TIMESTAMP, RTP_TIMESTAMP_EPOCH, rtp_timestamp_delta_us, and
 *     the ST10_TIMESTAMP_FMT_MEDIA_CLK input format -- both at the shared
 *     tv_st20_frame_begin() call site and the tv_st22_frame_begin() one. The returned
 *     instant must track whichever basis actually produced
 *     frame->rtp_timestamp, not unconditionally `pacing->ptp_time_cursor`, or
 *     the two fields would silently disagree.
 *  3. User pacing range rules: `tv_pacing_sync()` refuses a non-EXACT start more
 *     than 1 s ahead (counted in stat_error_user_timestamp, default pacing used),
 *     and `tv_frame_count_since_epoch()` skips the onward-range resync while a
 *     user start up to 1 s ahead is held, but not after a PTP step back.
 *
 * Build: meson setup build_unit -Denable_unit_tests=true && ninja -C build_unit
 * Run:   ./build_unit/tests/unit/UnitTest --gtest_filter='St20TxSyncPacingTest.*'
 */

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <string>

#include "common/ut_common.h"
#include "session/st20_tx/rl_vrx_model.h"
#include "session/st20_tx_harness.h"
#include "session/st_video_transmitter_harness.h"
#include "session/stderr_capture.h"
#include "st2110/st_tx_video_rl.h"

namespace {
constexpr uint64_t kNanosecondsPerMillisecond = 1000 * 1000;
constexpr uint64_t kNanosecondsPerSecond = 1000 * kNanosecondsPerMillisecond;
constexpr uint64_t kFramePeriodNs = kNanosecondsPerMillisecond;
constexpr uint64_t kCurrentTai = 10 * kFramePeriodNs;
constexpr uint64_t kCurrentTsc = kFramePeriodNs / 2;
constexpr uint64_t kCurrentEpoch = kCurrentTai / kFramePeriodNs;
constexpr uint64_t kInitialEpoch = kCurrentEpoch - 1;
constexpr uint64_t kStaleEpoch = 1000;
constexpr uint64_t kTargetTai = kCurrentTai + kFramePeriodNs / 2;
constexpr uint64_t kOffTickExactTargetTai = kTargetTai + 1;
constexpr uint64_t kAlignedTargetTai = kCurrentTai + kFramePeriodNs;
constexpr uint64_t kPastTai = kCurrentTai - kFramePeriodNs / 2;
constexpr uint64_t kTrOffsetNs = kNanosecondsPerMillisecond / 1000;
constexpr uint64_t kPacketIntervalNs = kTrOffsetNs / 10;
constexpr uint32_t kVirtualReceiverBufferPackets = 2;
constexpr uint64_t kInvalidMediaClockTimestamp = 10 * ST10_VIDEO_SAMPLING_RATE_90K;
}  // namespace

class St20TxSyncPacingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
    ut_txv_set_frame_time(ctx_, kFramePeriodNs);
    ut_txv_set_max_onward_epochs(ctx_, 3);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  void ExpectNoPacingStats() {
    EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
    EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
    EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 0u);
    EXPECT_EQ(ut_txv_stat_epoch_mismatch(ctx_), 0u);
    EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_F(St20TxSyncPacingTest, NormalCursorDerivation) {
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch); /* steady state -> frame_count becomes 10 */
  ut_txv_set_tr_offset(ctx_, kTrOffsetNs);
  ut_txv_set_vrx(ctx_, kVirtualReceiverBufferPackets);
  ut_txv_set_trs(ctx_, kPacketIntervalNs);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, 0), 0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kCurrentEpoch);
  /* tr_offset - vrx * trs (800ns) is less than half a 90kHz tick (~5555ns),
   * so tv_pacing_sync()'s media-clock snap rounds it back down to kCurrentTai. */
  EXPECT_EQ(ut_txv_ptp_time_cursor(ctx_), kCurrentTai);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc);
  EXPECT_EQ(ut_txv_tsc_time_frame_start(ctx_), kCurrentTsc);
  ExpectNoPacingStats();
}

TEST_F(St20TxSyncPacingTest, ExactUserPacingBypassesTransmissionStartTime) {
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kOffTickExactTargetTai), 0);

  EXPECT_EQ(ut_txv_ptp_time_cursor(ctx_), kOffTickExactTargetTai);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_),
            kCurrentTsc + kOffTickExactTargetTai - kCurrentTai);
  ExpectNoPacingStats();
}

TEST_F(St20TxSyncPacingTest, TimestampIsIgnoredWithoutUserPacing) {
  EXPECT_EQ(ut_txv_pacing_required_tai(ctx_, ST10_TIMESTAMP_FMT_TAI, kTargetTai), 0u);
  ExpectNoPacingStats();
}

TEST_F(St20TxSyncPacingTest, ZeroTimestampWithoutExactPacingFallsBackWithoutError) {
  ut_txv_set_user_pacing(ctx_, true);

  EXPECT_EQ(ut_txv_pacing_required_tai(ctx_, ST10_TIMESTAMP_FMT_TAI, 0), 0u);
  ExpectNoPacingStats();
}

TEST_F(St20TxSyncPacingTest, UserPacingAlignsTimestampToReceiverSchedule) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_tr_offset(ctx_, kTrOffsetNs);
  ut_txv_set_vrx(ctx_, kVirtualReceiverBufferPackets);
  ut_txv_set_trs(ctx_, kPacketIntervalNs);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  uint64_t required_tai =
      ut_txv_pacing_required_tai(ctx_, ST10_TIMESTAMP_FMT_TAI, kTargetTai);
  ASSERT_EQ(required_tai, kTargetTai);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, required_tai), 0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kAlignedTargetTai / kFramePeriodNs);
  /* Same sub-tick snap as NormalCursorDerivation: tr_offset - vrx * trs
   * rounds back down to kAlignedTargetTai. */
  EXPECT_EQ(ut_txv_ptp_time_cursor(ctx_), kAlignedTargetTai);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc + kAlignedTargetTai - kCurrentTai);
  ExpectNoPacingStats();
}

TEST_F(St20TxSyncPacingTest, FrameTaskletUserPacingAlignsFirstPacketTarget) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, kTargetTai,
                                     &packet_tsc, &packet_ptp),
            0);

  EXPECT_EQ(ut_txv_get_next_frame_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_frame_done_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_frame_done_idx(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kAlignedTargetTai);
  EXPECT_EQ(ut_txv_notify_frame_done_epoch(ctx_), kAlignedTargetTai / kFramePeriodNs);
  // Plain pacing (no USER_TIMESTAMP, no RTP_TIMESTAMP_EPOCH, no
  // rtp_timestamp_delta_us) is the most common production path: here
  // frame->rtp_timestamp is derived directly from frame->timestamp, so the
  // two must always reconstruct each other via st10_tai_to_media_clk().
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(ut_txv_notify_frame_done_timestamp(ctx_),
                                  ST10_VIDEO_SAMPLING_RATE_90K));
  EXPECT_TRUE(ut_txv_frame_is_waiting(ctx_));
  EXPECT_EQ(ut_txv_frame_refcnt(ctx_), 0);
  EXPECT_EQ(packet_tsc, kCurrentTsc + kAlignedTargetTai - kCurrentTai);
  EXPECT_EQ(packet_ptp, kAlignedTargetTai);
  EXPECT_EQ(ut_txv_stat_port_build(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_port_frames(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_exceed_frame_time(ctx_), 0u);
  ExpectNoPacingStats();
}

// USER_PACING + USER_TIMESTAMP with a TAI timestamp that does not land on an
// epoch boundary. kTargetTai (mid-frame) makes tv_pacing_sync() align the
// actual TX instant (packet_ptp) to the next epoch, kAlignedTargetTai -- but
// tv_pacing_rtp_stamp()'s USER_TIMESTAMP branch must still derive
// frame->rtp_timestamp from the raw, unaligned kTargetTai the app supplied
// (that IS the documented USER_TIMESTAMP contract: "assign the rtp timestamp
// to the value of timestamp"). If frame->timestamp were instead hardcoded to
// the aligned/scheduled instant (kAlignedTargetTai) rather than the raw one
// the RTP value actually came from, converting the reported frame->timestamp
// back to media-clock ticks would give a different number than the reported
// frame->rtp_timestamp -- a constant offset between the two fields.
TEST_F(St20TxSyncPacingTest, FrameTaskletUserTimestampReportsRtpConsistentTai) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_user_timestamp(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, kTargetTai,
                                     &packet_tsc, &packet_ptp),
            0);

  // The wire schedule still targets the aligned epoch -- USER_TIMESTAMP only
  // changes what gets reported, never the actual pacing decision.
  EXPECT_EQ(packet_ptp, kAlignedTargetTai);
  // Reported frame->timestamp is the same raw instant the RTP timestamp came
  // from, not the aligned instant tv_pacing_sync() actually scheduled.
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kTargetTai);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(kTargetTai, ST10_VIDEO_SAMPLING_RATE_90K));
  // Whatever frame->timestamp is, converting it to media-clock ticks must
  // reproduce frame->rtp_timestamp.
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(ut_txv_notify_frame_done_timestamp(ctx_),
                                  ST10_VIDEO_SAMPLING_RATE_90K))
      << "rtp_timestamp reported via notify_frame_done must derive from the same "
         "TAI instant reported in frame->timestamp";
}

// The non-USER_TIMESTAMP branch of tv_pacing_rtp_stamp() computes
// tai_for_rtp_ts (epoch or ptp_time_cursor, per RTP_TIMESTAMP_EPOCH) and feeds
// it into st10_tai_to_media_clk() to get frame->rtp_timestamp, so that same
// tai_for_rtp_ts -- not pacing->ptp_time_cursor -- must be what gets reported
// as frame->timestamp. RTP_TIMESTAMP_EPOCH is the case where those two values
// genuinely differ: it derives the RTP timestamp from the bare epoch,
// deliberately omitting tr_offset. The 100us tr_offset here makes packet_ptp
// (the actual TX target, which still includes tr_offset) diverge from the
// epoch by an amount large enough to cross a 90kHz tick boundary (900 vs
// 909), so reporting ptp_time_cursor instead of tai_for_rtp_ts would make
// frame->timestamp fail to reconstruct frame->rtp_timestamp.
TEST_F(St20TxSyncPacingTest, FrameTaskletRtpTimestampEpochReportsRtpConsistentTai) {
  ut_txv_set_rtp_timestamp_epoch(ctx_, true);
  ut_txv_set_tr_offset(ctx_, 100000.0L); /* pushes ptp_time_cursor off the epoch */
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(
      ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, 0, &packet_tsc, &packet_ptp),
      0);

  // Actual TX target: epoch + tr_offset, unaffected by RTP_TIMESTAMP_EPOCH.
  EXPECT_EQ(packet_ptp, kCurrentTai + 100000u);
  // Reported frame->timestamp must track the bare epoch instead: that is what
  // RTP_TIMESTAMP_EPOCH actually derived frame->rtp_timestamp from.
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kCurrentTai);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(kCurrentTai, ST10_VIDEO_SAMPLING_RATE_90K));
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(ut_txv_notify_frame_done_timestamp(ctx_),
                                  ST10_VIDEO_SAMPLING_RATE_90K));
}

// The same tai_for_rtp_ts-vs-ptp_time_cursor distinction, via the other input
// that reaches it: a nonzero ops.rtp_timestamp_delta_us adds delta_ns onto
// tai_for_rtp_ts before it is converted to media-clock ticks, but the actual
// TX target (packet_ptp / pacing->ptp_time_cursor) is never shifted by the
// delta -- the delta exists purely to offset the RTP value. 500us is
// comfortably more than one 90kHz tick (~11.1us), so reporting
// ptp_time_cursor instead (ignoring the delta) would make frame->timestamp
// reconstruct to 900 while frame->rtp_timestamp is 945.
TEST_F(St20TxSyncPacingTest, FrameTaskletRtpTimestampDeltaReportsRtpConsistentTai) {
  constexpr uint64_t kDeltaNs = 500000; /* 500us */
  ut_txv_set_rtp_timestamp_delta_us(ctx_, kDeltaNs / 1000);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(
      ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, 0, &packet_tsc, &packet_ptp),
      0);

  // The delta never touches the actual TX schedule.
  EXPECT_EQ(packet_ptp, kCurrentTai);
  // But the reported frame->timestamp must include it, since that is what
  // frame->rtp_timestamp was actually derived from.
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kCurrentTai + kDeltaNs);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(kCurrentTai + kDeltaNs, ST10_VIDEO_SAMPLING_RATE_90K));
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(ut_txv_notify_frame_done_timestamp(ctx_),
                                  ST10_VIDEO_SAMPLING_RATE_90K));
}

// In the USER_TIMESTAMP branch, when the app's timestamp arrives as
// ST10_TIMESTAMP_FMT_MEDIA_CLK (a documented valid input, see
// include/st20_api.h), the raw 32-bit tick count is unwrapped against
// pacing->ptp_time_cursor (the anchor tv_pacing_sync() just computed) rather
// than expanded from zero, so the reported TAI instant lands near the
// session's real clock instead of near the MEDIA_CLK epoch.
// kMediaClockTimestamp=990 ticks is exactly 11ms -- deliberately the *next*
// epoch's boundary (kAlignedTargetTai), not the one default (non-USER_PACING)
// pacing schedules for this frame (kCurrentTai, 10ms) -- so an unanchored
// fallback would be distinguishable from the correct answer.
TEST_F(St20TxSyncPacingTest, FrameTaskletUserTimestampMediaClkReportsRtpConsistentTai) {
  constexpr uint32_t kMediaClockTimestamp = 990;
  ut_txv_set_user_timestamp(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_MEDIA_CLK,
                                     kMediaClockTimestamp, &packet_tsc, &packet_ptp),
            0);

  // USER_TIMESTAMP without USER_PACING: the app's timestamp only feeds the
  // RTP derivation, not the TX schedule -- packet_ptp keeps advancing on the
  // default (non-user) epoch, unrelated to kMediaClockTimestamp.
  EXPECT_EQ(packet_ptp, kCurrentTai);
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kAlignedTargetTai);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_), kMediaClockTimestamp);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(ut_txv_notify_frame_done_timestamp(ctx_),
                                  ST10_VIDEO_SAMPLING_RATE_90K));
}

// rtp_timestamp_delta_us must be applied in the TAI/ns domain even when the
// app's timestamp arrives as ST10_TIMESTAMP_FMT_MEDIA_CLK: the raw ticks are
// first unwrapped to a TAI instant anchored on pacing->ptp_time_cursor, then
// the delta (converted to ns) is added, then the result is re-derived back to
// media-clock ticks -- never added directly onto the raw tick count.
TEST_F(St20TxSyncPacingTest, FrameTaskletUserTimestampMediaClkAppliesDeltaInTaiDomain) {
  constexpr uint32_t kMediaClockTimestamp = 990;
  constexpr int32_t kDeltaUs = 500;
  ut_txv_set_user_timestamp(ctx_, true);
  ut_txv_set_rtp_timestamp_delta_us(ctx_, kDeltaUs);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_MEDIA_CLK,
                                     kMediaClockTimestamp, &packet_tsc, &packet_ptp),
            0);

  // kMediaClockTimestamp unwraps to kAlignedTargetTai (see the test above);
  // the 500us delta is then added on top of that TAI instant, in ns.
  const uint64_t expected_timestamp = kAlignedTargetTai + (uint64_t)kDeltaUs * 1000;
  const uint32_t expected_rtp_timestamp =
      st10_tai_to_media_clk(expected_timestamp, ST10_VIDEO_SAMPLING_RATE_90K);

  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), expected_timestamp);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_), expected_rtp_timestamp);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(ut_txv_notify_frame_done_timestamp(ctx_),
                                  ST10_VIDEO_SAMPLING_RATE_90K));
  // Plausibility, not just round-trip self-consistency: within one frame
  // period of the session's real clock (kCurrentTai), not near zero.
  EXPECT_NEAR((double)ut_txv_notify_frame_done_timestamp(ctx_), (double)kCurrentTai,
              2.0 * (double)kFramePeriodNs);
}

// Same MEDIA_CLK unwrap, but anchored on a large, realistic TAI epoch instead
// of a small round number near zero -- proving the reconstructed
// frame->timestamp tracks the session's actual clock and not
// st10_media_clk_to_ns()'s zero-based expansion of the raw ticks (which would
// land tens of seconds after the TAI epoch, not near kRealisticTai).
TEST_F(St20TxSyncPacingTest, FrameTaskletUserTimestampMediaClkAnchorsToRealisticEpoch) {
  constexpr uint64_t kRealisticTaiMs = 1755000000000ULL; /* ~2025, in ms */
  constexpr uint64_t kRealisticTai = kRealisticTaiMs * kNanosecondsPerMillisecond;
  const uint32_t anchor_ticks =
      st10_tai_to_media_clk(kRealisticTai, ST10_VIDEO_SAMPLING_RATE_90K);
  const uint32_t kMediaClockTimestamp = anchor_ticks + 90; /* +1ms, wraps mod 2^32 */
  ut_txv_set_user_timestamp(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kRealisticTaiMs - 1);
  ut_txv_set_mock_ptp_time(ctx_, kRealisticTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_MEDIA_CLK,
                                     kMediaClockTimestamp, &packet_tsc, &packet_ptp),
            0);

  const uint64_t expected_timestamp = kRealisticTai + kFramePeriodNs;
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), expected_timestamp);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_), kMediaClockTimestamp);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(ut_txv_notify_frame_done_timestamp(ctx_),
                                  ST10_VIDEO_SAMPLING_RATE_90K));
  EXPECT_NEAR((double)ut_txv_notify_frame_done_timestamp(ctx_), (double)kRealisticTai,
              (double)kFramePeriodNs);
}

// Same anchored unwrap as above, but with the app's timestamp slightly
// *behind* the anchor tick (media_ts = anchor_ticks - N) rather than ahead of
// it, so st10_media_clk_to_tai()'s negative-diff_ticks path actually runs. A
// wrong wrap direction here would land roughly half a 32-bit tick cycle away
// from kRealisticTai (many hours), not one frame period behind it.
TEST_F(St20TxSyncPacingTest,
       FrameTaskletUserTimestampMediaClkUnwrapsTimestampBehindAnchor) {
  constexpr uint64_t kRealisticTaiMs = 1755000000000ULL; /* ~2025, in ms */
  constexpr uint64_t kRealisticTai = kRealisticTaiMs * kNanosecondsPerMillisecond;
  const uint32_t anchor_ticks =
      st10_tai_to_media_clk(kRealisticTai, ST10_VIDEO_SAMPLING_RATE_90K);
  const uint32_t kMediaClockTimestamp = anchor_ticks - 90; /* -1ms, wraps mod 2^32 */
  ut_txv_set_user_timestamp(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kRealisticTaiMs - 1);
  ut_txv_set_mock_ptp_time(ctx_, kRealisticTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_MEDIA_CLK,
                                     kMediaClockTimestamp, &packet_tsc, &packet_ptp),
            0);

  const uint64_t expected_timestamp = kRealisticTai - kFramePeriodNs;
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), expected_timestamp);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_), kMediaClockTimestamp);
  EXPECT_EQ(ut_txv_notify_frame_done_rtp_timestamp(ctx_),
            st10_tai_to_media_clk(ut_txv_notify_frame_done_timestamp(ctx_),
                                  ST10_VIDEO_SAMPLING_RATE_90K));
  EXPECT_NEAR((double)ut_txv_notify_frame_done_timestamp(ctx_), (double)kRealisticTai,
              (double)kFramePeriodNs);
}

// st10_media_clk_to_tai() must round-trip exactly for every tick, including at
// a rounding-tie boundary: anchor=10,050,000ns @ 90kHz is exactly tick 904.5
// (a tie, so st10_tai_to_media_clk() rounds it down to 904), and media_ts=909
// is only 5 ticks away. Rounding the anchor and the tick delta as two
// independent steps can push the result across a tick boundary (904.5 + 5 ==
// 909.5, which rounds up to 910) even though the un-rounded math lands
// exactly on tick 909 -- so the only correct check is the exact round-trip,
// not proximity to the anchor.
TEST_F(St20TxSyncPacingTest, UpdateRtpTimeStampMediaClkRoundTripsAtRoundingTie) {
  constexpr uint64_t kTieAnchorTai = 10050000; /* exactly tick 904.5 @ 90kHz */
  constexpr uint32_t kMediaClockTimestamp = 909;
  ut_txv_set_user_timestamp(ctx_, true);
  ut_txv_set_ptp_time_cursor(ctx_, kTieAnchorTai);

  ut_txv_update_rtp_time_stamp(ctx_, ST10_TIMESTAMP_FMT_MEDIA_CLK, kMediaClockTimestamp);

  EXPECT_EQ(ut_txv_rtp_time_stamp(ctx_), kMediaClockTimestamp);
}

// st10_media_clk_to_tai()'s sampling_rate==0 guard must not divide by zero in
// this tasklet-context path; it should degrade the same way the downstream
// st10_tai_to_media_clk() guard already does regardless (returns 0).
TEST_F(St20TxSyncPacingTest, UpdateRtpTimeStampMediaClkZeroSamplingRateDoesNotCrash) {
  ut_txv_set_user_timestamp(ctx_, true);
  ut_txv_set_sampling_clock_rate(ctx_, 0);
  ut_txv_set_ptp_time_cursor(ctx_, kCurrentTai);

  ut_txv_update_rtp_time_stamp(ctx_, ST10_TIMESTAMP_FMT_MEDIA_CLK, 909);

  EXPECT_EQ(ut_txv_rtp_time_stamp(ctx_), 0u);
}

// tv_st22_frame_begin() (compressed video) has its own, separate call site that
// assigns frame->tx_st22_meta.timestamp from tv_pacing_rtp_stamp()'s
// return value -- same shared function as tv_st20_frame_begin(), but a distinct
// line of production code. This repeats the USER_TIMESTAMP + mid-frame TAI
// scenario from the first test above through that call site, so a regression
// that only touches one of the two assignments is still caught.
TEST_F(St20TxSyncPacingTest, St22FrameStepUserTimestampReportsRtpConsistentTai) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_user_timestamp(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t frame_timestamp = 0;
  uint32_t frame_rtp_timestamp = 0;

  ASSERT_EQ(ut_txv_run_st22_next_frame_step(ctx_, ST10_TIMESTAMP_FMT_TAI, kTargetTai,
                                            &frame_timestamp, &frame_rtp_timestamp),
            0);

  EXPECT_EQ(frame_timestamp, kTargetTai);
  EXPECT_EQ(frame_rtp_timestamp,
            st10_tai_to_media_clk(kTargetTai, ST10_VIDEO_SAMPLING_RATE_90K));
  EXPECT_EQ(frame_rtp_timestamp,
            st10_tai_to_media_clk(frame_timestamp, ST10_VIDEO_SAMPLING_RATE_90K));
}

TEST_F(St20TxSyncPacingTest, St22FrameStepReportsAPastTimestampLateOnce) {
  constexpr uint64_t past_epoch = kCurrentEpoch - 5;
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t frame_timestamp = 0;
  uint32_t frame_rtp_timestamp = 0;

  ASSERT_EQ(ut_txv_run_st22_next_frame_step(ctx_, ST10_TIMESTAMP_FMT_TAI,
                                            past_epoch * kFramePeriodNs, &frame_timestamp,
                                            &frame_rtp_timestamp),
            0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), past_epoch);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_late_last_delta(ctx_), kCurrentEpoch - past_epoch);
}

TEST_F(St20TxSyncPacingTest, FrameTaskletExactUserPacingUsesFirstPacketTargetVerbatim) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, kTargetTai,
                                     &packet_tsc, &packet_ptp),
            0);

  EXPECT_EQ(ut_txv_get_next_frame_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_frame_done_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_frame_done_idx(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kTargetTai);
  EXPECT_EQ(ut_txv_notify_frame_done_epoch(ctx_),
            (kTargetTai + kFramePeriodNs / 2) / kFramePeriodNs);
  EXPECT_TRUE(ut_txv_frame_is_waiting(ctx_));
  EXPECT_EQ(ut_txv_frame_refcnt(ctx_), 0);
  EXPECT_EQ(packet_tsc, kCurrentTsc + kTargetTai - kCurrentTai);
  EXPECT_EQ(packet_ptp, kTargetTai);
  EXPECT_EQ(ut_txv_stat_port_build(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_port_frames(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_exceed_frame_time(ctx_), 0u);
  ExpectNoPacingStats();
}

TEST_F(St20TxSyncPacingTest, FrameTaskletLateRecoveryCountsExactSkippedSlots) {
  ut_txv_set_cur_epochs(ctx_, 2);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(
      ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, 0, &packet_tsc, &packet_ptp),
      0);

  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 7u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_late_last_delta(ctx_), 7u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_mismatch(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_port_build(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_port_frames(ctx_), 1u);
}

TEST_F(St20TxSyncPacingTest, FrameTaskletOnwardRecoveryCountsExactGap) {
  constexpr uint64_t onward_recovery_tai = 6 * kFramePeriodNs;
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, onward_recovery_tai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(
      ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, 0, &packet_tsc, &packet_ptp),
      0);

  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 4u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_mismatch(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
  EXPECT_EQ(packet_ptp, onward_recovery_tai);
  EXPECT_EQ(ut_txv_stat_port_build(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_port_frames(ctx_), 1u);
}

TEST_F(St20TxSyncPacingTest, FrameTaskletInvalidTimestampStillBuildsFrame) {
  constexpr uint64_t invalid_past_tai = 5 * kFramePeriodNs;
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, invalid_past_tai,
                                     &packet_tsc, &packet_ptp),
            0);

  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_mismatch(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_late_last_delta(ctx_),
            kCurrentEpoch - invalid_past_tai / kFramePeriodNs);
  EXPECT_EQ(ut_txv_notify_frame_done_calls(ctx_), 1);
  EXPECT_TRUE(ut_txv_frame_is_waiting(ctx_));
  EXPECT_EQ(ut_txv_stat_port_build(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_port_frames(ctx_), 1u);
}

TEST_F(St20TxSyncPacingTest, ExactPastHalfFrameTimestampCountsOneError) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kPastTai), 0);

  EXPECT_EQ(ut_txv_stat_epoch_mismatch(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
}

TEST_F(St20TxSyncPacingTest, ExactTimestampOneNanosecondPastCountsOneError) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kCurrentTai - 1), 0);

  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
}

TEST_F(St20TxSyncPacingTest, ExactTimestampAtCurrentTimeIsValid) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kCurrentTai), 0);

  ExpectNoPacingStats();
}

TEST_F(St20TxSyncPacingTest, ExactTimestampOneNanosecondFutureIsValid) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kCurrentTai + 1), 0);

  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc + 1);
  ExpectNoPacingStats();
}

TEST_F(St20TxSyncPacingTest, ConsecutiveUserTimestampsReplaceInternalEpochState) {
  constexpr uint64_t first_target_tai = 12 * kFramePeriodNs;
  constexpr uint64_t second_target_tai = 13 * kFramePeriodNs;
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kStaleEpoch);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, first_target_tai), 0);
  EXPECT_EQ(ut_txv_cur_epochs(ctx_), first_target_tai / kFramePeriodNs);

  ut_txv_set_mock_ptp_time(ctx_, kAlignedTargetTai);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, second_target_tai), 0);
  EXPECT_EQ(ut_txv_cur_epochs(ctx_), second_target_tai / kFramePeriodNs);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
}

TEST_F(St20TxSyncPacingTest, InvalidMediaClockTimestampFallsBackToDefaultPacing) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  uint64_t required_tai = ut_txv_pacing_required_tai(ctx_, ST10_TIMESTAMP_FMT_MEDIA_CLK,
                                                     kInvalidMediaClockTimestamp);
  ASSERT_EQ(required_tai, 0u);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, required_tai), 0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kCurrentEpoch);
  EXPECT_EQ(ut_txv_ptp_time_cursor(ctx_), kCurrentTai);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_mismatch(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
}

TEST_F(St20TxSyncPacingTest, ExactUnsupportedMediaClockCountsOneError) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);

  EXPECT_EQ(ut_txv_pacing_required_tai(ctx_, ST10_TIMESTAMP_FMT_MEDIA_CLK,
                                       kInvalidMediaClockTimestamp),
            0u);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
}

TEST_F(St20TxSyncPacingTest, ExactTimestampNearUint64MaxSaturatesTscTarget) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, 2 * kCurrentTai);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, UINT64_MAX), 0);

  EXPECT_EQ((uint64_t)ut_txv_tsc_time_cursor(ctx_), UINT64_MAX);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
}

/* a non-EXACT start more than 1 s ahead falls back to default pacing, saturated or not */
TEST_F(St20TxSyncPacingTest, AlignedTimestampNearUint64MaxFallsBackToDefaultPacing) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, UINT64_MAX), 0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kCurrentEpoch);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
}

TEST_F(St20TxSyncPacingTest, ExactTimestampAtInt64MaxRemainsInFuture) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, INT64_MAX), 0);

  EXPECT_GT(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
}

/* INT64_MAX, a start far past 1 s, falls back to default pacing too */
TEST_F(St20TxSyncPacingTest, AlignedTimestampAtInt64MaxFallsBackToDefaultPacing) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, INT64_MAX), 0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kCurrentEpoch);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
}

/* without EXACT the 1 s limit is on the start: an epoch starting exactly 1 s ahead is
 * kept (here the start is the epoch itself, SetUp leaves tr_offset and vrx at 0) */
TEST_F(St20TxSyncPacingTest, AlignedStartAtOneSecondIsKept) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kCurrentTai + kNanosecondsPerSecond), 0);

  EXPECT_EQ(ut_txv_ptp_time_cursor(ctx_), kCurrentTai + kNanosecondsPerSecond);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc + kNanosecondsPerSecond);
  ExpectNoPacingStats();
}

/* the epoch after it starts past 1 s, which the transmitter would not wait for, so it
 * falls back to default pacing on the current epoch and is counted */
TEST_F(St20TxSyncPacingTest, AlignedStartOneEpochBeyondOneSecondFallsBack) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(
      ut_txv_sync_pacing(ctx_, kCurrentTai + kNanosecondsPerSecond + kFramePeriodNs), 0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kCurrentEpoch);
  EXPECT_EQ(ut_txv_ptp_time_cursor(ctx_), kCurrentTai);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
}

/* A held user start does not block the onward-range resync after a PTP step back: the
 * start is then more than 1 s ahead of the new time, so the epoch resyncs to it. */
TEST_F(St20TxSyncPacingTest, PtpStepBackPastAHeldUserStartStillResyncs) {
  constexpr uint64_t kBaseTai = 5 * kNanosecondsPerSecond;
  constexpr uint64_t kBaseEpoch = kBaseTai / kFramePeriodNs;
  constexpr uint64_t kSteppedBackTai = kBaseTai - 2 * kNanosecondsPerSecond;
  constexpr uint64_t kSteppedBackEpoch = kSteppedBackTai / kFramePeriodNs;
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kBaseEpoch - 1);
  ut_txv_set_mock_ptp_time(ctx_, kBaseTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kBaseTai + 5 * kFramePeriodNs), 0);
  ASSERT_EQ(ut_txv_cur_epochs(ctx_), kBaseEpoch + 5);

  ut_txv_set_mock_ptp_time(ctx_, kSteppedBackTai);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, 0), 0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kSteppedBackEpoch);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), kBaseEpoch + 6 - kSteppedBackEpoch);
}

/* A PTP step back smaller than the lead of a held user start keeps the frames behind it,
 * with no resync. Once PTP time reaches the start it no longer holds, so a later step
 * back out of the onward range resyncs as usual. */
TEST_F(St20TxSyncPacingTest, PtpStepBackInsideAHeldUserStartKeepsTheFramesBehindIt) {
  constexpr uint64_t kBaseTai = 5 * kNanosecondsPerSecond;
  constexpr uint64_t kBaseEpoch = kBaseTai / kFramePeriodNs;
  constexpr uint64_t kSteppedBackTai = kBaseTai - 100 * kFramePeriodNs;
  constexpr uint64_t kSteppedBackEpoch = kSteppedBackTai / kFramePeriodNs;
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kBaseEpoch - 1);
  ut_txv_set_mock_ptp_time(ctx_, kBaseTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kBaseTai + 5 * kFramePeriodNs), 0);
  ASSERT_EQ(ut_txv_cur_epochs(ctx_), kBaseEpoch + 5);

  ut_txv_set_mock_ptp_time(ctx_, kSteppedBackTai);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, 0), 0);
  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kBaseEpoch + 6);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);

  ut_txv_set_mock_ptp_time(ctx_, kBaseTai + 6 * kFramePeriodNs);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, 0), 0);
  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kBaseEpoch + 7);

  ut_txv_set_mock_ptp_time(ctx_, kSteppedBackTai);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, 0), 0);
  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kSteppedBackEpoch);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), kBaseEpoch + 8 - kSteppedBackEpoch);
}

TEST_F(St20TxSyncPacingTest, ExactUserPacingWithZeroRequiredTaiShouldBeFlagged) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);

  EXPECT_EQ(ut_txv_pacing_required_tai(ctx_, ST10_TIMESTAMP_FMT_TAI, /*timestamp=*/0),
            0u);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u)
      << "EXACT_USER_PACING with timestamp=0 should be flagged as an invalid "
         "request";
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
}

TEST_F(St20TxSyncPacingTest, ExactUserPacingWithZeroTimestampFallsBackToDefaultPacing) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  uint64_t required_tai = ut_txv_pacing_required_tai(ctx_, ST10_TIMESTAMP_FMT_TAI, 0);
  ASSERT_EQ(required_tai, 0u);
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, required_tai), 0);

  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kCurrentEpoch);
  EXPECT_EQ(ut_txv_ptp_time_cursor(ctx_), kCurrentTai);
  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
}

TEST_F(St20TxSyncPacingTest, FrameTaskletExactZeroTimestampUsesDefaultFirstPacketTarget) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;

  ASSERT_EQ(
      ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI, 0, &packet_tsc, &packet_ptp),
      0);

  EXPECT_EQ(ut_txv_get_next_frame_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_frame_done_calls(ctx_), 1);
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kCurrentTai);
  EXPECT_EQ(ut_txv_notify_frame_done_epoch(ctx_), kCurrentEpoch);
  EXPECT_TRUE(ut_txv_frame_is_waiting(ctx_));
  EXPECT_EQ(ut_txv_frame_refcnt(ctx_), 0);
  EXPECT_EQ(packet_tsc, kCurrentTsc);
  EXPECT_EQ(packet_ptp, kCurrentTai);
  EXPECT_EQ(ut_txv_stat_port_build(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_port_frames(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_exceed_frame_time(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
}

TEST_F(St20TxSyncPacingTest, RtpLevelExactUserPacingWithZeroRequiredTaiNeverFlags) {
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, /*required_tai=*/0), 0);

  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 0u)
      << "tv_pacing_sync() alone (the RTP-level call path) must never flag "
         "stat_error_user_timestamp regardless of EXACT_USER_PACING";
  EXPECT_EQ(ut_txv_stat_epoch_onward(ctx_), 0u);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
  EXPECT_EQ(ut_txv_notify_late_calls(ctx_), 0);
}

TEST_F(St20TxSyncPacingTest, EpochResyncSurvivesRejectedFarUserTimestamp) {
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_cur_epochs(ctx_, 2); /* stale pre-down epoch */
  ut_txv_set_epoch_resync(ctx_, true);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  /* non-EXACT user TAI more than 1 s ahead triggers the recursive fallback */
  ASSERT_EQ(ut_txv_sync_pacing(ctx_, kCurrentTai + 2 * 1000000000ull), 0);

  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
  EXPECT_EQ(ut_txv_cur_epochs(ctx_), kCurrentEpoch + 1);
  EXPECT_EQ(ut_txv_stat_epoch_drop(ctx_), 0u);
}

TEST_F(St20TxSyncPacingTest, NegativeTimeToTxClampsToZero) {
  constexpr uint32_t large_vrx_packets = 2 * 1000;
  ut_txv_set_cur_epochs(ctx_, kInitialEpoch); /* steady state -> frame_count becomes 10 */
  ut_txv_set_tr_offset(ctx_, 0.0L);
  ut_txv_set_vrx(ctx_, large_vrx_packets);
  ut_txv_set_trs(ctx_, kPacketIntervalNs);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, 0), 0);

  EXPECT_EQ(ut_txv_tsc_time_cursor(ctx_), kCurrentTsc);
  EXPECT_EQ(ut_txv_tsc_time_frame_start(ctx_), kCurrentTsc);
  ExpectNoPacingStats();
}

class St20TxTransmitterBoundaryTest
    : public St20TxSyncPacingTest,
      public ::testing::WithParamInterface<enum ut_txv_pacing_way> {};

TEST_P(St20TxTransmitterBoundaryTest, TargetOneNanosecondBelowOneSecondWaits) {
  int bursts_before_target = -1;
  int bursts_at_target = -1;

  ASSERT_EQ(ut_txv_run_transmitter_boundary(ctx_, GetParam(), kNanosecondsPerSecond - 1,
                                            &bursts_before_target, &bursts_at_target),
            0);
  EXPECT_EQ(bursts_before_target, 0);
  EXPECT_EQ(bursts_at_target, 1);
}

TEST_P(St20TxTransmitterBoundaryTest, TargetAtOneSecondWaits) {
  int bursts_before_target = -1;
  int bursts_at_target = -1;

  ASSERT_EQ(ut_txv_run_transmitter_boundary(ctx_, GetParam(), kNanosecondsPerSecond,
                                            &bursts_before_target, &bursts_at_target),
            0);
  EXPECT_EQ(bursts_before_target, 0);
  EXPECT_EQ(bursts_at_target, 1);
}

TEST_P(St20TxTransmitterBoundaryTest, TargetBeyondOneSecondDoesNotRemainPending) {
  int bursts_before_target = -1;
  int bursts_at_target = -1;

  ASSERT_EQ(ut_txv_run_transmitter_boundary(ctx_, GetParam(), kNanosecondsPerSecond + 1,
                                            &bursts_before_target, &bursts_at_target),
            0);
  EXPECT_EQ(bursts_before_target, 1);
  EXPECT_EQ(bursts_at_target, 1);
}

INSTANTIATE_TEST_SUITE_P(AllSoftwareWaitPaths, St20TxTransmitterBoundaryTest,
                         ::testing::Values(UT_TXV_PACING_TSC, UT_TXV_PACING_PTP,
                                           UT_TXV_PACING_RL));

/* BE pacing frees a dummy pkt it bursts none of, and reads it no more */
TEST(St20TxBePacing, ADummyPktItFreedIsNotReadAgain) {
  ASSERT_EQ(ut_txv_init(), 0);
  ut_txv_ctx* ctx = ut_txv_create();
  ASSERT_NE(ctx, nullptr);
  uint32_t reads = UINT32_MAX;
  ASSERT_EQ(ut_txv_run_be_dummy(ctx, &reads), 0);
  EXPECT_EQ(reads, 0u);
  ut_txv_destroy(ctx);
}

/* Launch-time pacing leaves the wait to the NIC: the transmitter hands the packet over at
 * once, with its PTP target in the tx timestamp field and the flag the driver keys on. */
TEST_F(St20TxSyncPacingTest, LaunchTimeHandsThePacketOverWithItsPtpTarget) {
  uint64_t launch_time = 0;
  bool launch_flag = false;

  ASSERT_EQ(ut_txv_run_launch_time(ctx_, kCurrentTai, &launch_time, &launch_flag), 0);
  EXPECT_EQ(launch_time, kCurrentTai);
  EXPECT_TRUE(launch_flag);
}

TEST_F(St20TxSyncPacingTest, ExactTargetBeyondOneSecondFallsBackBeforePacketBuild) {
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_exact_user_pacing(ctx_, true);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI,
                                     kCurrentTai + kNanosecondsPerSecond + 1, &packet_tsc,
                                     &packet_ptp),
            0);
  EXPECT_EQ(packet_tsc, kCurrentTsc);
  EXPECT_EQ(packet_ptp, kCurrentTai);
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kCurrentTai);
  EXPECT_EQ(ut_txv_notify_frame_done_epoch(ctx_), kCurrentEpoch);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
}

/* frame level shares the rule: without EXACT a timestamp whose start is more than 1 s
 * ahead falls back to default pacing too */
TEST_F(St20TxSyncPacingTest, NonExactTargetBeyondOneSecondFallsBackBeforePacketBuild) {
  uint64_t packet_tsc = 0;
  uint64_t packet_ptp = 0;
  ut_txv_set_user_pacing(ctx_, true);
  ut_txv_set_mock_ptp_time(ctx_, kCurrentTai);
  ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);

  ASSERT_EQ(ut_txv_run_frame_tasklet(ctx_, ST10_TIMESTAMP_FMT_TAI,
                                     kCurrentTai + 2 * kNanosecondsPerSecond, &packet_tsc,
                                     &packet_ptp),
            0);
  EXPECT_EQ(packet_tsc, kCurrentTsc);
  EXPECT_EQ(packet_ptp, kCurrentTai);
  EXPECT_EQ(ut_txv_notify_frame_done_timestamp(ctx_), kCurrentTai);
  EXPECT_EQ(ut_txv_notify_frame_done_epoch(ctx_), kCurrentEpoch);
  EXPECT_EQ(ut_txv_stat_error_user_timestamp(ctx_), 1u);
}

/* tv_init_pacing()'s per-port RL warm-up plan: the shaper sends pad_interval + 1
 * packets in pad_interval trs, its full burst bucket, filled at the rate programmed on
 * the queue, leaves at once, and it releases packets on a grid of token timeslots. A plan
 * needs a measured pad_interval, a known bucket and a programmed rate, else packet 0 is
 * held. */
class St20TxRlPlanTest : public ::testing::Test {
 protected:
  static constexpr int kPortP = 0;
  static constexpr int kPortR = 1;
  static constexpr long double kNormalPadSize = 1262;
  /* the pre-arm's pad, the NORMAL one lengthened so a cut one is still PAD_MIN */
  static constexpr long double kPadSize = ST_TX_VIDEO_RL_PRE_ARM_PAD;
  /* the pads its last burst keeps for the cut: a coarse one per TRIM_COARSE of the pad,
   * and the fine ones of a TRIM_COARSE */
  static constexpr int64_t kTrimPads =
      ST_TX_VIDEO_RL_PRE_ARM_PAD / ST_TX_VIDEO_RL_TRIM_COARSE +
      ST_TX_VIDEO_RL_TRIM_COARSE / ST_TX_VIDEO_RL_TRIM_FINE;
  static constexpr long double kCharge = ST_TX_VIDEO_RL_FRAME_CHARGE;
  static constexpr long double kVfBurstSize = 2048;
  /* tv_rl_bps() of 1080p59.94, 4320 pkts of 1262 B a frame */
  static constexpr uint64_t kRlBps = 326783616;
  /* and of 2160p59.94, 17280 pkts, where half the 512-descriptor ring binds before the
   * bucket refill */
  static constexpr uint64_t kUhdRlBps = 1307134465;
  /* the most tokens ice adds a timeslot below 1.47 GB/s, st_tx_video_rl_tokens() */
  static constexpr long double kQuantumBytes = 257;
  /* ST_TX_VIDEO_RL_GRID_LATE_MAX_NS */
  static constexpr long double kGridLateMaxNs = 4000;
  static constexpr double kTolNs = 1e-6;
  const float kTrained[2] = {164, 170};

  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  /* The pre-arm pad's, by its frame bytes over the NORMAL pad's: training drains a frame
   * of 1200-byte pkts of 2.5-byte pixels, and a 1920-pixel line splits into whole pkts,
   * so every training pad is NORMAL. */
  long double Drain(long double pad_interval) {
    EXPECT_EQ(ut_txv_normal_pkts(ctx_), (uint32_t)ut_txv_pipe_total_pkts(ctx_))
        << "this raster trains on pads other than NORMAL";
    return ut_txv_pacing_trs(ctx_) * pad_interval / (pad_interval + 1) *
           (kPadSize + kCharge) / (kNormalPadSize + kCharge);
  }
  /* the shaper time of one token timeslot at most, the plan's aim past the target */
  static long double Aim(long double drain) {
    return kQuantumBytes * drain / kPadSize;
  }
  /* a full bucket at the rate programmed on the queue, plus the aim */
  static long double Credit(long double burst, uint64_t bps, long double drain) {
    return burst * 1e9L / bps + Aim(drain);
  }
  void ExpectHold(int port) {
    EXPECT_FALSE(ut_txv_rl_armed(ctx_, port));
    EXPECT_EQ((double)ut_txv_rl_drain(ctx_, port), 0.0);
    EXPECT_EQ((double)ut_txv_rl_credit(ctx_, port), 0.0);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_F(St20TxRlPlanTest, DrainFollowsEachPortsTrainedPadInterval) {
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 2, 0, false, kTrained, false), 0);

  EXPECT_NEAR((double)ut_txv_rl_drain(ctx_, kPortP), (double)Drain(164), kTolNs);
  EXPECT_NEAR((double)ut_txv_rl_drain(ctx_, kPortR), (double)Drain(170), kTolNs);
}

/* what the pre-arm reads besides the drain: its pad and the pads its last burst keeps
 * for the cut */
TEST_F(St20TxRlPlanTest, PlannedPortIsArmedWithItsPreArmPad) {
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 2, 0, false, kTrained, false), 0);

  for (int port : {kPortP, kPortR}) {
    SCOPED_TRACE(port);
    EXPECT_TRUE(ut_txv_rl_armed(ctx_, port));
    EXPECT_EQ(ut_txv_rl_pad_size(ctx_, port), (uint16_t)kPadSize);
    EXPECT_EQ(ut_txv_rl_trim_pads(ctx_, port), kTrimPads);
  }
}

TEST_F(St20TxRlPlanTest, UserPadIntervalHolds) {
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 200, false, nullptr, false), 0);

  ExpectHold(kPortP);
}

TEST_F(St20TxRlPlanTest, StaticPadIntervalHolds) {
  /* g_cvl_static_pad_tables has 1080p59 gpm */
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, true, nullptr, false), 0);

  ExpectHold(kPortP);
}

TEST_F(St20TxRlPlanTest, VfCreditIsThePatchedKernelIceBucket) {
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);

  EXPECT_NEAR((double)ut_txv_rl_credit(ctx_, kPortP),
              (double)Credit(kVfBurstSize, kRlBps, Drain(164)), kTolNs);
}

/* the bucket fills at the rate programmed, not at the faster one training measures on a
 * NIC whose clock runs ahead of the psm_clk ice computes the profile with */
TEST_F(St20TxRlPlanTest, CreditFollowsTheRateProgrammedOnTheQueue) {
  constexpr uint64_t kRetrainedBps = 306359640;
  ut_txv_set_rl_queue_bps(ctx_, kPortP, kRetrainedBps);

  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);

  EXPECT_NEAR((double)ut_txv_rl_credit(ctx_, kPortP),
              (double)Credit(kVfBurstSize, kRetrainedBps, Drain(164)), kTolNs);
}

/* Pins the hold, not the bps guard: without it, B / 0 is an infinite bucket the ring
 * check rejects all the same. The guard keeps the division off a zero rate. */
TEST_F(St20TxRlPlanTest, PortWithoutAProgrammedRateHolds) {
  ut_txv_set_rl_queue_bps(ctx_, kPortP, 0);

  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);

  ExpectHold(kPortP);
}

TEST_F(St20TxRlPlanTest, PfWithDefaultBucketHolds) {
  ut_txv_set_ice_pf(ctx_, kPortP, 0);

  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);

  ExpectHold(kPortP);
}

/* 2160p59.94, so that the largest bucket still refills before the warm-up */
TEST_F(St20TxRlPlanTest, PfCreditIsTheBucketTheIcePmdPrograms) {
  /* ice_cfg_rl_burst_size(): nearest 64 B up to 2047 * 64 B, else nearest 1 KB */
  const uint32_t cases[][2] = {
      {4000, 4032}, {3990, 3968}, {131008, 131008}, {131040, 131072}, {150000, 149504},
  };

  for (const auto& c : cases) {
    SCOPED_TRACE(c[0]);
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_set_rl_format(ctx, 3840, 2160, false, ST_FPS_P59_94);
    ut_txv_set_ice_pf(ctx, kPortP, c[0]);
    EXPECT_EQ(ut_txv_init_rl_pacing(ctx, 1, 0, false, kTrained, false), 0);
    EXPECT_NEAR((double)ut_txv_rl_credit(ctx, kPortP),
                (double)Credit(c[1], kUhdRlBps, ut_txv_rl_drain(ctx, kPortP)), kTolNs);
    ut_txv_destroy(ctx);
  }
}

/* 2160p59.94: ~332 pads of credit, more than the 512-descriptor ring should hold, in a
 * bucket that refills before the warm-up */
TEST_F(St20TxRlPlanTest, PfBucketBeyondHalfTheTxRingHolds) {
  ut_txv_set_rl_format(ctx_, 3840, 2160, false, ST_FPS_P59_94);
  ut_txv_set_ice_pf(ctx_, kPortP, 400000);

  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);

  ExpectHold(kPortP);
}

/* The bucket refills between the previous frame's last pkt and the warm-up open,
 * frame_time * (1 - reactive) - warm_pkts * trs, 192.8 us at 1080p59.94: a larger one
 * would meet the pads short of full. */
TEST_F(St20TxRlPlanTest, PfBucketThatCannotRefillBeforeTheWarmUpHolds) {
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);
  const long double frame_ns = 1e9L * 1001 / 60000;
  const long double idle_ns = frame_ns * (1 - 1080.0L / 1125) -
                              ut_txv_pacing_warm_pkts(ctx_) * ut_txv_pacing_trs(ctx_);
  /* the largest bucket ice_cfg_rl_burst_size() programs that refills in time */
  const uint32_t fits = (uint32_t)(idle_ns * kRlBps / 1e9L) / 64 * 64;

  for (uint32_t burst : {fits, fits + 64}) {
    SCOPED_TRACE(burst);
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_set_ice_pf(ctx, kPortP, burst);

    ASSERT_EQ(ut_txv_init_rl_pacing(ctx, 1, 0, false, kTrained, false), 0);

    EXPECT_EQ(ut_txv_rl_armed(ctx, kPortP), burst == fits);
    ut_txv_destroy(ctx);
  }
}

/* (128 trs + credit) / drain + 1 pads must fit half the 512-descriptor ring, 256: the
 * largest bucket ice_cfg_rl_burst_size() programs within it, rounded to 1 KB, at
 * 2160p59.94 */
TEST_F(St20TxRlPlanTest, PlanFitsHalfTheTxRing) {
  ut_txv_set_rl_format(ctx_, 3840, 2160, false, ST_FPS_P59_94);
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);
  const long double drain = ut_txv_rl_drain(ctx_, kPortP);
  const long double room_ns = 255 * drain - 128 * ut_txv_pacing_trs(ctx_) - Aim(drain);
  const uint32_t fits = (uint32_t)(room_ns * kUhdRlBps / 1e9L) / 1024 * 1024;
  ASSERT_GT(fits, 2047u * 64);

  for (uint32_t burst : {fits, fits + 1024}) {
    SCOPED_TRACE(burst);
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_set_rl_format(ctx, 3840, 2160, false, ST_FPS_P59_94);
    ut_txv_set_ice_pf(ctx, kPortP, burst);

    ASSERT_EQ(ut_txv_init_rl_pacing(ctx, 1, 0, false, kTrained, false), 0);

    EXPECT_EQ(ut_txv_rl_armed(ctx, kPortP), burst == fits);
    ut_txv_destroy(ctx);
  }
}

/* a port whose pre-arm pads tv_init_hw() did not build has no plan */
TEST_F(St20TxRlPlanTest, PortWithoutPreArmPadHolds) {
  ut_txv_set_no_trim_pads(ctx_);
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);

  ExpectHold(kPortP);
}

/* only an RL port uses them: a pad of its NORMAL pkt's bytes, or of 1356 B where that is
 * shorter, even for an RTP-level session's rtp_pkt_size of 1, and the ones cut from it.
 * tv_uinit_hw() frees them all. */
TEST_F(St20TxRlPlanTest, TrimPadsOnlyForRlPorts) {
  const struct {
    enum st21_tx_pacing_way way;
    uint32_t normal, coarse, fine, uncut;
  } cases[] = {
      {ST21_TX_PACING_WAY_RL, 1437, 1373, 1429, 1437},
      {ST21_TX_PACING_WAY_RL, 1357, 1293, 1349, 1357},
      {ST21_TX_PACING_WAY_RL, 1356, 1292, 1348, 1356},
      {ST21_TX_PACING_WAY_RL, 1355, 1292, 1348, 1356},
      {ST21_TX_PACING_WAY_RL, 1322, 1292, 1348, 1356},
      {ST21_TX_PACING_WAY_RL, 1262, 1292, 1348, 1356},
      {ST21_TX_PACING_WAY_RL, 1132, 1292, 1348, 1356},
      {ST21_TX_PACING_WAY_RL, 1 + 42, 1292, 1348, 1356},
      {ST21_TX_PACING_WAY_TSC, 1262, 0, 0, 0},
  };

  for (const auto& c : cases) {
    SCOPED_TRACE(c.normal);
    const unsigned int avail = rte_mempool_avail_count(ut_pool());
    uint32_t lens[3];
    ASSERT_EQ(ut_txv_init_trim_pads(ctx_, c.way, c.normal, lens), 0);
    EXPECT_EQ(lens[0], c.coarse);
    EXPECT_EQ(lens[1], c.fine);
    EXPECT_EQ(lens[2], c.uncut);
    EXPECT_EQ(rte_mempool_avail_count(ut_pool()), avail);
  }
}

/* At most 576 lines warm up 8 pkts, fewer pads than the last burst keeps to cut up to a
 * pad: the plan could not reach its aim. 119.88 fps keeps the timeslot short. */
TEST_F(St20TxRlPlanTest, WindowShortOfTheTrimPadsHolds) {
  for (uint32_t height : {480u, 576u}) {
    SCOPED_TRACE(height);
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_set_rl_format(ctx, 1920, height, false, ST_FPS_P119_88);

    ASSERT_EQ(ut_txv_init_rl_pacing(ctx, 1, 0, false, kTrained, false), 0);

    EXPECT_EQ(ut_txv_pacing_warm_pkts(ctx), 8u);
    EXPECT_FALSE(ut_txv_rl_armed(ctx, kPortP));
    ut_txv_destroy(ctx);
  }
}

/* armed while the window holds more than trim_pads - 1 pads, so the plan's first burst
 * takes trim_pads of them. A queue rate a tenth of the trained one, far from any NIC, is
 * only a knob that moves the credit across that edge. */
TEST_F(St20TxRlPlanTest, PlanNeedsTheTrimPadsInItsWindow) {
  ut_txv_set_rl_format(ctx_, 1920, 576, false, ST_FPS_P119_88);
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);
  const long double drain = Drain(164);
  const long double edge_ns =
      (kTrimPads - 1) * drain - 8 * ut_txv_pacing_trs(ctx_) - Aim(drain);
  const uint64_t edge_bps = (uint64_t)(kVfBurstSize * 1e9L / edge_ns);

  for (uint64_t bps : {edge_bps - 1, edge_bps + 1}) {
    SCOPED_TRACE(bps);
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_set_rl_format(ctx, 1920, 576, false, ST_FPS_P119_88);
    ut_txv_set_rl_queue_bps(ctx, kPortP, bps);

    ASSERT_EQ(ut_txv_init_rl_pacing(ctx, 1, 0, false, kTrained, false), 0);

    EXPECT_EQ(ut_txv_rl_armed(ctx, kPortP), bps < edge_bps);
    ut_txv_destroy(ctx);
  }
}

/* The timeslot grid lands packet 0 up to aim plus the longest timeslot ice programs past
 * its target, so a plan is kept only up to 4 us of it: 720p50, aim ~2.03 us and a ~1.33
 * us timeslot, arms; 720p25 does not. */
TEST_F(St20TxRlPlanTest, GridLatenessPastFourMicrosecondsHolds) {
  const struct {
    uint32_t width, height;
    bool interlaced;
    enum st_fps fps;
    bool armed;
  } cases[] = {
      {3840, 2160, false, ST_FPS_P59_94, true}, {1920, 1080, false, ST_FPS_P59_94, true},
      {1920, 1080, false, ST_FPS_P50, true},    {1920, 1080, false, ST_FPS_P29_97, true},
      {1920, 1080, false, ST_FPS_P25, true},    {1920, 1080, true, ST_FPS_P59_94, true},
      {1280, 720, false, ST_FPS_P59_94, true},  {1280, 720, false, ST_FPS_P50, true},
      {1280, 720, false, ST_FPS_P25, false},
  };

  for (const auto& c : cases) {
    SCOPED_TRACE(std::to_string(c.width) + "x" + std::to_string(c.height) +
                 (c.interlaced ? "i" : "p") + " fps " + std::to_string(c.fps));
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_set_rl_format(ctx, c.width, c.height, c.interlaced, c.fps);

    ASSERT_EQ(ut_txv_init_rl_pacing(ctx, 1, 0, false, kTrained, false), 0);

    EXPECT_EQ(ut_txv_rl_armed(ctx, kPortP), c.armed);
    ut_txv_destroy(ctx);
  }
}

/* 720p50 drains a ~9.9 us pad here, aim ~2.0 us. On a queue just slower than where ice's
 * 446 MHz psm_clk takes encode 4, that clock's timeslot is 257 B, ~2.0 us, and the plan
 * holds; just faster, the longest is 367 MHz's 156 B, ~1.2 us, and it arms. */
TEST_F(St20TxRlPlanTest, FourMicrosecondsBoundTheGridLateness) {
  constexpr int64_t kPsm446Hz = 446428571;
  ut_txv_set_rl_format(ctx_, 1280, 720, false, ST_FPS_P50);
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, false), 0);
  ASSERT_TRUE(ut_txv_rl_armed(ctx_, kPortP));
  const long double drain = ut_txv_rl_drain(ctx_, kPortP);
  int64_t lo = 800000, hi = 1000000; /* kbps */
  while (lo < hi) {
    const int64_t mid = lo + (hi - lo) / 2;
    if (ut_ice_encode(kPsm446Hz, mid) <= 4)
      hi = mid;
    else
      lo = mid + 1;
  }
  const uint64_t edge_bps = (uint64_t)(lo + 7) / 8 * 1000;

  for (uint64_t bps : {edge_bps - 1000, edge_bps}) {
    SCOPED_TRACE(bps);
    const long double late =
        (kQuantumBytes + ut_ice_timeslot_tokens(bps)) * drain / kPadSize;
    ut_txv_ctx* ctx = ut_txv_create();
    ASSERT_NE(ctx, nullptr);
    ut_txv_set_rl_format(ctx, 1280, 720, false, ST_FPS_P50);
    ut_txv_set_rl_queue_bps(ctx, kPortP, bps);

    ASSERT_EQ(ut_txv_init_rl_pacing(ctx, 1, 0, false, kTrained, false), 0);

    EXPECT_EQ(ut_txv_rl_armed(ctx, kPortP), bps == edge_bps) << (double)late;
    EXPECT_EQ(ut_txv_rl_armed(ctx, kPortP), late <= kGridLateMaxNs) << (double)late;
    ut_txv_destroy(ctx);
  }
}

TEST_F(St20TxRlPlanTest, WidePacingHolds) {
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 1, 0, false, kTrained, true), 0);

  ASSERT_EQ(ut_txv_pacing_warm_pkts(ctx_), 0u);
  ExpectHold(kPortP);
}

/* A port paced other than by RL runs none of the RL machinery: no pre-arm plan or VRX
 * budget, no start_late, no wire end; its packet leaves at its target. */
class St20TxNonRlUntouched : public ::testing::TestWithParam<enum ut_txv_pacing_way> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_P(St20TxNonRlUntouched, InitPlansNoPreArmAndNoVrxBudget) {
  const float trained[2] = {164, 164};
  ut_txv_set_init_pacing_way(ctx_, GetParam());
  ASSERT_EQ(ut_txv_init_rl_pacing(ctx_, 2, 0, false, trained, false), 0);

  for (int port : {0, 1}) {
    SCOPED_TRACE(port);
    EXPECT_FALSE(ut_txv_rl_armed(ctx_, port));
    EXPECT_EQ((double)ut_txv_rl_drain(ctx_, port), 0.0);
    EXPECT_EQ((double)ut_txv_rl_absorb(ctx_, port), 0.0);
    EXPECT_EQ(ut_txv_rl_vrx_budget(ctx_, port), 0);
  }
}

/* a late frame is the app's: even with a VRX budget set, only an RL port judges it */
TEST_P(St20TxNonRlUntouched, ALateFrameIsNotAVrxEvent) {
  constexpr uint64_t kFrameNs = 1000000, kTai = 10 * kFrameNs;
  int locked = 0;
  ut_txv_set_frame_time(ctx_, kFrameNs);
  ut_txv_set_max_onward_epochs(ctx_, 3);
  ut_txv_set_cur_epochs(ctx_, kTai / kFrameNs - 1);
  ut_txv_set_tr_offset(ctx_, kFrameNs / 1000);
  ut_txv_set_vrx(ctx_, 2);
  ut_txv_set_trs(ctx_, kFrameNs / 10000);
  ut_txv_set_mock_tsc_time(ctx_, kFrameNs / 2);
  ut_txv_set_port_pacing(ctx_, GetParam(), kFrameNs / 100);
  ut_txv_set_mock_ptp_time(ctx_, kTai + kFrameNs / 4);

  ASSERT_EQ(ut_txv_sync_pacing(ctx_, 0), 0);
  EXPECT_EQ(ut_txv_rl_start_late(ctx_), 0u);
  ut_txv_run_sessions_stat(ctx_, &locked);
  EXPECT_EQ(ut_txv_stat_err_lines(), 0) << ut_txv_stat_error_log_line();
}

TEST_P(St20TxNonRlUntouched, ThePacketLeavesAtItsTargetWithoutAWireEnd) {
  int bursts_before_target = -1, bursts_at_target = -1;
  if (GetParam() == UT_TXV_PACING_TSN) {
    uint64_t launch_time = 0;
    bool launch_flag = false;
    ut_txv_set_trs(ctx_, kPacketIntervalNs);
    ut_txv_set_mock_tsc_time(ctx_, kCurrentTsc);
    ASSERT_EQ(ut_txv_run_launch_time(ctx_, kTargetTai, &launch_time, &launch_flag), 0);
    EXPECT_EQ(launch_time, kTargetTai);
    EXPECT_TRUE(launch_flag);
  } else {
    ASSERT_EQ(ut_txv_run_transmitter_boundary(ctx_, GetParam(), kTrOffsetNs,
                                              &bursts_before_target, &bursts_at_target),
              0);
    EXPECT_EQ(bursts_before_target, 0);
    EXPECT_EQ(bursts_at_target, 1);
  }
  EXPECT_EQ(ut_txv_trs_wire_tsc(ctx_, 0), 0u);
  EXPECT_EQ(ut_txv_rl_vrx_frames(ctx_), 0u);
}

INSTANTIATE_TEST_SUITE_P(Ways, St20TxNonRlUntouched,
                         ::testing::Values(UT_TXV_PACING_TSC, UT_TXV_PACING_TSC_NARROW,
                                           UT_TXV_PACING_TSN, UT_TXV_PACING_PTP,
                                           UT_TXV_PACING_BE));

/* every ST 2110-21 format an RL port carries arms its pre-arm plan, in each packing, on
 * a 512 or a deep TX ring, alone or with a 2022-7 leg, and its VRX budget takes packet 0
 * on plan: a healthy first pad burst, the two aims and a fine trim check 1 counts. SD
 * cannot arm: at ~30 MB/s each ice timeslot is over 4.2 us, so the grid alone spreads
 * packet 0 past the launch budget, and the session warns that it holds packet 0. */
TEST(St20TxRlPlanArming, EveryRlFormatArmsItsPlanOrWarns) {
  const struct {
    uint32_t width, height;
    bool interlaced;
    enum st_fps fps;
    enum st20_fmt fmt;
    bool armed;
  } formats[] = {
      {720, 480, true, ST_FPS_P59_94, ST20_FMT_YUV_422_10BIT, false},
      {720, 576, true, ST_FPS_P50, ST20_FMT_YUV_422_10BIT, false},
      {1280, 720, false, ST_FPS_P50, ST20_FMT_YUV_422_10BIT, true},
      {1280, 720, false, ST_FPS_P59_94, ST20_FMT_YUV_422_10BIT, true},
      {1920, 1080, true, ST_FPS_P50, ST20_FMT_YUV_422_10BIT, true},
      {1920, 1080, true, ST_FPS_P59_94, ST20_FMT_YUV_422_10BIT, true},
      {1920, 1080, false, ST_FPS_P25, ST20_FMT_YUV_422_10BIT, true},
      {1920, 1080, false, ST_FPS_P29_97, ST20_FMT_YUV_422_10BIT, true},
      {1920, 1080, false, ST_FPS_P50, ST20_FMT_YUV_422_10BIT, true},
      {1920, 1080, false, ST_FPS_P59_94, ST20_FMT_YUV_422_10BIT, true},
      {1920, 1080, false, ST_FPS_P60, ST20_FMT_YUV_422_10BIT, true},
      {1920, 1080, false, ST_FPS_P119_88, ST20_FMT_YUV_422_10BIT, true},
      {3840, 2160, false, ST_FPS_P50, ST20_FMT_YUV_422_10BIT, true},
      {3840, 2160, false, ST_FPS_P59_94, ST20_FMT_YUV_422_10BIT, true},
      {3840, 2160, false, ST_FPS_P59_94, ST20_FMT_YUV_444_12BIT, true},
      {3840, 2160, false, ST_FPS_P119_88, ST20_FMT_YUV_422_10BIT, true},
      {7680, 4320, false, ST_FPS_P59_94, ST20_FMT_YUV_422_10BIT, true},
  };
  /* the first pad burst on a reclaiming port, hardware p99 */
  constexpr long double kFirstBurstNs = 750;
  const float trained[2] = {164, 164};
  ASSERT_EQ(ut_txv_init(), 0);

  for (const auto& f : formats)
    for (enum st20_packing packing :
         {ST20_PACKING_BPM, ST20_PACKING_GPM, ST20_PACKING_GPM_SL})
      for (uint16_t nb_tx_desc : {512, 2048})
        for (int num_port : {1, 2}) {
          const std::string cell =
              std::to_string(f.height) + (f.interlaced ? "i" : "p") + " fps " +
              std::to_string(f.fps) + " fmt " + std::to_string(f.fmt) + " packing " +
              std::to_string(packing) + " ring " + std::to_string(nb_tx_desc) + " x" +
              std::to_string(num_port);
          SCOPED_TRACE(cell);
          ut_txv_ctx* ctx = ut_txv_create();
          ASSERT_NE(ctx, nullptr);
          ut_txv_set_rl_format(ctx, f.width, f.height, f.interlaced, f.fps);
          ut_txv_set_rl_layout(ctx, packing, f.fmt, nb_tx_desc);
          int ret = -1;
          const std::string log = ut_session::capture_stderr([&] {
            ret = ut_txv_init_rl_pacing(ctx, num_port, 0, false, trained, false);
          });
          ASSERT_EQ(ret, 0);
          for (int port = 0; port < num_port; port++) {
            const std::string warn = "Warn: tv_rl_plan_init[00], port " +
                                     std::to_string(port) + " no rl plan, holds packet 0";
            EXPECT_EQ(ut_txv_rl_armed(ctx, port), f.armed) << "port " << port;
            EXPECT_EQ(log.find(warn) != std::string::npos, !f.armed) << "port " << port;
            EXPECT_GT(ut_txv_rl_vrx_budget(ctx, port), 0) << "port " << port;
            EXPECT_EQ(log.find(" leaves no "), std::string::npos) << "port " << port;
            if (f.armed) {
              const long double aim =
                  ut_txv_rl_credit(ctx, port) - ut_txv_rl_refill(ctx, port);
              const long double fine = ut_txv_rl_drain(ctx, port) *
                                       ST_TX_VIDEO_RL_TRIM_FINE /
                                       ut_txv_rl_pad_size(ctx, port);
              const long double on_plan = kFirstBurstNs + 2 * aim + fine;
              EXPECT_GT(ut_txv_rl_vrx_budget(ctx, port), on_plan) << "port " << port;
              EXPECT_GT((double)ut_txv_rl_absorb(ctx, port), 0.0) << "port " << port;
            }
          }
          ut_txv_destroy(ctx);
        }
}

TEST(St20TxRlCachedPacingTest, CachedFieldsAndPadDueMatchExactFloatingPoint) {
  const long double trs_cases[] = {
      1000000000.0L * 1001.0L / 60000.0L * 1080.0L / 1125.0L / 4320.0L,
      1000000000.0L * 1001.0L / 60000.0L * 2160.0L / 2250.0L / 17280.0L,
      563.824544L,
      8341.6666666666666667L,
      2500000000.0L, /* past UINT32_MAX: warm-up (warm >= 2), near-lead and tx * trs */
  };
  for (long double trs : trs_cases) {
    for (uint32_t warm : {0u, 1u, 59u, 118u, 128u, 4000u}) {
      uint64_t got_warm = 0, got_near = 0, got_tx[17] = {};
      ut_txv_check_cached_pacing(trs, warm, &got_warm, &got_near, got_tx);
      EXPECT_EQ(got_warm, (uint64_t)(warm * trs));
      EXPECT_EQ(got_near, (uint64_t)(2 * warm * trs));
      for (uint16_t tx = 0; tx <= 4; tx++) {
        EXPECT_EQ(got_tx[tx], (uint64_t)(tx * trs));
      }
      /* whole slices of an RL bulk of 16 add the bulk-4 trs that many bulk-4 bursts do */
      const uint64_t bulk4 = (uint64_t)(4 * trs);
      for (uint16_t tx = 5; tx <= 16; tx++) {
        const bool slices = !(tx % 4) && bulk4 < UINT32_MAX;
        EXPECT_EQ(got_tx[tx], slices ? tx / 4 * bulk4 : (uint64_t)(tx * trs)) << tx;
      }
    }
  }

  ASSERT_EQ(ut_trs_init(), 0);
  const float intervals[] = {4.0001f, 7.5f, 160.0f, 164.37f, 170.125f};
  for (float pad_interval : intervals) {
    ut_trs_ctx* ctx = ut_trs_create();
    ASSERT_NE(ctx, nullptr);
    /* nic_desc 0: the direct mock counts every mbuf not from the priv pool, stream pkts
     * too */
    ASSERT_EQ(ut_trs_setup_stream(ctx, 3707.407407L, 0, 1), 0);
    ut_trs_set_pad_interval(ctx, pad_interval);
    ut_trs_stream_fill(ctx);

    uint32_t expected_pads = 0;
    const int bulk = 4; /* ST_SESSION_MAX_BULK set by ut_trs_setup_stream */
    /* ut_trs_stream_fill queues 1023 pkts -> 255 full bursts of 4 starting at idx = 1 */
    for (int b = 0; b < 255; b++) {
      int pkt_idx = 1 + b * bulk;
      if (std::fmod(static_cast<float>(pkt_idx + 1) + pad_interval / 2.0f, pad_interval) <
          static_cast<float>(bulk))
        expected_pads++;
    }
    for (int c = 0; c < 300; c++) {
      ut_trs_advance_mock_tsc(ctx, 30000);
      ut_trs_call_rl_burst(ctx);
    }
    ASSERT_EQ(ut_trs_port_packets(ctx), 255u * bulk);
    uint32_t actual_pads =
        ut_trs_pad_send_count(ctx) - static_cast<uint32_t>(ut_trs_port_packets(ctx));
    EXPECT_EQ(actual_pads, expected_pads) << "pad_interval=" << pad_interval;
    ut_trs_destroy(ctx);
  }
}

/* video_trs_rl_pad_due() against fmodf() itself, the fallback inputs included */
TEST(St20TxRlCachedPacingTest, PadDueMatchesFmodfOnEdgeInputs) {
  const float inf = std::numeric_limits<float>::infinity();
  const float intervals[] = {0.0f,   -0.0f,  -1.0f,   std::nanf(""), inf,  -inf,
                             1e-30f, 1e-7f,  0.5f,    1.0f,          3.0f, 4.0001f,
                             7.5f,   160.0f, 164.37f, 1e9f};
  const int idxs[] = {-1, 0, 1, 2, 3, 159, 160, 4319, 268435455, 268435456, 2147483646};
  for (float pad_interval : intervals) {
    for (int pkt_idx : idxs) {
      for (int bulk : {1, 4, 16}) {
        bool expect = std::fmod(static_cast<float>(pkt_idx + 1) + pad_interval / 2.0f,
                                pad_interval) < static_cast<float>(bulk);
        EXPECT_EQ(ut_trs_pad_due(pkt_idx, pad_interval, bulk), expect)
            << "pkt_idx " << pkt_idx << " pad_interval " << pad_interval << " bulk "
            << bulk;
      }
    }
  }
}

namespace {
/* EBU LIST's vrx_full_narrow and trs of BPM 4:2:2 10-bit */
struct UtNarrowFormat {
  const char* name;
  uint32_t width, height;
  enum st_fps fps;
  uint32_t mul, den;
  uint32_t vrx_full;
  long double trs;
};
constexpr UtNarrowFormat kUtNarrowFormats[] = {
    {"720p59.94", 1280, 720, ST_FPS_P59_94, 60000, 1001, 8, 8756.697648988518L},
    {"1080p59.94", 1920, 1080, ST_FPS_P59_94, 60000, 1001, 9, 3892.102065613609L},
    {"2160p59.94", 3840, 2160, ST_FPS_P59_94, 60000, 1001, 36, 973.1437598736178L},
    {"1080p50", 1920, 1080, ST_FPS_P50, 50, 1, 8, 4665.856622114216L}};
constexpr const UtNarrowFormat& kUt1080p59 = kUtNarrowFormats[1];
constexpr const UtNarrowFormat& kUt2160p59 = kUtNarrowFormats[2];
constexpr long double kUtTickNs = (long double)kNanosecondsPerSecond / kUtRlRate90k;
/* the pacing ways that snap a pre-fill of a tick or more up: all but RL */
constexpr struct {
  const char* name;
  enum ut_txv_pacing_way way;
} kUtNonRlWays[] = {{"tsc_narrow", UT_TXV_PACING_TSC_NARROW},
                    {"tsc", UT_TXV_PACING_TSC},
                    {"tsn", UT_TXV_PACING_TSN},
                    {"ptp", UT_TXV_PACING_PTP},
                    {"be", UT_TXV_PACING_BE}};
}  // namespace

class St20TxPreFillSnap : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
  }
  void TearDown() override {
    Release();
  }
  void Release() {
    if (ctx_) ut_txv_destroy(ctx_);
    ctx_ = nullptr;
  }
  bool Init(const UtNarrowFormat& f, enum ut_txv_pacing_way way, bool wide,
            uint16_t start_vrx, bool st22, bool disable_bulk = false) {
    const float trained[2] = {164, 164};
    Release();
    ctx_ = ut_txv_create();
    if (!ctx_) return false;
    f_ = &f;
    ut_txv_set_rl_format(ctx_, f.width, f.height, false, f.fps);
    ut_txv_set_rl_layout(ctx_, ST20_PACKING_BPM, ST20_FMT_YUV_422_10BIT, 512);
    ut_txv_set_init_pacing_way(ctx_, way);
    ut_txv_set_start_vrx(ctx_, start_vrx);
    ut_txv_set_st22_rtp_level(ctx_, st22);
    ut_txv_set_disable_bulk(ctx_, disable_bulk);
    return ut_txv_init_rl_pacing(ctx_, 1, 0, false, trained, wide) == 0;
  }
  uint64_t EpochTai(uint64_t epoch) const {
    return st_epoch_to_tai(epoch, f_->mul, f_->den);
  }
  /* where a pre-fill of vrx packets starts, before the snap */
  long double Edge(uint64_t epoch) const {
    return (long double)EpochTai(epoch) + ut_txv_pacing_tr_offset(ctx_) -
           ut_txv_pacing_vrx(ctx_) * ut_txv_pacing_trs(ctx_);
  }
  /* packet 0's target of the frame tv_pacing_sync() schedules for epoch, -1 on error */
  long double FirstTarget(uint64_t epoch) {
    ut_txv_set_cur_epochs(ctx_, epoch - 1);
    ut_txv_set_mock_ptp_time(ctx_, EpochTai(epoch - 1));
    if (ut_txv_sync_pacing(ctx_, 0) < 0 || ut_txv_cur_epochs(ctx_) != epoch) return -1;
    return ut_txv_ptp_time_cursor(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
  const UtNarrowFormat* f_ = nullptr;
};

/* At zero TX latency EBU LIST reads VRX ceil((epoch + tr_offset - start) / trs), plus
 * bulk - 1 where TSC and PTP send a bulk back to back at its first packet's target. On
 * both tick phases, for every pacing way but RL at either bulk, the start snaps to a
 * 90 kHz tick that keeps that within VRX_full narrow: for the default pre-fill, also when
 * a start_vrx past tr_offset is rejected, and for a start_vrx just under VRX_full where
 * the schedule is one packet per trs. BE has only its start checked. */
TEST_F(St20TxPreFillSnap, SnappedStartKeepsNarrowVrxOnEveryPhase) {
  for (const auto& w : kUtNonRlWays)
    for (bool disable_bulk : {false, true})
      for (const auto& f : kUtNarrowFormats) {
        const uint16_t start_vrxs[] = {0, 1000, (uint16_t)(f.vrx_full - 2),
                                       (uint16_t)(f.vrx_full - 1)};
        for (uint16_t start_vrx : start_vrxs) {
          SCOPED_TRACE(std::string(w.name) + (disable_bulk ? " DISABLE_BULK " : " ") +
                       f.name + " start_vrx " + std::to_string(start_vrx));
          const uint32_t bulk = disable_bulk || w.way == UT_TXV_PACING_TSC_NARROW ? 1 : 4;
          const uint32_t burst =
              w.way == UT_TXV_PACING_TSC || w.way == UT_TXV_PACING_PTP ? bulk - 1 : 0;
          /* a user start_vrx is not cut by bulk - 1, so a burst overfills it anyway */
          if (start_vrx && start_vrx < 1000 && burst) continue;
          ASSERT_TRUE(Init(f, w.way, false, start_vrx, false, disable_bulk));
          ASSERT_EQ(ut_txv_bulk(ctx_), bulk);
          const uint32_t vrx =
              start_vrx && start_vrx < 1000 ? start_vrx : f.vrx_full - (bulk - 1);
          ASSERT_EQ(ut_txv_pacing_vrx(ctx_), vrx);
          const long double trs = ut_txv_pacing_trs(ctx_);
          ASSERT_NEAR((double)trs, (double)f.trs, 1e-6);

          for (uint64_t epoch = 1000; epoch < 1002; epoch++) {
            SCOPED_TRACE(epoch);
            const long double start = FirstTarget(epoch);
            ASSERT_GT(start, 0);
            const long double drain = EpochTai(epoch) + ut_txv_pacing_tr_offset(ctx_);
            EXPECT_EQ((uint64_t)start,
                      ut_txv_round_to_media_clk((uint64_t)start, kUtRlRate90k));
            /* BE sends the packets behind packet 0 at line rate, off this schedule */
            if (w.way != UT_TXV_PACING_BE) {
              EXPECT_LE((uint32_t)ceill((drain - start) / trs) + burst, f.vrx_full);
            }
            EXPECT_LT(start, Edge(epoch) + kUtTickNs);
          }
        }
      }
}

/* Outside RL a pre-fill of a tick or more, wide or from start_vrx, starts on the first
 * tick at or after its edge, truncated to a ns, so packet 0 stays before tr_offset */
TEST_F(St20TxPreFillSnap, APreFillOfATickOrMoreSnapsUp) {
  const struct {
    const char* name;
    const UtNarrowFormat& f;
    bool wide;
    uint16_t start_vrx;
  } cases[] = {{"wide", kUt2160p59, true, 0},
               {"start_vrx 30", kUt2160p59, false, 30},
               {"start_vrx 12", kUt2160p59, false, 12},
               {"start_vrx 3", kUt1080p59, false, 3}};

  for (const auto& w : kUtNonRlWays)
    for (const auto& c : cases) {
      SCOPED_TRACE(std::string(w.name) + " " + c.f.name + " " + c.name);
      ASSERT_TRUE(Init(c.f, w.way, c.wide, c.start_vrx, false));
      ASSERT_GE(ut_txv_pacing_vrx(ctx_) * ut_txv_pacing_trs(ctx_), kUtTickNs);

      for (uint64_t epoch = 1000; epoch < 1002; epoch++) {
        SCOPED_TRACE(epoch);
        const long double start = FirstTarget(epoch);
        ASSERT_GT(start, 0);
        const uint64_t edge = (uint64_t)Edge(epoch);
        EXPECT_EQ((uint64_t)start,
                  ut_txv_round_to_media_clk((uint64_t)start, kUtRlRate90k));
        EXPECT_GE((uint64_t)start, edge);
        EXPECT_LT(start, edge + kUtTickNs);
      }
    }
}

/* A pre-fill under a tick cannot overfill VRX with the nearest snap, and snapped up its
 * packet 0 could pass TRoffset: it keeps the nearest snap, as ST22's empty one does */
TEST_F(St20TxPreFillSnap, ASubTickPreFillKeepsTheNearestSnap) {
  const struct {
    const char* name;
    const UtNarrowFormat& f;
    uint16_t start_vrx;
    bool st22;
  } cases[] = {{"st22", kUt2160p59, 0, true},
               {"start_vrx 11", kUt2160p59, 11, false},
               {"start_vrx 10", kUt2160p59, 10, false},
               {"start_vrx 2", kUt1080p59, 2, false}};

  for (const auto& w : kUtNonRlWays)
    for (const auto& c : cases) {
      SCOPED_TRACE(std::string(w.name) + " " + c.f.name + " " + c.name);
      ASSERT_TRUE(Init(c.f, w.way, false, c.start_vrx, c.st22));
      ASSERT_LT(ut_txv_pacing_vrx(ctx_) * ut_txv_pacing_trs(ctx_), kUtTickNs);

      for (uint64_t epoch = 1000; epoch < 1002; epoch++) {
        SCOPED_TRACE(epoch);
        const long double start = FirstTarget(epoch);
        ASSERT_GT(start, 0);
        EXPECT_EQ((uint64_t)start,
                  ut_txv_round_to_media_clk((uint64_t)Edge(epoch), kUtRlRate90k));
        if (c.start_vrx) {
          EXPECT_LT(start, EpochTai(epoch) + ut_txv_pacing_tr_offset(ctx_));
        }
      }
    }
}

/* RL keeps the nearest snap, which its snap_loss_ns VRX budget assumes */
TEST_F(St20TxPreFillSnap, RlKeepsTheNearestSnap) {
  ASSERT_TRUE(Init(kUt2160p59, UT_TXV_PACING_RL, false, 0, false));
  ASSERT_GE(ut_txv_pacing_vrx(ctx_) * ut_txv_pacing_trs(ctx_), kUtTickNs);

  for (uint64_t epoch = 1000; epoch < 1002; epoch++) {
    SCOPED_TRACE(epoch);
    const long double start = FirstTarget(epoch);
    ASSERT_GT(start, 0);
    EXPECT_EQ((uint64_t)start,
              ut_txv_round_to_media_clk((uint64_t)Edge(epoch), kUtRlRate90k));
  }
}

/* After an EXACT frame the next frame moves one epoch on only if its snapped start comes
 * within a frame time of the EXACT start: an EXACT start a frame time, floored to a ns,
 * before it keeps that epoch, and one 1 ns later moves it on, on every tick phase and
 * non-RL way, for a default pre-fill and a start_vrx of 2, under a tick from 1080p up */
TEST_F(St20TxPreFillSnap, TheFrameAfterAnExactFrameIsJudgedOnItsSnappedStart) {
  for (const auto& w : kUtNonRlWays)
    for (const auto& f : kUtNarrowFormats)
      for (uint16_t start_vrx : {0, 2}) {
        SCOPED_TRACE(std::string(w.name) + " " + f.name + " start_vrx " +
                     std::to_string(start_vrx));
        ASSERT_TRUE(Init(f, w.way, false, start_vrx, false));
        ut_txv_set_exact_user_pacing(ctx_, true);
        const long double frame_time = ut_txv_pacing_frame_time(ctx_);

        for (uint64_t epoch = 1000; epoch < 1002; epoch++)
          for (uint64_t later : {0, 1}) {
            SCOPED_TRACE(std::to_string(epoch) + " later " + std::to_string(later));
            const long double next_start = FirstTarget(epoch + 1);
            ASSERT_GT(next_start, 0);
            const uint64_t exact_tai = (uint64_t)floorl(next_start - frame_time) + later;
            ut_txv_set_cur_epochs(ctx_, epoch - 1);
            ut_txv_set_mock_ptp_time(ctx_, EpochTai(epoch - 1));
            ASSERT_EQ(ut_txv_sync_pacing(ctx_, exact_tai), 0);
            ASSERT_EQ(ut_txv_cur_epochs(ctx_), epoch);

            ASSERT_EQ(ut_txv_sync_pacing(ctx_, 0), 0);
            EXPECT_EQ(ut_txv_cur_epochs(ctx_), epoch + 1 + later);
            EXPECT_GE(ut_txv_ptp_time_cursor(ctx_), exact_tai + frame_time);
          }
      }
}
