/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "session/st_video_transmitter_harness.h"
#include "session/stderr_capture.h"

/* The RL queue end: a lower bound of when the NIC ends what a port queued, held from a
 * refused burst of video pkts. A NIC that drains the queue slower than the stream leaves
 * the frame before still queued when the next warm-up window opens; the pre-arm starts
 * its pads at that end, and the in-frame pads are left out while the queue is behind its
 * targets. */
namespace {

constexpr int kPortP = 0;
constexpr int kPortR = 1;
/* a NORMAL pad, a pkt of its size and a trs all take its bytes in ns */
constexpr uint64_t kPad = 1262;
constexpr uint16_t kRsThresh = 32;
constexpr uint64_t kCreditNs = 2 * kPad;
constexpr uint64_t kNow = 20000;
/* the warm-up window from now to packet 0's target holds 40 pads */
constexpr uint32_t kWarmPads = 40;
constexpr uint64_t kWindowNs = kWarmPads * kPad;
constexpr uint32_t kIdlePads = kWarmPads + 2;

/* both legs with a plan, on a deep queue whose PMD frees in rs batches */
ut_trs_ctx* DeepPort(uint16_t rs_thresh = kRsThresh) {
  ut_trs_ctx* ctx = ut_trs_create();
  if (!ctx) return nullptr;
  ut_trs_set_trs(ctx, kPad);
  for (int port : {kPortP, kPortR}) {
    ut_trs_set_drain(ctx, port, kPad);
    ut_trs_set_credit(ctx, port, kCreditNs);
  }
  ut_trs_set_warm_pkts_cap(ctx, kWarmPads);
  ut_trs_set_pmd_done_batches(ctx, rs_thresh, 0, 0);
  return ctx;
}

/* A ring that ends pads pad times after it refuses a burst: 3 rs batches, and pkts of 2
 * descriptors for the pads, a pad of pre-arm cuts and the bucket the shaper may send at
 * once. */
void SetRing(ut_trs_ctx* ctx, uint16_t pads) {
  ut_trs_set_nb_tx_desc(
      ctx, (uint16_t)(uint64_t{3} * kRsThresh + 2 * (pads + 1 + kCreditNs / kPad)));
}

/* every clock read at tsc, until the script runs out */
void At(ut_trs_ctx* ctx, uint64_t tsc) {
  const std::vector<uint64_t> script(64, tsc);
  ut_trs_set_mock_tsc_script(ctx, script.data(), (int)script.size());
}

/* n mid-frame pkts of len bytes the NIC takes at tsc */
void Queue(ut_trs_ctx* ctx, uint16_t n, uint64_t tsc = kNow, uint16_t len = kPad,
           int port = kPortP) {
  At(ctx, tsc);
  ASSERT_EQ(n, ut_trs_rl_burst(ctx, port, 1, n, len, 0));
}

/* a burst of 2 video pkts at tsc whose second the full ring refuses */
void Refuse(ut_trs_ctx* ctx, uint64_t tsc = kNow, int port = kPortP) {
  At(ctx, tsc);
  ut_trs_set_burst_accept_limit(ctx, 1);
  ASSERT_EQ(1u, ut_trs_rl_burst(ctx, port, 1, 2, kPad, 0));
  ut_trs_set_burst_accept_limit(ctx, 0);
}

/* the pads of a pre-arm at now for packet 0 a window later; *armed false: held */
uint32_t PreArmPads(ut_trs_ctx* ctx, bool* armed = nullptr, uint64_t now = kNow,
                    int port = kPortP) {
  ut_trs_clear_train(ctx);
  ut_trs_set_target_tsc_port(ctx, port, now + kWindowNs);
  At(ctx, now);
  const uint32_t before = ut_trs_pad_send_count(ctx);
  const bool ret = ut_trs_pre_arm_port(ctx, port);
  if (armed) *armed = ret;
  return ut_trs_pad_send_count(ctx) - before;
}

class St20TxRlDrainModel : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, ut_trs_init());
  }
  void TearDown() override {
    for (ut_trs_ctx* ctx : ctxs_) ut_trs_destroy(ctx);
  }
  ut_trs_ctx* Port(uint16_t ring_pads = 4, uint16_t rs_thresh = kRsThresh) {
    ut_trs_ctx* ctx = DeepPort(rs_thresh);
    if (!ctx) return nullptr;
    if (ring_pads) SetRing(ctx, ring_pads);
    ctxs_.push_back(ctx);
    return ctx;
  }
  std::vector<ut_trs_ctx*> ctxs_;
};

