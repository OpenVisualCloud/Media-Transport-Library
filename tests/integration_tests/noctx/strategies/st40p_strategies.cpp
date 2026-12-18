/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright(c) 2025 Intel Corporation */

#include "st40p_strategies.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <stdexcept>
#include <utility>

#include "core/constants.hpp"
#include "handlers/st40p_handler.hpp"

namespace {

int64_t rxAfterRtpInstantNs(const st40_frame_info* info) {
  const uint64_t rtp_ns =
      st10_media_clk_to_tai(info->receive_timestamp, info->rtp_timestamp, VIDEO_CLOCK_HZ);
  return static_cast<int64_t>(info->receive_timestamp - rtp_ns);
}

}  // namespace

St40pDefaultPacingOracle::St40pDefaultPacingOracle(St40pHandler* parentHandler)
    : FrameTestStrategy(parentHandler, false, true),
      rate(st20pFrameRate(parentHandler->sessionsOpsTx.fps)) {
}

void St40pDefaultPacingOracle::rxTestFrameModifier(void* frame, size_t /*frame_size*/) {
  auto* info = static_cast<st40_frame_info*>(frame);
  const uint64_t frame_idx = idx_rx++;
  const uint64_t epoch =
      st20pNearestEpoch(rate, st10_media_clk_to_tai(info->receive_timestamp,
                                                    info->rtp_timestamp, VIDEO_CLOCK_HZ));

  EXPECT_EQ(info->rtp_timestamp,
            st10_tai_to_media_clk(st20pEpochTaiNs(rate, epoch), VIDEO_CLOCK_HZ))
      << " idx_rx: " << frame_idx << " epoch: " << epoch;
  if (frame_idx) {
    EXPECT_EQ(epoch, lastEpoch + 1) << " idx_rx: " << frame_idx;
  }
  const int64_t delta_ns = rxAfterRtpInstantNs(info);
  EXPECT_GE(delta_ns, 0) << " idx_rx: " << frame_idx << " arrived before its RTP instant";
  EXPECT_LE(delta_ns, kSt40pMaxLateNs) << " idx_rx: " << frame_idx;
  lastEpoch = epoch;
}

St40pRxGapRecorder::St40pRxGapRecorder(St40pHandler* parentHandler)
    : FrameTestStrategy(parentHandler, false, true) {
}

void St40pRxGapRecorder::rxTestFrameModifier(void* frame, size_t /*frame_size*/) {
  const int64_t delta_ns = rxAfterRtpInstantNs(static_cast<st40_frame_info*>(frame));
  if (delta_ns < 0 || delta_ns > kSt40pMaxLateNs) offEpochFrames++;

  const auto now = std::chrono::steady_clock::now();
  const uint64_t gap_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(now - lastRx).count();
  if (idx_rx++ && gap_ns > maxGapNs) maxGapNs = gap_ns;
  lastRx = now;
}

St40pUserPacingOracle::St40pUserPacingOracle(St40pHandler* parentHandler,
                                             std::vector<double> offsetMultipliers)
    : FrameTestStrategy(parentHandler, true, true),
      timestampOffsetMultipliers(std::move(offsetMultipliers)) {
  initializeTiming(parentHandler);
}

void St40pUserPacingOracle::txTestFrameModifier(void* frame, size_t /*frame_size*/) {
  auto* info = static_cast<st40_frame_info*>(frame);
  info->tfmt = ST10_TIMESTAMP_FMT_TAI;
  info->timestamp = plannedTimestampNs(idx_tx);
  idx_tx++;
}

void St40pUserPacingOracle::rxTestFrameModifier(void* frame, size_t /*frame_size*/) {
  auto* info = static_cast<st40_frame_info*>(frame);
  const uint64_t frame_idx = idx_rx++;

  const uint64_t expected_transmit_time_ns = expectedTransmitTimeNs(frame_idx);
  const uint64_t expected_media_clk =
      st10_tai_to_media_clk(expected_transmit_time_ns, VIDEO_CLOCK_HZ);

  verifyReceiveTiming(frame_idx, info->receive_timestamp, expected_transmit_time_ns);
  verifyMediaClock(frame_idx, info->timestamp, expected_media_clk);
  verifyTimestampStep(frame_idx, info->timestamp);

  lastTimestamp = info->timestamp;
}

