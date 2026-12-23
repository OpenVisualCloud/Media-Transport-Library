/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "core/test_fixture.hpp"
#include "strategies/st40p_strategies.hpp"

namespace {

/* The packets of the RX port: 0 is a link or cable fault, not a pacing fault. */
uint64_t RxPortPackets(mtl_handle mt) {
  struct mtl_port_status st = {};
  return mtl_get_port_stats(mt, MTL_PORT_R, &st) == 0 ? st.rx_packets : 0;
}

std::atomic<uint64_t> g_epoch_recovery_start_ns{0};
std::atomic<int64_t> g_epoch_recovery_future_offset_ns{0};

uint64_t EpochRecoveryMonotonicNowNs() {
  struct timespec spec;
  clock_gettime(CLOCK_MONOTONIC, &spec);
  return (uint64_t)spec.tv_sec * NS_PER_S + spec.tv_nsec;
}

/* Simulates a PHC seeded from the host system clock (ahead of the true PTP
 * grandmaster) that later gets corrected by the PTP servo. Returns
 * elapsed-since-first-call plus a controllable offset the test steps to 0
 * mid-run to emulate that correction. */
uint64_t EpochRecoveryPtpClockNow(void* priv) {
  (void)priv;
  uint64_t start = g_epoch_recovery_start_ns.load(std::memory_order_acquire);
  if (!start) {
    start = EpochRecoveryMonotonicNowNs();
    g_epoch_recovery_start_ns.store(start, std::memory_order_release);
  }
  int64_t offset = g_epoch_recovery_future_offset_ns.load(std::memory_order_acquire);
  return (EpochRecoveryMonotonicNowNs() - start) + offset;
}

struct OnwardRecovery {
  uint64_t before = 0;
  uint64_t last = 0;
  bool recovered = false;
};

/* Steps the clock back to real time, then polls stat_epoch_onward each 1 s, up to 4
 * times. A session that resyncs on the first frame after the step grows the stat once. */
template <typename OnwardFn>
OnwardRecovery StepClockBackAndPollOnward(OnwardFn onward) {
  OnwardRecovery r;
  r.before = r.last = onward();
  g_epoch_recovery_future_offset_ns.store(0, std::memory_order_release);
  for (int i = 0; i < 4 && !r.recovered; i++) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const uint64_t now = onward();
    r.recovered = now > r.before && now == r.last;
    r.last = now;
  }
  return r;
}

/* Shared repro body: tv_frame_count_since_epoch() (the epoch/onward-gap
 * math under test) runs identically for every st21_tx_pacing_way -- the
 * pacing way only changes how packets are scheduled onto the wire, not how
 * the epoch catch-up gap is computed. Parametrizing over pacing_way confirms
 * (or disproves) that the bug is pacing-way-specific rather than TSN-only. */