/* the ring ends 4 pads after the return: 36 pads fit between that end and the target */
TEST_F(St20TxRlDrainModel, ARefusedVideoBurstHoldsTheQueueEnd) {
  ut_trs_ctx* ctx = Port();
  ASSERT_NE(nullptr, ctx);
  Refuse(ctx);
  EXPECT_EQ(36u, PreArmPads(ctx));
  EXPECT_EQ(1u, ut_trs_get_rl_stat(ctx).pre_arm_behind);
}

TEST_F(St20TxRlDrainModel, AFrameBehindCountsOnceWhateverItsPreArms) {
  ut_trs_ctx* ctx = Port();
  ASSERT_NE(nullptr, ctx);
  Refuse(ctx);
  PreArmPads(ctx);
  PreArmPads(ctx);
  EXPECT_EQ(1u, ut_trs_get_rl_stat(ctx).pre_arm_behind);
}

TEST_F(St20TxRlDrainModel, PktsTheNicTakesExtendAHeldEnd) {
  ut_trs_ctx* ctx = Port();
  ASSERT_NE(nullptr, ctx);
  Refuse(ctx);
  Queue(ctx, 3);
  EXPECT_EQ(33u, PreArmPads(ctx));
}

/* the shaper drains a pkt by its bytes: 3 NORMAL pkts and a frame tail of a quarter pad
 * add 3.25 pads */
TEST_F(St20TxRlDrainModel, APktTakesTheShaperTimeOfItsBytes) {
  ut_trs_ctx* ctx = Port();
  ASSERT_NE(nullptr, ctx);
  Refuse(ctx);
  Queue(ctx, 3);
  Queue(ctx, 1, kNow, kPad / 4);
  EXPECT_EQ(33u, PreArmPads(ctx));
}

/* A ring of 7 pkts, a third of the frame's pkts line tails of an eighth pad: at most 4 of
 * the 7 are tails, so the ring ends 4 tails' bytes, 628 ns, after the return. */
TEST_F(St20TxRlDrainModel, AFullRingCountsItsSmallPktsAtMost) {
  ut_trs_ctx* ctx = Port();
  ASSERT_NE(nullptr, ctx);
  ut_trs_set_line_tails(ctx, 200, 100, kPad / 8);
  Refuse(ctx);
  EXPECT_EQ(40u, PreArmPads(ctx));
}

/* the refused call stalls 2 pads before its doorbell: its ring ends from the return */
TEST_F(St20TxRlDrainModel, AFullRingEndsAFullRingAfterTheCallReturns) {
  ut_trs_ctx* ctx = Port();
  ASSERT_NE(nullptr, ctx);
  ut_trs_set_burst_stall(ctx, ut_trs_burst_call_count(ctx) + 1, 2 * kPad, false);
  Refuse(ctx, kNow - 2 * kPad);
  EXPECT_EQ(36u, PreArmPads(ctx));
}

/* The call stalls after its ring check, past the margin of 2 rs batches less 4 pkts: the
 * ring ends from the transmitter call's start, not from the return. Within the margin
 * it ends from the return. */
TEST_F(St20TxRlDrainModel, AStallPastTheMarginInARefusedCallCountsFromTheVisit) {
  constexpr uint64_t kMarginNs = (kRsThresh - 4) * kPad;
  ut_trs_ctx* within = Port();
  ut_trs_ctx* past = Port();
  ASSERT_TRUE(within && past);
  ut_trs_set_burst_stall(within, ut_trs_burst_call_count(within) + 1, kMarginNs, true);
  Refuse(within);
  EXPECT_EQ(36u, PreArmPads(within, nullptr, kNow + kMarginNs));
  ut_trs_set_burst_stall(past, ut_trs_burst_call_count(past) + 1, kMarginNs + 1, true);
  Refuse(past);
  EXPECT_EQ(kIdlePads, PreArmPads(past, nullptr, kNow + kMarginNs + 1));
}

