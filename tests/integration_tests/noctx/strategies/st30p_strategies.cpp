/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

/* Oracles of the ST30p pacing and redundancy tests. See README.md, "Test catalogue".
 */

#include "st30p_strategies.hpp"

#include <gtest/gtest.h>

#include <stdexcept>

#include "handlers/st30p_handler.hpp"

namespace {
/* Normal ST30 labels frame 0 with the packet-grid point it is sent at, not PTP zero. */
void expectFirstFrameOnPacketGrid(const st30_frame* f, const St30pHandler* handler) {
  const uint32_t sampling = st30_get_sample_rate(handler->sessionsOpsRx.sampling);
  const uint64_t packet_ns = st30_get_packet_time(handler->sessionsOpsRx.ptime);
  const uint64_t rtp_tai =
      st10_media_clk_to_tai(f->receive_timestamp, f->timestamp, sampling);
  EXPECT_EQ(rtp_tai % packet_ns, 0u)
      << "frame 0 RTP time " << rtp_tai << " is off the " << packet_ns << " ns grid";
  ASSERT_LE(rtp_tai, f->receive_timestamp)
      << "frame 0 RTP time " << rtp_tai << " is after its receive time";
  EXPECT_LT(f->receive_timestamp - rtp_tai, handler->nsFramebuffTime)
      << "frame 0 RTP time " << rtp_tai << " is a frame or more before its receive time "
      << f->receive_timestamp;
}
}  // namespace

St30pDefaultPacingOracle::St30pDefaultPacingOracle(St30pHandler* parentHandler)
    : FrameTestStrategy(parentHandler, false, true), lastTimestamp(0) {
}

void St30pDefaultPacingOracle::rxTestFrameModifier(void* frame, size_t /*frame_size*/) {
  auto* f = static_cast<st30_frame*>(frame);
  auto* st30pParent = static_cast<St30pHandler*>(parent);
  uint64_t sampling = st30_get_sample_rate(st30pParent->sessionsOpsRx.sampling);
  uint64_t framebuffTime = st10_tai_to_media_clk(st30pParent->nsFramebuffTime, sampling);

  if (idx_rx == 0) {
    expectFirstFrameOnPacketGrid(f, st30pParent);
  } else {
    constexpr int64_t kSt30pDefaultEarlyMaxNs = static_cast<int64_t>(100) * NS_PER_US;
    constexpr int64_t kSt30pDefaultLateMaxNs = static_cast<int64_t>(300) * NS_PER_US;
    const uint64_t rtp_ns = st10_media_clk_to_tai(f->receive_timestamp, f->timestamp,
                                                  static_cast<uint32_t>(sampling));
    const int64_t arrival_offset_ns =
        static_cast<int64_t>(f->receive_timestamp) - static_cast<int64_t>(rtp_ns);
    EXPECT_GE(arrival_offset_ns, -kSt30pDefaultEarlyMaxNs)
        << " idx_rx: " << idx_rx << " arrival_offset_ns: " << arrival_offset_ns
        << " receive_timestamp: " << f->receive_timestamp << " rtp_ns: " << rtp_ns;
    EXPECT_LE(arrival_offset_ns, kSt30pDefaultLateMaxNs)
        << " idx_rx: " << idx_rx << " arrival_offset_ns: " << arrival_offset_ns
        << " receive_timestamp: " << f->receive_timestamp << " rtp_ns: " << rtp_ns;
  }
  if (lastTimestamp != 0) {
    uint64_t diff = f->timestamp - lastTimestamp;
    EXPECT_TRUE(diff == framebuffTime) << " idx_rx: " << idx_rx << " diff: " << diff;
  }

  lastTimestamp = f->timestamp;
  idx_rx++;
}

St30pUserPacingOracle::St30pUserPacingOracle(St30pHandler* parentHandler, bool enableRx)
    : St30pDefaultPacingOracle(parentHandler) {
  enable_tx_modifier = true;
  enable_rx_modifier = enableRx;
  if (enableRx && parentHandler)
    rxPhc.start(parentHandler->sessionsOpsRx.port.port[MTL_SESSION_PORT_P]);
}

void St30pUserPacingOracle::txTestFrameModifier(void* frame, size_t /*frame_size*/) {
  auto* f = static_cast<st30_frame*>(frame);
  auto* st30pParent = static_cast<St30pHandler*>(parent);
  ASSERT_NE(st30pParent, nullptr);
  ASSERT_TRUE(timingInitialized) << "Call St30pUserPacingOracle::initializeTiming from "
                                    "the test before sending frames";
  f->tfmt = ST10_TIMESTAMP_FMT_TAI;
  f->timestamp = plannedTimestampNs(idx_tx);
  idx_tx++;
}