void RunEpochOnwardRecoveryCase(NoCtxTest* self, struct st_tests_context* ctx,
                                enum st21_tx_pacing_way pacing_way) {
  /* Offset must exceed pacing->max_onward_epochs (~1s of frames) so the
   * post-step gap actually trips stat_epoch_onward instead of being
   * absorbed as ordinary jitter. */
  constexpr int64_t kFutureOffsetNs = 3 * (int64_t)NS_PER_S;
  g_epoch_recovery_start_ns.store(0, std::memory_order_release);
  g_epoch_recovery_future_offset_ns.store(kFutureOffsetNs, std::memory_order_release);

  ctx->para.pacing = pacing_way;
  /* TSN launch-time pacing compares against the phc, which only the
   * built-in ptp service (fed by ptp_get_time_fn above) disciplines. */
  if (pacing_way == ST21_TX_PACING_WAY_TSN) ctx->para.flags |= MTL_FLAG_PTP_ENABLE;
  /* Shorten the periodic "M T DEV STATE" stat dump (default 10s) so the run
   * below comfortably covers several dumps without needing a long sleep. */
  ctx->para.dump_period_s = 2;
  self->initDefaultContext(EpochRecoveryPtpClockNow);
  if (::testing::Test::HasFatalFailure()) return;

  /* No frame-content/timestamp strategy: St20pDefaultPacingOracle assumes a
   * steady real-time-correlated clock, which this test deliberately violates
   * to reproduce the bug. Only stat_epoch_onward is asserted on below. */
  auto bundle =
      self->createSt20pHandlerBundle(/*createTx=*/true, /*createRx=*/true, nullptr);

  bundle.handler->startSession();
  ASSERT_EQ(mtl_start(ctx->handle), 0);

  /* let the session settle and transmit for a while against the inflated clock */
  std::this_thread::sleep_for(std::chrono::seconds(6));

  struct st20_tx_user_stats stats = {};
  const OnwardRecovery r = StepClockBackAndPollOnward([&]() {
    EXPECT_EQ(st20p_tx_get_session_stats(bundle.handler->sessionsHandleTx, &stats), 0);
    return stats.common.stat_epoch_onward;
  });

  const uint64_t sent_after_recovery = stats.common.stat_frames_sent;
  const uint64_t rx_after_recovery = bundle.handler->rxFrames();
  std::this_thread::sleep_for(std::chrono::seconds(1));
  ASSERT_EQ(st20p_tx_get_session_stats(bundle.handler->sessionsHandleTx, &stats), 0);

  bundle.handler->stopSession();

  EXPECT_GT(r.last, r.before)
      << "simulated backward PTP step did not trigger stat_epoch_onward";
  EXPECT_TRUE(r.recovered)
      << "stat_epoch_onward kept incrementing after the simulated PTP correction "
         "(cumulative value "
      << r.last
      << ") -- TX pacing never recovered from an epoch initialized ahead of real time";
  EXPECT_GT(stats.common.stat_frames_sent, sent_after_recovery)
      << "TX stat_frames_sent did not advance after PTP epoch recovery";
  EXPECT_GT(bundle.handler->rxFrames(), rx_after_recovery)
      << "RX frames did not advance after PTP epoch recovery; the RX port got "
      << RxPortPackets(ctx->handle) << " packets (0: its link is down)";
}

/* Waits for the first complete RX frame with a generous bound, since real PF
 * hardware RX flow/ARP establishment latency (not sampling-window size) is
 * what actually varies run to run -- confirmed via RX_VIDEO_SESSION logging
 * 0 pkts for the whole run when a fixed pre-sleep was used instead. Once
 * flowing, discards kWarmupFrames more complete frames, then samples up to
 * kMaxSampleFrames within a separate, steady-state-only deadline. Returns
 * the total complete-frame count observed; span_ratios gets one
 * observed/expected packet-train-span ratio per sampled frame with adequate
 * st20_rx_tp_meta coverage. */
int CollectPacingSpanRatios(NoCtxTest::St20pHandlerBundle& bundle, double trs_ns,
                            std::vector<double>& span_ratios) {
  constexpr int kWarmupFrames = 5;
  constexpr int kMaxSampleFrames = 20;
  st20p_rx_handle rx = bundle.handler->sessionsHandleRx;
  int complete_frames = 0;
  int sampled_frames = 0;

  auto first_frame_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (complete_frames == 0 &&
         std::chrono::steady_clock::now() < first_frame_deadline) {
    struct st_frame* frame = st20p_rx_get_frame(rx);
    if (!frame) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    if (frame->status == ST_FRAME_STATUS_COMPLETE) complete_frames++;
    st20p_rx_put_frame(rx, frame);
  }

  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
  while (sampled_frames < kMaxSampleFrames &&
         std::chrono::steady_clock::now() < deadline) {
    struct st_frame* frame = st20p_rx_get_frame(rx);
    if (!frame) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    if (frame->status != ST_FRAME_STATUS_COMPLETE) {
      st20p_rx_put_frame(rx, frame);
      continue;
    }

    complete_frames++;
    if (complete_frames > kWarmupFrames) {
      sampled_frames++;
      struct st20_rx_tp_meta* tp = frame->tp[MTL_SESSION_PORT_P];
      if (tp && tp->pkts_cnt >= 2 && tp->pkts_cnt >= frame->pkts_total / 2) {
        double observed_span_ns = (double)tp->ipt_avg * (tp->pkts_cnt - 1);
        double expected_span_ns = trs_ns * (tp->pkts_cnt - 1);
        span_ratios.push_back(observed_span_ns / expected_span_ns);
      }
    }
    st20p_rx_put_frame(rx, frame);
  }
  return complete_frames;
}

} /* namespace */