/* A dense transmitter call: the visits of other sessions take 30 pads, past the margin,
 * between its visit read and this port's bursts. A refused burst a pad after the port's
 * own last return counts from its return; one that is the port's first in the call
 * counts from the call's start. */
TEST_F(St20TxRlDrainModel, ARefusalInADenseCallCountsFromThePortsLastReturn) {
  constexpr uint64_t kRefusal = kNow + 40 * kPad;
  constexpr uint64_t kCallStart = kRefusal - 30 * kPad;
  ut_trs_ctx* served = Port();
  ut_trs_ctx* first = Port();
  ASSERT_TRUE(served && first);
  for (ut_trs_ctx* ctx : {served, first}) {
    At(ctx, kCallStart);
    ut_trs_start_call(ctx);
  }
  At(served, kRefusal - kPad);
  ASSERT_EQ(4u, ut_trs_rl_burst_in_call(served, kPortP, 1, 4, kPad, 0));
  for (ut_trs_ctx* ctx : {served, first}) {
    At(ctx, kRefusal);
    ut_trs_set_burst_accept_limit(ctx, 1);
    ASSERT_EQ(1u, ut_trs_rl_burst_in_call(ctx, kPortP, 5, 2, kPad, 0));
    ut_trs_set_burst_accept_limit(ctx, 0);
  }
  EXPECT_EQ(36u, PreArmPads(served, nullptr, kRefusal));
  EXPECT_EQ(kIdlePads, PreArmPads(first, nullptr, kRefusal));
}

/* A late entry, 20 pads before the target when the transmitter call began, behind a held
 * end 2 pads past the target: no pad is queued, and packet 0 is held to its target. A
 * pad past absorb_ns, as at 1080p, and one within it, as at 2160p, take that same path.
 */
TEST_F(St20TxRlDrainModel, ALateEntryBehindAnEndPastTheTargetQueuesNoPad) {
  constexpr uint64_t kTargetTsc = kNow + 20 * kPad;
  for (long double absorb_ns : {0.0L, 2.0L * kPad}) {
    ut_trs_ctx* ctx = Port(22);
    ASSERT_NE(nullptr, ctx);
    ut_trs_set_absorb(ctx, kPortP, absorb_ns);
    Refuse(ctx);
    ut_trs_clear_train(ctx);
    ut_trs_set_target_tsc(ctx, kTargetTsc);
    At(ctx, kNow);
    const uint32_t before = ut_trs_pad_send_count(ctx);
    EXPECT_FALSE(ut_trs_pre_arm(ctx)) << "absorb_ns " << absorb_ns;
    EXPECT_EQ(before, ut_trs_pad_send_count(ctx)) << "absorb_ns " << absorb_ns;
    EXPECT_FALSE(ut_trs_rl_tail(ctx)) << "absorb_ns " << absorb_ns;
  }
}

/* an RTP-level session may send pkts smaller than the size it gives: it holds no end */
TEST_F(St20TxRlDrainModel, AnRtpLevelSessionHoldsNoEnd) {
  ut_trs_ctx* frames = Port();
  ut_trs_ctx* rtp = Port();
  ASSERT_TRUE(frames && rtp);
  ut_trs_set_rtp_level(rtp);
  Refuse(frames);
  Refuse(rtp);
  EXPECT_EQ(36u, PreArmPads(frames));
  EXPECT_EQ(kIdlePads, PreArmPads(rtp));
}

/* a full deep ring ends past the target: no pad fits ahead of packet 0, which is held */
TEST_F(St20TxRlDrainModel, AFullRingTakesNoPadsAheadOfPacket0) {
  ut_trs_ctx* ctx = Port(0);
  ASSERT_NE(nullptr, ctx);
  Refuse(ctx);
  bool armed = true;
  EXPECT_EQ(0u, PreArmPads(ctx, &armed));
  EXPECT_FALSE(armed);
}

/* 20 pads fit behind the ring, fewer than the trim pads: packet 0 is held */
TEST_F(St20TxRlDrainModel, TooFewPadsBehindTheQueueHoldPacket0) {
  ut_trs_ctx* ctx = Port(20);
  ASSERT_NE(nullptr, ctx);
  Refuse(ctx);
  bool armed = true;
  EXPECT_EQ(0u, PreArmPads(ctx, &armed));
  EXPECT_FALSE(armed);
}