uint64_t St40pUserPacingOracle::plannedTimestampNs(uint64_t frame_idx) const {
  double base = plannedTimestampBaseNs(frame_idx);
  double offset = frameTimeNs * offsetMultiplierForFrame(frame_idx);
  double adjusted = base + offset;
  return adjusted <= 0.0 ? 0 : static_cast<uint64_t>(adjusted);
}

double St40pUserPacingOracle::plannedTimestampBaseNs(uint64_t frame_idx) const {
  double base = startingTime + frame_idx * frameTimeNs;
  return base < 0.0 ? 0.0 : base;
}

double St40pUserPacingOracle::offsetMultiplierForFrame(uint64_t frame_idx) const {
  if (timestampOffsetMultipliers.empty()) {
    return 0;
  }

  size_t loop_idx = frame_idx % timestampOffsetMultipliers.size();
  return timestampOffsetMultipliers[loop_idx];
}

uint64_t St40pUserPacingOracle::expectedTransmitTimeNs(uint64_t frame_idx) const {
  /* the nearest epoch, sent at the instant of its 90 kHz tick */
  return st20pRoundedLaunchNs(
      rate, st20pNearestEpoch(rate, plannedTimestampNs(frame_idx)), 0, 0, 0);
}

void St40pUserPacingOracle::verifyReceiveTiming(
    uint64_t frame_idx, uint64_t receive_time_ns,
    uint64_t expected_transmit_time_ns) const {
  const int64_t delta_ns = static_cast<int64_t>(receive_time_ns) -
                           static_cast<int64_t>(expected_transmit_time_ns);
  EXPECT_GE(delta_ns, 0) << "st40p_user_pacing frame " << frame_idx
                         << " arrived before snapped epoch";
  EXPECT_LE(delta_ns, kSt40pMaxLateNs)
      << " idx_rx: " << frame_idx << " delta(ns): " << delta_ns
      << " receive timestamp(ns): " << receive_time_ns
      << " expected (snapped) timestamp(ns): " << expected_transmit_time_ns;
}

void St40pUserPacingOracle::verifyMediaClock(uint64_t frame_idx,
                                             uint64_t timestamp_media_clk,
                                             uint64_t expected_media_clk) const {
  EXPECT_EQ(timestamp_media_clk, expected_media_clk)
      << " idx_rx: " << frame_idx << " expected media clk: " << expected_media_clk
      << " received timestamp: " << timestamp_media_clk;
}

void St40pUserPacingOracle::verifyTimestampStep(uint64_t frame_idx,
                                                uint64_t current_timestamp) {
  if (!lastTimestamp) {
    return;
  }

  double current_target = plannedTimestampBaseNs(frame_idx);
  double previous_target = plannedTimestampBaseNs(frame_idx ? frame_idx - 1 : 0);
  const uint64_t expected_step = st10_tai_to_media_clk(current_target, VIDEO_CLOCK_HZ) -
                                 st10_tai_to_media_clk(previous_target, VIDEO_CLOCK_HZ);

  const uint64_t diff = current_timestamp - lastTimestamp;
  EXPECT_EQ(diff, expected_step) << " idx_rx: " << frame_idx << " diff: " << diff;
}

void St40pUserPacingOracle::initializeTiming(St40pHandler* handler) {
  if (!handler) {
    throw std::invalid_argument("St40pUserPacingOracle expects a valid handler");
  }

  double framerate = st_frame_rate(handler->sessionsOpsTx.fps);
  if (framerate <= 0.0) {
    framerate = 60.0;
  }

  frameTimeNs = static_cast<long double>(NS_PER_S) / framerate;
  rate = st20pFrameRate(handler->sessionsOpsTx.fps);

  if (frameTimeNs <= 0.0) {
    frameTimeNs = static_cast<long double>(NS_PER_S) / 25.0;
  }

  startingTime = frameTimeNs * kSt40pUserPacingStartFrames;
}

St40pExactUserPacingOracle::St40pExactUserPacingOracle(
    St40pHandler* parentHandler, std::vector<double> offsetMultipliers)
    : St40pUserPacingOracle(parentHandler, std::move(offsetMultipliers)) {
}

uint64_t St40pExactUserPacingOracle::expectedTransmitTimeNs(uint64_t frame_idx) const {
  return plannedTimestampNs(frame_idx);
}

void St40pExactUserPacingOracle::verifyTimestampStep(uint64_t /*frame_idx*/,
                                                     uint64_t /*ts*/) {
  /* In exact mode the user controls the step, so we don't enforce a fixed increment. */
}