/* SDBQ-4493. Skipped for now, still registered and selected: on mtl-runner-9 on
 * 2026-12-14 a run of these cases on the E830 PFs left the PTM cross timestamp of the
 * card 0.6 to 0.9 s off, until a power cycle. phc2sys then cannot sync the capture PHC,
 * and the pytest compliance cases of each later job on that host fail. */
static const char* const kPfPhcSkip =
    "SDBQ-4493: skipped for now: on mtl-runner-9 a run on the E830 PFs left the PTM "
    "cross timestamp of the card 0.6-0.9 s off until a power cycle, and later pytest "
    "jobs on that host failed phc2sys sync and EBU LIST compliance";

/* st20p_tx_epoch_onward_recovers_after_ptp_step_{pf_tsn,tsc}_pacing
 * Config:    RunEpochOnwardRecoveryCase(): para.pacing = TSN or TSC (TSN adds
 *            MTL_FLAG_PTP_ENABLE), EpochRecoveryPtpClockNow (CLOCK_MONOTONIC since
 *            its first call, plus kFutureOffsetNs = 3 s), dump_period_s = 2,
 *            DEV_AUTO_START_STOP off; TX TEST_PORT_1 -> RX TEST_PORT_2 1080p25, no
 *            strategy.
 * Plan:      run 6 s against the clock 3 s ahead, then step it back to real time.
 * Expect:    1. every TX stats query == 0
 *            2. stat_epoch_onward stops growing within four 1 s polls
 * Skip/Fail: _pf_tsn needs E830 PF ports (KahawaiTest --port_list=<PF0>,<PF1>);
 *            fails or hangs elsewhere.
 *
 * TSN pacing (launch-time offload) is only advertised by PF drivers; this
 * test requires the noctx port pair to be bound as PF, not VF. The "_pf_"
 * infix lets a plain gtest_filter wildcard select or exclude it.
 *
 * TSN launch-time-pacing offload has only been validated on Intel E830 (PCI
 * device 0x12d2); other NICs may not advertise it or may behave differently.
 * Run this only on E830 PF ports. */
MTL_MARK(NoCtxTest, st20p_tx_epoch_onward_recovers_after_ptp_step_pf_tsn_pacing,
         "mtl_init,st20p_tx,st20p_rx", "PTP_EPOCH_RECOVERY,TSN_PF_PACING",
         "stats,timing,pacing",
         "Steps a +3 s PTP clock back to 0 under PF TSN pacing and verifies "
         "stat_epoch_onward recovers and ST20p TX/RX frames keep advancing.");
MTL_NEEDS(NoCtxTest, st20p_tx_epoch_onward_recovers_after_ptp_step_pf_tsn_pacing,
          "pf_pair,launch_time");
TEST_F(NoCtxTest, st20p_tx_epoch_onward_recovers_after_ptp_step_pf_tsn_pacing) {
  GTEST_SKIP() << kPfPhcSkip;
  RunEpochOnwardRecoveryCase(this, ctx, ST21_TX_PACING_WAY_TSN);
}

/* Same repro with software TSC-based pacing (no NIC launch-time offload, so
 * this pacing way also runs on VF ports) -- confirms the epoch-onward gap
 * never recovers regardless of pacing way, i.e. this is not a TSN-only bug. */
MTL_MARK(NoCtxTest, st20p_tx_epoch_onward_recovers_after_ptp_step_tsc_pacing,
         "mtl_init,st20p_tx,st20p_rx", "PTP_EPOCH_RECOVERY,TSC_PACING",
         "stats,timing,pacing",
         "Steps a +3 s PTP clock back to 0 under TSC pacing and verifies "
         "stat_epoch_onward recovers and ST20p TX/RX frames keep advancing.");
TEST_F(NoCtxTest, st20p_tx_epoch_onward_recovers_after_ptp_step_tsc_pacing) {
  RunEpochOnwardRecoveryCase(this, ctx, ST21_TX_PACING_WAY_TSC);
}