/* Pkts the NIC took on a queue no refusal anchors hold no end: a stall between their
 * doorbell and the return would lift it past the NIC's. */
TEST_F(St20TxRlDrainModel, PktsTheNicTookAloneHoldNoEnd) {
  ut_trs_ctx* held = Port();
  ut_trs_ctx* taken = Port();
  ASSERT_TRUE(held && taken);
  Refuse(held);
  Queue(taken, 4);
  EXPECT_EQ(36u, PreArmPads(held));
  EXPECT_EQ(kIdlePads, PreArmPads(taken));
}

/* A pkt the NIC takes when the held end is not past its return drops the end: a pkt
 * behind a dry shaper starts at a doorbell only the return bounds. */
TEST_F(St20TxRlDrainModel, AnEndNotPastTheReturnIsDropped) {
  ut_trs_ctx* held = Port();
  ut_trs_ctx* dropped = Port();
  ASSERT_TRUE(held && dropped);
  Refuse(held);
  Queue(held, 1);
  EXPECT_EQ(35u, PreArmPads(held));
  Refuse(dropped);
  Queue(dropped, 1, kNow + 4 * kPad);
  EXPECT_EQ(kIdlePads, PreArmPads(dropped, nullptr, kNow + 4 * kPad));
}

/* A pad burst the NIC refused leaves the end alone: the pads retry, or start the pre-arm
 * over, by their own ends. A full-ring end from them would turn a pre-arm started over
 * into a packet 0 sent at once, early on an idle shaper, where St20TxRlVrxFaults F6 and
 * F7 refuse pads at 2160p59. The pad port took a burst first, so its queue end is set up
 * and only the refused burst being pads keeps it. */
TEST_F(St20TxRlDrainModel, RefusedPadsLeaveTheQueueEnd) {
  ut_trs_ctx* video = Port();
  ut_trs_ctx* pads = Port();
  ASSERT_TRUE(video && pads);
  Refuse(video);
  Queue(pads, 1);
  At(pads, kNow);
  ut_trs_set_burst_refuse(pads, ut_trs_burst_call_count(pads) + 1, 1);
  ASSERT_EQ(0u, ut_trs_call_burst_pad(pads));
  ut_trs_set_pad_inflight_num(pads, 0);
  EXPECT_EQ(36u, PreArmPads(video));
  EXPECT_EQ(kIdlePads, PreArmPads(pads));
}

/* a shallow queue's PMD frees as it sends, which leaves a full ring's time unknown */
TEST_F(St20TxRlDrainModel, OnlyADeepQueueHoldsAnEnd) {
  ut_trs_ctx* deep = Port();
  ut_trs_ctx* shallow = Port(4, 0);
  ASSERT_TRUE(deep && shallow);
  Refuse(deep);
  Refuse(shallow);
  EXPECT_EQ(36u, PreArmPads(deep));
  EXPECT_EQ(kIdlePads, PreArmPads(shallow));
}

/* 2022-7: leg R's ring is full, leg P's queue idle; each pre-arm sees its own leg */
TEST_F(St20TxRlDrainModel, TheLegsHoldTheirOwnQueueEnds) {
  ut_trs_ctx* ctx = Port();
  ASSERT_NE(nullptr, ctx);
  ut_trs_set_num_port(ctx, 2);
  Refuse(ctx, kNow, kPortR);
  Queue(ctx, 4, kNow, kPad, kPortP);
  EXPECT_EQ(36u, PreArmPads(ctx, nullptr, kNow, kPortR));
  EXPECT_EQ(kIdlePads, PreArmPads(ctx, nullptr, kNow, kPortP));
}

/* A pad due behind every bulk. The ring that refused pkt 1 ends 4 pads after its return,
 * and pkts 4 to 7 add 4: with packet 0's target a pad before that return, the end is a
 * trs past pkt 8's target, so the pad behind pkts 4 to 7 goes. A ns more and it is left
 * out. */