void St30pUserPacingOracle::rxTestFrameModifier(void* frame, size_t /*frame_size*/) {
  auto* f = static_cast<st30_frame*>(frame);
  auto* st30pParent = static_cast<St30pHandler*>(parent);
  ASSERT_NE(st30pParent, nullptr);
  ASSERT_TRUE(timingInitialized)
      << "Call St30pUserPacingOracle::initializeTiming from the "
         "test before validating frames";

  const uint64_t frame_idx = idx_rx++;
  const uint64_t expected_timestamp_ns = plannedTimestampNs(frame_idx);
  const uint64_t sampling = st30_get_sample_rate(st30pParent->sessionsOpsRx.sampling);
  const uint64_t expected_media_clk =
      st10_tai_to_media_clk(expected_timestamp_ns, sampling);

  verifyReceiveTiming(frame_idx, f, expected_timestamp_ns);
  verifyMediaClock(frame_idx, f->timestamp, expected_media_clk);
  verifyTimestampStep(frame_idx, f->timestamp, sampling);

  lastTimestamp = f->timestamp;
}

void St30pUserPacingOracle::initializeTiming(St30pHandler* handler) {
  if (!handler) {
    throw std::invalid_argument("St30pUserPacingOracle expects a valid handler");
  }
  if (timingInitialized) {
    return;
  }

  frameTimeNs = static_cast<double>(handler->nsFramebuffTime);
  startingTime = static_cast<uint64_t>(frameTimeNs * kSt30pUserPacingStartBuffers);
  timingInitialized = true;
}

uint64_t St30pUserPacingOracle::plannedTimestampNs(uint64_t frame_idx) const {
  double base = startingTime + frame_idx * frameTimeNs;
  return base <= 0.0 ? 0 : static_cast<uint64_t>(base);
}

void St30pUserPacingOracle::verifyReceiveTiming(uint64_t frame_idx,
                                                const st30_frame* frame,
                                                uint64_t expected_timestamp_ns) {
  auto* handler = static_cast<St30pHandler*>(parent);
  const mtl_handle mt = handler->ctx->handle;
  RxTime rx;
  if (!rxPhc.receiveTimeMonotonicRaw(frame_idx, frame->receive_timestamp,
                                     handler->sessionsOpsRx.port.port[MTL_SESSION_PORT_P],
                                     mt, &rx))
    return;

  const RxTime ptp = monotonicRawToPtp(mt, rx);
  const uint64_t receive_time_ns = ptp.ns;
  const int64_t delta_ns =
      static_cast<int64_t>(receive_time_ns) - static_cast<int64_t>(expected_timestamp_ns);
  int64_t expected_delta_ns = kSt30pRxToleranceNs;
  if (frame_idx == 0) {
    expected_delta_ns = kSt30pFirstBufferRxToleranceNs;
  }

  EXPECT_GE(delta_ns - ptp.u_ns, 0)
      << " idx_rx: " << frame_idx << " delta(ns): " << delta_ns << "+-" << ptp.u_ns
      << " receive timestamp(ns): " << receive_time_ns
      << " expected timestamp(ns): " << expected_timestamp_ns;
  EXPECT_LE(delta_ns + ptp.u_ns, expected_delta_ns)
      << " idx_rx: " << frame_idx << " delta(ns): " << delta_ns << "+-" << ptp.u_ns
      << " receive timestamp(ns): " << receive_time_ns
      << " expected timestamp(ns): " << expected_timestamp_ns;
}

void St30pUserPacingOracle::verifyMediaClock(uint64_t frame_idx,
                                             uint64_t timestamp_media_clk,
                                             uint64_t expected_media_clk) const {
  EXPECT_EQ(timestamp_media_clk, expected_media_clk)
      << " idx_rx: " << frame_idx << " expected media clk: " << expected_media_clk
      << " received timestamp: " << timestamp_media_clk;
}

void St30pUserPacingOracle::verifyTimestampStep(uint64_t frame_idx,
                                                uint64_t current_timestamp,
                                                uint64_t sampling_hz) {
  if (!lastTimestamp) {
    return;
  }

  double current_target = startingTime + frame_idx * frameTimeNs;
  double previous_target = startingTime + (frame_idx ? frame_idx - 1 : 0) * frameTimeNs;
  double expected_step_ns = current_target - previous_target;
  if (expected_step_ns < 0.0) {
    expected_step_ns = 0.0;
  }

  uint64_t expected_step_input = static_cast<uint64_t>(expected_step_ns);
  const uint64_t expected_step = st10_tai_to_media_clk(expected_step_input, sampling_hz);
  const uint64_t diff = current_timestamp - lastTimestamp;
  EXPECT_EQ(diff, expected_step) << " idx_rx: " << frame_idx << " diff: " << diff;
}