/* st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing
 * Config:    para.pacing = TSN, MTL_FLAG_PTP_ENABLE | MTL_FLAG_ENABLE_HW_TIMESTAMP,
 *            PTP_SOURCE_TSC and DEV_AUTO_START_STOP off, the KahawaiTest ptp_get_time_fn;
 *            TX TEST_PORT_1 -> RX TEST_PORT_2 1080p25, RX TIMING_PARSER_META, no
 *            strategy. Only the TX thread runs; CollectPacingSpanRatios() reads RX.
 * Plan:      wait up to 10 s for a complete frame, skip 5, sample up to 20 in 6 s.
 * Expect:    1. st20p_tx_get_pacing_params() == 0, trs > 0
 *            2. >= kMinUsableFrames (15) frames with timing-parser coverage
 *            3. >= 80 % of span ratios (ipt_avg / trs) in [0.5, 1.5]
 *            4. median span ratio in [0.7, 1.3]
 * Skip/Fail: E830 PF ports (KahawaiTest --port_list=<PF0>,<PF1>); fails or hangs
 *            elsewhere.
 *
 * Smoke-test: does TSN launch-time pacing actually spread packets across the
 * frame interval on the wire, instead of merely completing session setup?
 * Uses E830 PF RX hardware timestamps (st20_rx_tp_meta::ipt_avg, populated by
 * ST20P_RX_FLAG_TIMING_PARSER_META with MTL_FLAG_ENABLE_HW_TIMESTAMP) so
 * scheduler/poll jitter on the RX side cannot manufacture apparent spread. */
MTL_MARK(NoCtxTest, st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing,
         "mtl_init,st20p_tx,st20p_rx", "TSN_PF_PACING,TIMING_PARSER",
         "api_contract,timing,pacing,compliance_oracle",
         "Measures PF TSN packet-train spread via HW RX timing parser and verifies >= "
         "80% span ratios in [0.5, 1.5] and median in [0.7, 1.3].");
MTL_NEEDS(NoCtxTest, st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing,
          "pf_pair,launch_time");
TEST_F(NoCtxTest, st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing) {
  GTEST_SKIP() << kPfPhcSkip;
  ctx->para.pacing = ST21_TX_PACING_WAY_TSN;
  ctx->para.flags |= MTL_FLAG_PTP_ENABLE | MTL_FLAG_ENABLE_HW_TIMESTAMP;
  ctx->para.flags &= ~(MTL_FLAG_PTP_SOURCE_TSC | MTL_FLAG_DEV_AUTO_START_STOP);
  ctx->handle = mtl_init(&ctx->para);
  ASSERT_TRUE(ctx->handle != nullptr);

  auto bundle = createSt20pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true, nullptr, [](St20pHandler* handler) {
        handler->sessionsOpsRx.flags |= ST20P_RX_FLAG_TIMING_PARSER_META;
      });
  ASSERT_NE(bundle.handler, nullptr);

  bundle.handler->startSessionTx();
  ASSERT_EQ(mtl_start(ctx->handle), 0);

  double tr_offset_ns = 0, trs_ns = 0;
  uint32_t vrx_pkts = 0;
  ASSERT_EQ(st20p_tx_get_pacing_params(bundle.handler->sessionsHandleTx, &tr_offset_ns,
                                       &trs_ns, &vrx_pkts),
            0);
  ASSERT_GT(trs_ns, 0.0);

  std::vector<double> span_ratios;
  int complete_frames = CollectPacingSpanRatios(bundle, trs_ns, span_ratios);
  const uint64_t rx_port_pkts = RxPortPackets(ctx->handle);

  bundle.handler->stopSession();

  constexpr int kMinUsableFrames = 15;
  ASSERT_GE((int)span_ratios.size(), kMinUsableFrames)
      << "only " << span_ratios.size() << " of " << complete_frames
      << " complete RX frames had adequate timing-parser packet coverage; the RX port "
      << "got " << rx_port_pkts << " packets (0: its link is down)";

  int in_range = 0;
  for (double ratio : span_ratios) {
    if (ratio >= 0.5 && ratio <= 1.5) in_range++;
  }
  EXPECT_GE(in_range, (int)(span_ratios.size() * 0.8))
      << "fewer than 80% of sampled frames show a packet-train span within "
         "[0.5, 1.5] of the TSN-paced expectation (trs_ns="
      << trs_ns << ")";

  std::vector<double> sorted_ratios(span_ratios);
  std::sort(sorted_ratios.begin(), sorted_ratios.end());
  size_t mid = sorted_ratios.size() / 2;
  double median = (sorted_ratios.size() % 2)
                      ? sorted_ratios[mid]
                      : (sorted_ratios[mid - 1] + sorted_ratios[mid]) / 2.0;
  EXPECT_GE(median, 0.7);
  EXPECT_LE(median, 1.3);
}