TEST_F(St20TxRlDrainModel, InFramePadIsLeftOutOnlyPastATrsOfSlack) {
  constexpr uint64_t kReturn = 50000;
  for (uint64_t late : {0, 1}) {
    ut_trs_ctx* ctx = Port();
    ASSERT_NE(nullptr, ctx);
    ut_trs_set_pad_interval(ctx, 4.0f);
    At(ctx, kReturn);
    ut_trs_set_burst_accept_limit(ctx, 1);
    ASSERT_EQ(1u, ut_trs_rl_burst(ctx, kPortP, 0, 2, kPad, kReturn - kPad - late));
    ut_trs_set_burst_accept_limit(ctx, 0);
    EXPECT_EQ(late ? 0u : 1u, ut_trs_rl_bulk(ctx, 4, 4))
        << "packet 0 " << late << " ns earlier";
    EXPECT_EQ(late, ut_trs_get_rl_stat(ctx).pads_left_out);
  }
}

/* The RL bulk of 16 of the Sapphire Rapids tuning: a bulk the full ring refuses after
 * any of its pkts holds the end a refused burst of 2 does. Each pkt has fewer descriptors
 * than an rs batch, and the PMD frees a batch for each pkt that does not fit, so it found
 * the oldest batch not done whatever the burst's own descriptors. */
TEST_F(St20TxRlDrainModel, ARefusedBulkOf16HoldsTheQueueEnd) {
  for (uint16_t accept : {0, 1, 8, 15}) {
    ut_trs_ctx* ctx = Port();
    ASSERT_NE(nullptr, ctx);
    ut_trs_set_bulk(ctx, 16);
    /* the port's first NIC call sets its ring up */
    Queue(ctx, 1);
    At(ctx, kNow);
    if (accept)
      ut_trs_set_burst_accept_limit(ctx, accept);
    else
      ut_trs_set_burst_refuse(ctx, ut_trs_burst_call_count(ctx) + 1, 1);
    ASSERT_EQ(UINT32_MAX, ut_trs_rl_bulk(ctx, 16, 16)) << "accept " << accept;
    ut_trs_set_burst_accept_limit(ctx, 0);
    EXPECT_EQ(36u, PreArmPads(ctx)) << "accept " << accept;
  }
}

/* Behind a held end from a refusal at kReturn, a bulk of 16 from pkt 16 sends and leaves
 * out the pads its 4 bulk-4 slices do, wherever packet 0's target puts the edge. Each NIC
 * call takes call_ns: an end the clock passes is dropped mid-bulk, as at bulk 4. */
struct LeftOut {
  uint64_t left_out = 0, kept = 0,
           both = 0; /* both: a bulk with pads kept and left out */
};

LeftOut ExpectBulk16LeavesOutAsBulk4(float pad_interval, uint16_t ring_pads,
                                     uint64_t call_ns) {
  constexpr uint64_t kReturn = 100000;
  const uint64_t cost_d[1] = {call_ns}, cost_g[1] = {0};
  LeftOut r;
  for (uint64_t pkt0 = kReturn - 40 * kPad; pkt0 <= kReturn; pkt0 += kPad / 4) {
    uint32_t pads[2] = {0, 0};
    uint64_t out[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
      ut_trs_ctx* ctx = DeepPort();
      EXPECT_NE(nullptr, ctx);
      if (!ctx) return r;
      SetRing(ctx, ring_pads);
      ut_trs_set_pad_interval(ctx, pad_interval);
      if (i) ut_trs_set_bulk(ctx, 16);
      At(ctx, kReturn);
      ut_trs_set_burst_accept_limit(ctx, 1);
      EXPECT_EQ(1u, ut_trs_rl_burst(ctx, kPortP, 0, 2, kPad, pkt0));
      ut_trs_set_burst_accept_limit(ctx, 0);
      if (call_ns) ut_trs_set_burst_cost(ctx, cost_d, cost_g, 1);
      if (i) {
        pads[i] = ut_trs_rl_bulk(ctx, 16, 16);
      } else {
        for (uint32_t q = 16; q < 32; q += 4) pads[i] += ut_trs_rl_bulk(ctx, q, 4);
      }
      out[i] = ut_trs_get_rl_stat(ctx).pads_left_out;
      ut_trs_destroy(ctx);
    }
    EXPECT_EQ(pads[0], pads[1]) << "pi " << pad_interval << " packet 0 at " << pkt0;
    EXPECT_EQ(out[0], out[1]) << "pi " << pad_interval << " packet 0 at " << pkt0;
    r.left_out += out[0];
    r.kept += pads[0];
    r.both += out[0] && pads[0];
  }
  return r;
}

