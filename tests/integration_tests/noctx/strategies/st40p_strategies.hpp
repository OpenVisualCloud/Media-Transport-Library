/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright(c) 2025 Intel Corporation */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <vector>

#include "core/strategy.hpp"
#include "strategies/st20p_strategies.hpp"
#include "test_util.h"

class St40pHandler;

/* ST 2110-40:2023 6.5 (the default absent TM=LLTM, per 7): a sender transmits no
 * later than T_EPO(j) + T_D, T_D = 1 ms. There is no ST 2110-21 style narrow
 * window for ANC, so no video-style microsecond bound. */
constexpr int64_t kSt40pMaxLateNs = 1 * NS_PER_MS;
/* The user-paced plan starts this many frames after PTP zero. */
constexpr double kSt40pUserPacingStartFrames = 70.0;

/* Default pacing oracle. Checks on every RX frame n, k(n) the epoch nearest the
 * instant of its RTP timestamp:
 * 1. RTP == tick90k(epoch k(n))
 * 2. k(n) == k(n - 1) + 1, so the RTP steps 1501/1502 at 59.94p
 * 3. software RX time - RTP instant in [0, kSt40pMaxLateNs]
 * These are the ANC rules: ST 2110-10:2022 §7.6.1 (p11) by ST 2110-40:2023 §5.4 (p7).
 * ST 2110-41:2024 §5.3 (p6) leaves the RTP clock of fast metadata to the document of
 * its data item, so for fast metadata the epoch grid and the 1 ms are the choice of MTL.
 * Its own timing rules are §5.1 (p5), one packet each 500 ms, and §7 (p8).
 */
class St40pDefaultPacingOracle : public FrameTestStrategy {
 public:
  explicit St40pDefaultPacingOracle(St40pHandler* parentHandler);

  void rxTestFrameModifier(void* frame, size_t frame_size) override;

 protected:
  St20pFrameRate rate;
  uint64_t lastEpoch = 0;
};

/* No checks: the largest gap between two RX frames, and the RX frames whose software
 * RX time is not in [0, kSt40pMaxLateNs] after the instant of their RTP timestamp. */
class St40pRxGapRecorder : public FrameTestStrategy {
 public:
  explicit St40pRxGapRecorder(St40pHandler* parentHandler);

  void rxTestFrameModifier(void* frame, size_t frame_size) override;

  std::atomic<uint64_t> maxGapNs{0};
  std::atomic<uint32_t> offEpochFrames{0};

 private:
  std::chrono::steady_clock::time_point lastRx;
};

/* USER_PACING oracle. TX requests t_user(n) = (kSt40pUserPacingStartFrames + n +
 * offset[n % size]) * T from PTP zero; the expected TX is the instant of the 90 kHz tick
 * of the epoch nearest t_user(n) (expectedTransmitTimeNs()).
 * Checks on every RX frame n:
 * 1. software RX time - expected TX in [0, kSt40pMaxLateNs]  verifyReceiveTiming()
 * 2. RTP == tick90k(expected TX)                            verifyMediaClock()
 * 3. RTP step == tick90k(base(n)) - tick90k(base(n - 1)),
 *    base(n) = t_user(n) without its offset                verifyTimestampStep()
 */
class St40pUserPacingOracle : public FrameTestStrategy {
 public:
  explicit St40pUserPacingOracle(St40pHandler* parentHandler = nullptr,
                                 std::vector<double> offsetMultipliers = {});

  void txTestFrameModifier(void* frame, size_t frame_size) override;
  void rxTestFrameModifier(void* frame, size_t frame_size) override;

 protected:
  void initializeTiming(St40pHandler* handler);
  uint64_t plannedTimestampNs(uint64_t frame_idx) const;
  double plannedTimestampBaseNs(uint64_t frame_idx) const;
  double offsetMultiplierForFrame(uint64_t frame_idx) const;
  virtual uint64_t expectedTransmitTimeNs(uint64_t frame_idx) const;
  virtual void verifyReceiveTiming(uint64_t frame_idx, uint64_t receive_time_ns,
                                   uint64_t expected_transmit_time_ns) const;
  void verifyMediaClock(uint64_t frame_idx, uint64_t timestamp_media_clk,
                        uint64_t expected_media_clk) const;
  virtual void verifyTimestampStep(uint64_t frame_idx, uint64_t current_timestamp);

  St20pFrameRate rate;
  long double frameTimeNs = 0.0;
  long double startingTime = 0;
  uint64_t lastTimestamp = 0;
  std::vector<double> timestampOffsetMultipliers;
};

/* EXACT_USER_PACING oracle: St40pUserPacingOracle with the expected TX = t_user(n)
 * itself; check 3 is not made. */
class St40pExactUserPacingOracle : public St40pUserPacingOracle {
 public:
  explicit St40pExactUserPacingOracle(St40pHandler* parentHandler = nullptr,
                                      std::vector<double> offsetMultipliers = {});

 protected:
  uint64_t expectedTransmitTimeNs(uint64_t frame_idx) const override;
  void verifyTimestampStep(uint64_t frame_idx, uint64_t current_timestamp) override;
};