/* st40p_fmd_epoch_onward_after_ptp_step
 * Config:    EpochRecoveryPtpClockNow with kFutureOffsetNs = 3 s, DEV_AUTO_START_STOP
 *            off; TX TEST_PORT_1 -> RX TEST_PORT_2 st40p fast metadata at 59.94p
 *            (ST40 paces with the TSC), St40pRxGapRecorder.
 * Plan:      run 6 s against the clock 3 s ahead, then step it back to real time.
 * Expect:    1. stat_epoch_onward grows, then holds within four 1 s polls
 *            2. in the 1 s after that: RX frames, each 0/+1 ms after its RTP instant
 *            3. no RX gap above ST40_TEST_FMD_MAX_GAP_NS
 *            4. RX frames == run time * 59.94 +-10 %
 * Skip/Fail: none.
 */
MTL_MARK(NoCtxTest, st40p_fmd_epoch_onward_after_ptp_step, "mtl_init,st40p_tx,st40p_rx",
         "PTP_EPOCH_RECOVERY,ST40_FMD", "stats,timing,pacing",
         "Steps a +3 s PTP clock back to 0 under ST40p fast metadata and verifies "
         "stat_epoch_onward recovers, the frames take the new epochs, and no RX gap "
         "exceeds 500 ms.");
MTL_NEEDS(NoCtxTest, st40p_fmd_epoch_onward_after_ptp_step, "isolated_cpus");
TEST_F(NoCtxTest, st40p_fmd_epoch_onward_after_ptp_step) {
  constexpr int64_t kFutureOffsetNs = 3 * (int64_t)NS_PER_S;
  g_epoch_recovery_start_ns.store(0, std::memory_order_release);
  g_epoch_recovery_future_offset_ns.store(kFutureOffsetNs, std::memory_order_release);
  initDefaultContext(EpochRecoveryPtpClockNow);
  if (HasFatalFailure()) return;

  auto bundle = createSt40pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [](St40pHandler* handler) { return new St40pRxGapRecorder(handler); },
      [](St40pHandler* handler) {
        handler->sessionsOpsTx.fps = ST_FPS_P59_94;
        handler->enableFastMetadata();
      });
  auto* handler = bundle.handler;
  auto* recorder = static_cast<St40pRxGapRecorder*>(bundle.strategy);

  handler->startSession();
  const auto start = std::chrono::steady_clock::now();
  ASSERT_EQ(mtl_start(ctx->handle), 0);
  std::this_thread::sleep_for(std::chrono::seconds(6));

  const OnwardRecovery r = StepClockBackAndPollOnward([&]() {
    struct st40_tx_user_stats stats = {};
    EXPECT_EQ(st40p_tx_get_session_stats(handler->sessionsHandleTx, &stats), 0);
    return stats.common.stat_epoch_onward;
  });
  const uint32_t off_epoch_after_recovery = recorder->offEpochFrames;
  const uint32_t rx_after_recovery = handler->rxFrames();
  std::this_thread::sleep_for(std::chrono::seconds(1));
  const double expect_frames =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() *
      st_frame_rate(ST_FPS_P59_94);
  handler->stopSession();

  EXPECT_GT(r.last, r.before) << "the PTP step did not trigger stat_epoch_onward";
  EXPECT_TRUE(r.recovered) << "stat_epoch_onward kept growing, cumulative " << r.last;
  EXPECT_GT(handler->rxFrames(), rx_after_recovery)
      << "no RX frame after recovery; the RX port got " << RxPortPackets(ctx->handle)
      << " packets (0: its link is down)";
  EXPECT_EQ(recorder->offEpochFrames, off_epoch_after_recovery)
      << "frames after recovery are not on their epoch";
  EXPECT_LE(recorder->maxGapNs, ST40_TEST_FMD_MAX_GAP_NS);
  EXPECT_NEAR(static_cast<double>(handler->rxFrames()), expect_frames,
              expect_frames * 0.1)
      << "the RX frame rate changed across the step";
}