TEST_F(St20TxRlDrainModel, ABulkOf16LeavesOutThePadsBulk4LeavesOut) {
  for (float pad_interval : {4.0f, 8.0f}) {
    const LeftOut r = ExpectBulk16LeavesOutAsBulk4(pad_interval, 4, 0);
    /* the sweep crosses the edge: some pads go, some are left out */
    EXPECT_GT(r.left_out, 0u) << "pi " << pad_interval;
    EXPECT_GT(r.kept, 0u) << "pi " << pad_interval;
  }
}

/* A pad behind every slice, so both bulks make the same NIC calls, each 6 pads long, on
 * a ring 12 pads long: the clock passes the held end at the second burst, which drops
 * it, and the pads after go. */
TEST_F(St20TxRlDrainModel, ABulkOf16DropsAPassedEndWhereBulk4Does) {
  const LeftOut r = ExpectBulk16LeavesOutAsBulk4(4.0f, 12, 6 * kPad);
  EXPECT_GT(r.both, 0u);
}

/* the queue a recovery replaces held the pkts: the new one is empty */
TEST_F(St20TxRlDrainModel, AQueueRecoveryDropsTheQueueEnd) {
  ut_trs_ctx* kept = Port();
  ut_trs_ctx* recovered = Port();
  ASSERT_TRUE(kept && recovered);
  Refuse(kept);
  Refuse(recovered);
  ut_trs_call_recovery_cleanup(recovered);
  EXPECT_EQ(36u, PreArmPads(kept));
  EXPECT_EQ(kIdlePads, PreArmPads(recovered));
}

/* The link went down and up after the ring filled: the NIC ring held its pkts through
 * the down, and the drop after the up waits out a full ring itself. */
TEST_F(St20TxRlDrainModel, ALinkChangeDropsTheQueueEnd) {
  ut_trs_ctx* kept = Port();
  ut_trs_ctx* relinked = Port();
  ASSERT_TRUE(kept && relinked);
  Refuse(kept);
  Refuse(relinked);
  ut_session::capture_stderr([&] {
    ut_trs_set_link_down(relinked, true);
    ut_trs_call_burst_pad(relinked);
    ut_trs_set_link_down(relinked, false);
    /* a packet 0 past the drain of a full ring after the up resumes the port */
    ut_trs_call_burst_pkt0(relinked, kNow + uint64_t{100} * 1000 * 1000);
  });
  ASSERT_EQ(1, ut_trs_link_down_drops(relinked));
  EXPECT_EQ(36u, PreArmPads(kept));
  EXPECT_EQ(kIdlePads, PreArmPads(relinked));
}

/* Stream mode, 1080p59.94 on a deep ring of 2048 descriptors, 2 a pkt, and a shaper with
 * a bucket of 8 pkts, in bulks of 4, or of 16 as with the Sapphire Rapids tuning. */
class St20TxRlDrainStream : public ::testing::TestWithParam<unsigned int> {
 protected:
  static constexpr long double kTrsNs = 16683333.0L * 1080 / 1125 / 4320;
  static constexpr uint32_t kFramePkts = 4320;
  static constexpr uint64_t kFrameNs = 16683333;
  static constexpr uint64_t kCallNs = 1000;
  static constexpr long double kBucketNs = 8 * kTrsNs;
  static constexpr uint32_t kWarmPkts = 128;
  /* the most packet 0 of a frame on schedule is late here */
  static constexpr long double kOnTimeNs = 2 * kTrsNs;

  void SetUp() override {
    ASSERT_EQ(0, ut_trs_init());
    ctx_ = ut_trs_create();
    ASSERT_NE(nullptr, ctx_);
    ASSERT_EQ(0, ut_trs_setup_stream(ctx_, kTrsNs, 2048, 2));
    ut_trs_set_bulk(ctx_, GetParam());
    ut_trs_set_pmd_done_batches(ctx_, kRsThresh, 0, 0);
    ut_trs_set_warm_pkts_cap(ctx_, kWarmPkts);
    ut_trs_set_drain(ctx_, kPortP, kTrsNs);
    ut_trs_set_credit(ctx_, kPortP, kBucketNs);
    ut_trs_set_absorb(ctx_, kPortP, 2000);
    ut_trs_set_stream_shaper(ctx_, kBucketNs);
  }
  void TearDown() override {
    ut_trs_destroy(ctx_);
  }
  /* until ns past the first packet 0 */
  void RunTo(uint64_t ns) {
    const uint64_t now = ut_trs_last_tsc(ctx_);
    ut_trs_stream_frames(ctx_, kFrameNs + ns - now, kCallNs, kFramePkts, kFrameNs,
                         kFrameNs);
  }
  /* how late frame k's packet 0 started on the shaper */
  long double Pkt0LateNs(uint64_t k) {
    RunTo(k * kFrameNs + 100000);
    return ut_trs_stream_pkt0_late_ns(ctx_);
  }
  ut_trs_ctx* ctx_ = nullptr;
};

/* The wire stops 600 us mid-frame 1, so frame 2's warm-up window opens with frame 1
 * still queued. Frame 2 starts behind the queue's end, short of it by at most a full
 * ring's shortfall: the 3 rs batches, 4 pkts, a pad of pre-arm cuts and the bucket. Its
 * pkts end as late, so frame 3 starts at most that less the pause from its last pkt to
 * frame 3's window late, plus the bucket that pause may not refill. Frame 4 is on
 * schedule again, and no pkt is early. */
TEST_P(St20TxRlDrainStream, AWireStallDoesNotCarryOverToTheFramesAfter) {
  ASSERT_LE(Pkt0LateNs(0), kOnTimeNs);
  RunTo(kFrameNs + kFrameNs / 2);
  ut_trs_stall_stream_wire(ctx_, 600000);
  const long double frame2 = Pkt0LateNs(2), frame3 = Pkt0LateNs(3),
                    frame4 = Pkt0LateNs(4);
  EXPECT_GE(frame2, 0);
  EXPECT_LE(frame2, (3 * kRsThresh / 2 + 4 + 1) * kTrsNs + kBucketNs);
  const long double pause = kFrameNs - (kFramePkts + kWarmPkts) * kTrsNs;
  EXPECT_GE(frame3, 0);
  EXPECT_LE(frame3, std::max(0.0L, frame2 - pause) + kBucketNs + kOnTimeNs);
  EXPECT_GE(frame4, 0);
  EXPECT_LE(frame4, kOnTimeNs);
  EXPECT_GE(ut_trs_stream_min_late_ns(ctx_), 0);
}

/* A bucket of 40 pkts, which refills in the pause between frames, on rs batches of 16,
 * whose margin is smaller. The wire pauses 600 us, as for a PFC pause, while frame 1's
 * last bulk waits for room in the ring, so the ring's last refusals of the frame fall in
 * the pause: the bucket the shaper refills meanwhile goes at once as the wire resumes,
 * and the queue ends that much earlier. No pkt may then be early, packet 0 of frame 2
 * behind the queue neither. */
TEST_P(St20TxRlDrainStream, AWirePauseBehindABigBucketLeavesNoPktEarly) {
  constexpr long double kBigBucketNs = 40 * kTrsNs;
  constexpr uint32_t kRingPkts = 1024; /* 2048 descriptors, 2 a pkt */
  ut_trs_set_pmd_done_batches(ctx_, 16, 0, 0);
  ut_trs_set_credit(ctx_, kPortP, kBigBucketNs);
  ut_trs_set_stream_shaper(ctx_, kBigBucketNs);
  RunTo(kFrameNs + (uint64_t)((kFramePkts - kRingPkts - 6) * kTrsNs));
  ASSERT_GE(ut_trs_stream_min_late_ns(ctx_), 0);
  ut_trs_pause_stream_wire(ctx_, 600000);
  for (uint64_t k = 2; k < 5; k++) EXPECT_GE(Pkt0LateNs(k), 0) << "frame " << k;
  EXPECT_GE(ut_trs_stream_min_late_ns(ctx_), 0);
}

/* A shaper faster than the stream, a pad every 64 pkts making up for it, and a bucket of
 * a pkt. The CPU is away across frame 1's warm-up window and target, so its packet 0 is
 * held and sent from an idle queue, by a call that stalls 10 us after its doorbell: no
 * pkt is early, nor packet 0 of the next frame. */
TEST_P(St20TxRlDrainStream, AStallAfterAHeldPacket0DoorbellLeavesNoPktEarly) {
  constexpr float kPadInterval = 64;
  constexpr long double kPktNs = kTrsNs * kPadInterval / (kPadInterval + 1);
  constexpr uint64_t kWindowNs = (uint64_t)(kWarmPkts * kTrsNs);
  ut_trs_set_pad_interval(ctx_, kPadInterval);
  ut_trs_set_drain(ctx_, kPortP, kPktNs);
  ut_trs_set_credit(ctx_, kPortP, kPktNs);
  ut_trs_set_stream_shaper(ctx_, kPktNs);
  ut_trs_set_stream_nic_pkt_ns(ctx_, kPktNs);
  RunTo(kFrameNs - kWindowNs - 20000);
  ASSERT_GE(ut_trs_stream_min_late_ns(ctx_), 0);
  ut_trs_stall_stream(ctx_, kWindowNs + 21000);
  ut_trs_set_stream_pkt0_stall(ctx_, 10000);
  EXPECT_GE(Pkt0LateNs(1), 0);
  EXPECT_GE(Pkt0LateNs(2), 0);
  EXPECT_GE(ut_trs_stream_min_late_ns(ctx_), 0);
}

/* A pad every 64 pkts on a shaper and NIC a pkt in 65 faster than the stream, with a
 * bucket of 8 pkts. The wire stops 2 ms mid-frame 1, so frames 2 on start behind the
 * queue's end. Leaving out the in-frame pads due while the queue is behind (chapter 20)
 * sends those frames at the shaper's rate, so packet 0 is on schedule again by frame 5;
 * with every pad kept it takes a frame more at least. No pkt is early, and the ST 2110-21
 * bucket peaks at the shaper's bucket, which the wire sends at once as it resumes, pads
 * left out or not. */
TEST_P(St20TxRlDrainStream, AWireStallLeavesInFramePadsOutUntilOnSchedule) {
  constexpr float kPadInterval = 64;
  constexpr long double kPktNs = kTrsNs * kPadInterval / (kPadInterval + 1);
  constexpr uint32_t kBucketPkts = 8;
  ut_trs_set_pad_interval(ctx_, kPadInterval);
  ut_trs_set_drain(ctx_, kPortP, kPktNs);
  ut_trs_set_credit(ctx_, kPortP, kBucketPkts * kPktNs);
  ut_trs_set_stream_shaper(ctx_, kBucketPkts * kPktNs);
  ut_trs_set_stream_nic_pkt_ns(ctx_, kPktNs);
  ut_trs_set_stream_cinst(ctx_, (long double)kFrameNs / kFramePkts / 1.1L);
  ASSERT_LE(Pkt0LateNs(0), kOnTimeNs);
  RunTo(kFrameNs + kFrameNs / 2);
  ut_trs_stall_stream_wire(ctx_, 2000000);
  for (uint64_t k = 2; k < 8; k++) {
    const long double late = Pkt0LateNs(k);
    EXPECT_GE(late, 0) << "frame " << k;
    if (k >= 5) {
      EXPECT_LE(late, kOnTimeNs) << "frame " << k;
    }
  }
  EXPECT_GT(ut_trs_get_rl_stat(ctx_).pads_left_out, 0u);
  EXPECT_GE(ut_trs_stream_min_late_ns(ctx_), 0);
  EXPECT_LE(ut_trs_stream_cinst_max(ctx_), kBucketPkts);
}

INSTANTIATE_TEST_SUITE_P(Bulks, St20TxRlDrainStream, ::testing::Values(4u, 16u),
                         [](const ::testing::TestParamInfo<unsigned int>& info) {
                           return "Bulk" + std::to_string(info.param);
                         });

}  // namespace
