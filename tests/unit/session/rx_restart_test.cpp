/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * An audio or ANC receiver goes on when its sender starts again with older RTP
 * timestamps or packet numbers, and does not go back for packets that are only late.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*RxRestartTest.*'
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <ostream>
#include <random>
#include <string>
#include <vector>

#include "common/ut_common.h"
#include "session/st30_harness.h"
#include "session/st40_harness.h"

namespace {

constexpr auto P = MTL_SESSION_PORT_P;
constexpr auto R = MTL_SESSION_PORT_R;
constexpr uint64_t kMs = 1000000;

struct Media {
  const char* name;
  bool audio;
  uint32_t clock;     /* RTP ticks of a second */
  uint32_t pkt_ticks; /* RTP ticks of a packet */

  double pkt_ms() const {
    return 1000.0 * pkt_ticks / clock;
  }
};

void PrintTo(const Media& m, std::ostream* os) {
  *os << m.name;
}

/* one packet of a stream, with the time it arrives */
struct Pkt {
  double ms;
  enum mtl_session_port port;
  uint16_t seq;
  uint32_t ts;
};

class RxRestartTest : public ::testing::TestWithParam<Media> {
 protected:
  ut30_test_ctx* audio_ = nullptr;
  ut_test_ctx* anc_ = nullptr;
  std::vector<Pkt> wire_;
  std::vector<Pkt> got_; /* the accepted ones */

  void Create(int num_port) {
    if (GetParam().audio) {
      ASSERT_EQ(ut30_init(), 0);
      audio_ = ut30_ctx_create(num_port);
      ASSERT_NE(audio_, nullptr);
    } else {
      ASSERT_EQ(ut40_init(), 0);
      ut40_drain_ring();
      anc_ = ut40_ctx_create(num_port);
      ASSERT_NE(anc_, nullptr);
    }
  }
  void TearDown() override {
    ut_clock_stop();
    ut30_ctx_destroy(audio_);
    if (anc_) ut40_drain_ring();
    ut40_ctx_destroy(anc_);
  }

  uint32_t Ticks(double ms) const {
    return (uint32_t)(int64_t)(ms * GetParam().clock / 1000);
  }

  /* The packets a sender sends from one time to another. ts0 is the timestamp and seq0
   * the number it would have at time 0; the path takes delay_ms. */
  void Stream(enum mtl_session_port port, double from_ms, double to_ms, uint32_t ts0,
              uint16_t seq0, double delay_ms = 0) {
    const Media& m = GetParam();
    for (int i = 0;; i++) {
      double ms = i * m.pkt_ms();
      if (ms >= to_ms) break;
      if (ms < from_ms) continue;
      wire_.push_back(
          {ms + delay_ms, port, (uint16_t)(seq0 + i), ts0 + (uint32_t)i * m.pkt_ticks});
    }
  }

  /* how long only old packets must come on one port */
  double Hold() const {
    return GetParam().audio ? 20 : 45;
  }

  /* The tasklet stands from one time to another, then empties the queue of P first. */
  void Stall(double from_ms, double to_ms) {
    for (Pkt& p : wire_)
      if (p.ms >= from_ms && p.ms < to_ms + 1e-4) p.ms = to_ms + (p.port == R ? 1e-4 : 0);
  }

  uint64_t Received() const {
    return audio_ ? ut30_stat_received(audio_) : ut40_stat_received(anc_);
  }

  /* feeds the packets in the order of their arrival */
  void Run() {
    std::stable_sort(wire_.begin(), wire_.end(),
                     [](const Pkt& a, const Pkt& b) { return a.ms < b.ms; });
    for (const Pkt& p : wire_) {
      ut_clock_start(1000 * kMs + (uint64_t)(p.ms * kMs), 0);
      const uint64_t before = Received();
      if (audio_)
        ut30_feed_pkt(audio_, p.seq, p.ts, p.port);
      else
        ut40_feed_pkt(anc_, p.seq, p.ts, 1, p.port);
      if (Received() > before) got_.push_back(p);
    }
    wire_.clear();
  }

  size_t Got(double from_ms, double to_ms) const {
    return std::count_if(got_.begin(), got_.end(),
                         [&](const Pkt& p) { return p.ms >= from_ms && p.ms < to_ms; });
  }
  size_t Pkts(double from_ms, double to_ms) const {
    size_t n = 0;
    for (int i = 0; i * GetParam().pkt_ms() < to_ms; i++)
      if (i * GetParam().pkt_ms() >= from_ms) n++;
    return n;
  }
  /* times the accepted packets go back */
  int StepsBack() const {
    int n = 0;
    for (size_t i = 1; i < got_.size(); i++)
      if ((int32_t)(got_[i].ts - got_[i - 1].ts) < 0) n++;
    return n;
  }
  /* each packet between the two times arrived */
  void ExpectAll(double from_ms, double to_ms) const {
    EXPECT_EQ(Got(from_ms, to_ms), Pkts(from_ms, to_ms))
        << from_ms << " to " << to_ms << " ms";
  }
};

constexpr uint32_t kTs = 3000000000u;
constexpr double kBack = 90; /* the receiver is back after this many ms */

TEST_P(RxRestartTest, OlderClock) {
  Create(1);
  Stream(P, 0, 500, kTs, 100);
  Stream(P, 600, 2000, kTs - Ticks(3600 * 1000), 40000);
  Run();
  ExpectAll(0, 500);
  EXPECT_EQ(Got(600, 600 + Hold()), 0u);
  ExpectAll(600 + Hold() + GetParam().pkt_ms(), 2000);
  EXPECT_EQ(StepsBack(), 1);
}

/* the sender's clock is locked to PTP, so only its packet numbers start again: on one
 * port ANC loses one frame, and audio nothing */
TEST_P(RxRestartTest, OlderPacketNumber) {
  for (uint16_t back : {1, 20, 1000, 32000}) {
    SCOPED_TRACE(back);
    TearDown();
    got_.clear();
    Create(1);
    Stream(P, 0, 500, kTs, 40000);
    Stream(P, 600, 2000, kTs, 40000 - Pkts(0, 600) - back);
    Run();
    ExpectAll(600 + (GetParam().audio ? 0 : GetParam().pkt_ms()), 2000);
    EXPECT_EQ(StepsBack(), 0);
  }
}

TEST_P(RxRestartTest, OlderClockAndPacketNumber) {
  Create(1);
  Stream(P, 0, 500, kTs, 40000);
  Stream(P, 600, 2000, kTs - Ticks(3600 * 1000), 20000);
  Run();
  ExpectAll(600 + kBack, 2000);
}

TEST_P(RxRestartTest, BothLegs) {
  Create(2);
  for (auto port : {P, R}) {
    Stream(port, 0, 500, kTs, 40000, port == R ? 5 : 0);
    Stream(port, 600, 2000, kTs - Ticks(3600 * 1000), 20000, port == R ? 5 : 0);
  }
  Run();
  ExpectAll(600 + kBack, 2000);
  EXPECT_EQ(StepsBack(), 1);
}

TEST_P(RxRestartTest, OneLegIsDead) {
  for (auto port : {P, R}) {
    SCOPED_TRACE((int)port);
    TearDown();
    got_.clear();
    Create(2);
    Stream(P, 0, 500, kTs, 40000);
    Stream(R, 0, 500, kTs, 40000);
    Stream(port, 600, 2000, kTs - Ticks(3600 * 1000), 20000);
    Run();
    ExpectAll(600 + kBack, 2000);
  }
}

/* less than the longest path difference: on both legs it can only be a restart */
TEST_P(RxRestartTest, SmallStepBackOnBothLegs) {
  Create(2);
  for (auto port : {P, R}) {
    Stream(port, 0, 500, kTs, 40000);
    Stream(port, 500, 2000, kTs - Ticks(300), 40000);
  }
  Run();
  ExpectAll(500 + kBack, 2000);
}

/* on one leg it may be a late path: it is over when the stream is as far as before */
TEST_P(RxRestartTest, SmallStepBackWithADeadLeg) {
  Create(2);
  Stream(P, 0, 500, kTs, 1000);
  Stream(R, 0, 400, kTs, 1000);
  Stream(P, 500, 2000, kTs - Ticks(300) - 7, 1000);
  Run();
  ExpectAll(500 + 300 + 2 * GetParam().pkt_ms(), 2000);
  EXPECT_EQ(StepsBack(), 0);
}

TEST_P(RxRestartTest, ALatePathNeverTakesTheStreamBack) {
  for (double late : {10, 150, 450}) {
    SCOPED_TRACE(late);
    TearDown();
    got_.clear();
    Create(2);
    Stream(P, 0, 1000, kTs, 60000);
    Stream(R, 0, 3000, kTs, 60000, late);
    Run();
    ExpectAll(0, 1000);
    EXPECT_EQ(StepsBack(), 0);
    EXPECT_EQ(got_.size(), Pkts(0, 3000)) << "each packet once";
  }
}

/* The path that was late takes the lead and then dies. That it was old before says
 * nothing about the other one, which is only late now. */
TEST_P(RxRestartTest, PathsThatSwapAreNoRestart) {
  Create(2);
  Stream(R, 0, 500, kTs, 60000);
  Stream(P, 0, 300, kTs, 60000, 300); /* alone and old from 500 to 600 */
  Stream(P, 600, 1700, kTs, 60000);
  Stream(R, 700, 3000, kTs, 60000, 300);
  Run();
  EXPECT_EQ(StepsBack(), 0);
  ExpectAll(2100, 3000);
}

/* the sender starts again a second time before the receiver followed the first time */
TEST_P(RxRestartTest, TwoRestartsInARow) {
  Create(2);
  for (auto port : {P, R}) {
    Stream(port, 0, 500, kTs, 40000);
    Stream(port, 600, 600 + 0.8 * Hold(), kTs - Ticks(3600 * 1000), 20000);
    Stream(port, 640, 2000, kTs - Ticks(7200 * 1000), 10000);
  }
  Run();
  ExpectAll(640 + kBack, 2000);
  EXPECT_EQ(StepsBack(), 1);
}

/* a switch sends what is in its buffer again, between two packets of the stream */
TEST_P(RxRestartTest, AReplayInOneBurstIsNoRestart) {
  Create(1);
  Stream(P, 0, 2000, kTs, 40000);
  for (size_t i = 0; i < Pkts(0, 1400); i++)
    wire_.push_back({1500.1 + (double)i * 0.001, P, (uint16_t)(40000 + i),
                     kTs + (uint32_t)i * GetParam().pkt_ticks});
  Run();
  ExpectAll(0, 2000);
  EXPECT_EQ(got_.size(), Pkts(0, 2000));
}

/* a second sender far behind on the same leg, or a long replay */
TEST_P(RxRestartTest, OldPacketsBesideALiveStreamAreDropped) {
  Create(1);
  Stream(P, 0, 2000, kTs, 40000);
  Stream(P, 0, 2000, kTs - Ticks(3600 * 1000), 20000, 0.3);
  Run();
  EXPECT_EQ(got_.size(), Pkts(0, 2000));
  EXPECT_EQ(StepsBack(), 0);
}

/* A spare sends to the same address, with timestamps a bit newer and older packet
 * numbers. ANC takes one of the two, not each packet of both. */
TEST_P(RxRestartTest, ASpareOnTheSameAddressIsNoRestart) {
  if (GetParam().audio) GTEST_SKIP() << "audio looks at the timestamps only";
  for (uint32_t newer : {1, 700}) {
    SCOPED_TRACE(newer);
    TearDown();
    got_.clear();
    Create(1);
    Stream(P, 0, 2000, kTs, 40000);
    Stream(P, 0, 2000, kTs + newer, 20000, 0.3);
    Run();
    EXPECT_EQ(got_.size(), Pkts(0, 2000));
  }
}

/* The packets come in bursts, as from a kernel socket. With one port no other queue can
 * hold a new packet, so this is no longer than without bursts. */
TEST_P(RxRestartTest, PacketsInBursts) {
  const double back = 600 + (GetParam().audio ? 40 : kBack);
  Create(1);
  Stream(P, 0, 500, kTs, 40000);
  Stream(P, 600, 2000, kTs - Ticks(3600 * 1000), 20000);
  size_t after = 0;
  for (Pkt& p : wire_) {
    p.ms = std::ceil(p.ms / 20) * 20;
    after += p.ms >= back;
  }
  Run();
  EXPECT_EQ(Got(back, 3000), after);
}

/* The same on the other port, and the tasklet stalls: the new packets wait in the queue
 * that is read second. */
TEST_P(RxRestartTest, AStallIsNoRestart) {
  for (int num_port : {1, 2}) {
    for (int at = 0; at < 100; at++) {
      for (double stall : {5, 21, 30, 46, 60, 150, 700}) {
        SCOPED_TRACE(std::to_string(num_port) + " ports, " + std::to_string(at) + ", " +
                     std::to_string(stall) + " ms");
        TearDown();
        got_.clear();
        Create(num_port);
        const double from = 500 + at * GetParam().pkt_ms() / 100;
        Stream(P, 0, 2000, kTs - Ticks(10000), 20000);
        Stream(num_port == 1 ? P : R, 0, 2000, kTs, 40000, 0.3 * GetParam().pkt_ms());
        std::stable_sort(wire_.begin(), wire_.end(),
                         [](const Pkt& a, const Pkt& b) { return a.ms < b.ms; });
        Stall(from, from + stall);
        Run();
        /* the first packet is of P, before one of the other is known */
        ASSERT_LE(got_.size(), Pkts(0, 2000) + 1);
        ASSERT_EQ(StepsBack(), 0);
      }
    }
  }
}

/* two devices with an offset between them: the one ahead, the other only while that is
 * away */
TEST_P(RxRestartTest, TwoDevicesFarApart) {
  Create(2);
  Stream(P, 0, 1000, kTs, 40000);
  Stream(R, 0, 3000, kTs - Ticks(10000), 20000, 0.3);
  Stream(P, 2000, 3000, kTs, 40000);
  Run();
  ExpectAll(0, 1000);
  ExpectAll(1000 + kBack, 2000);
  EXPECT_EQ(StepsBack(), 1);
  for (const Pkt& p : got_) EXPECT_TRUE(p.port == P || (p.ms > 1000 && p.ms < 2100));
  /* ANC needs newer packet numbers too, P has them */
  ExpectAll(2000 + kBack, 3000);
}

/* the clock of the sender is 37 s ahead for a second (UTC against TAI) */
TEST_P(RxRestartTest, PtpJumpsAheadAndBack) {
  Create(2);
  for (auto port : {P, R}) {
    Stream(port, 0, 1000, kTs, 40000);
    Stream(port, 1000, 2000, kTs + Ticks(37000), 40000);
    Stream(port, 2000, 3000, kTs, 40000);
  }
  Run();
  ExpectAll(0, 2000);
  ExpectAll(2000 + kBack, 3000);
  EXPECT_EQ(StepsBack(), 1);
}

/* one wrong packet far ahead must not stop the stream */
TEST_P(RxRestartTest, OneWrongPacketAhead) {
  Create(1);
  Stream(P, 0, 2000, kTs, 40000);
  wire_.push_back({1000.1, P, 60000, kTs + Ticks(3600 * 1000)});
  Run();
  ExpectAll(1000.1 + kBack, 2000);
}

/* the stream wraps in the middle, and the new one starts before the wrap */
TEST_P(RxRestartTest, Wraps) {
  Create(2);
  for (auto port : {P, R}) {
    Stream(port, 0, 1000, 0u - Ticks(500), 65500 - (uint16_t)Pkts(0, 500));
    Stream(port, 1000, 2000, 0u - Ticks(3000), 65000, port == R ? 5 : 0);
  }
  Run();
  ExpectAll(0, 1000);
  ExpectAll(1000 + kBack, 2000);
}

/* a loop in the network sends one packet again and again, after the stream ended */
TEST_P(RxRestartTest, TheSamePacketAgainIsNoRestart) {
  Create(1);
  Stream(P, 0, 500, kTs, 40000);
  for (int i = 0; i < 200; i++) wire_.push_back({500.0 + i, P, 40001, kTs + 1});
  Run();
  EXPECT_EQ(got_.size(), Pkts(0, 500));
}

/* old packets that go back all the time are no stream */
TEST_P(RxRestartTest, OldPacketsInReverseAreNoRestart) {
  Create(1);
  Stream(P, 0, 500, kTs, 40000);
  for (int i = 0; i < 200; i++)
    wire_.push_back({500.0 + i, P, (uint16_t)(30000 - i), kTs - 100000 - i});
  Run();
  EXPECT_EQ(got_.size(), Pkts(0, 500));
}

/* a caption or a trigger now and then: the second one after the restart is taken */
TEST_P(RxRestartTest, ASenderWithRarePacketsIsFollowed) {
  for (double period : {100, 5000, 60000}) {
    for (int num_port : {1, 2}) {
      SCOPED_TRACE(std::to_string(num_port) + " ports, each " + std::to_string(period));
      TearDown();
      got_.clear();
      Create(num_port);
      for (int i = 0; i < 10; i++)
        for (int port = 0; port < num_port; port++)
          wire_.push_back({i * period, (enum mtl_session_port)port,
                           (uint16_t)((i < 5 ? 40000 : 20000) + i),
                           kTs + Ticks(i * period) - (i < 5 ? 0 : Ticks(3600 * 1000))});
      Run();
      EXPECT_EQ(got_.size(), 9u);
    }
  }
}

/* the application may set the statistics to 0 at any time */
TEST_P(RxRestartTest, StatisticsResetIsNoRestart) {
  Create(1);
  Stream(P, 0, 1000, kTs, 40000);
  Run();
  for (int i = 0; i < 3; i++) {
    if (audio_)
      ut30_reset_stats(audio_);
    else
      ut40_reset_stats(anc_);
    wire_.push_back(
        {1000.0 + 100 * i, P, (uint16_t)(40000 + i), kTs + i * GetParam().pkt_ticks});
    Run();
  }
  EXPECT_EQ(StepsBack(), 0);
  EXPECT_EQ(Received(), 0u);
}

/* healthy streams: paths with a difference of up to 450 ms, loss, jitter that reorders
 * and an outage of one of them never take the receiver back */
TEST_P(RxRestartTest, HealthyStreamsAreNoRestart) {
  for (uint32_t seed = 0; seed < 100; seed++) {
    SCOPED_TRACE(seed);
    TearDown();
    got_.clear();
    std::mt19937 rng(seed);
    auto random = [&rng](double max) { return max * (double)(rng() % 10000) / 10000; };
    Create(2);
    const double out = random(4000), outage = random(1500);
    const auto out_port = seed % 2 ? P : R;
    for (auto port : {P, R}) Stream(port, 0, 5000, 0u - Ticks(2500), 64000, random(450));
    std::vector<Pkt> sent;
    for (Pkt& p : wire_) {
      if (random(100) < 2) continue;
      if (p.port == out_port && p.ms > out && p.ms < out + outage) continue;
      p.ms += random(2 * GetParam().pkt_ms());
      sent.push_back(p);
    }
    wire_ = sent;
    Run();
    /* a late packet may still go into the frame before: 42 packets of audio, 1 of ANC */
    const auto late = (int32_t)(GetParam().pkt_ticks * (GetParam().audio ? 42 : 1));
    uint32_t newest = got_[0].ts;
    for (const Pkt& p : got_) {
      ASSERT_GE((int32_t)(p.ts - newest), -late) << p.ms << " ms";
      if ((int32_t)(p.ts - newest) > 0) newest = p.ts;
    }
    EXPECT_GT(got_.size(), Pkts(0, 5000) / 2);
  }
}

/* the counters fit the new stream: no loss, no reordering that did not happen */
TEST_P(RxRestartTest, CountersAfterARestart) {
  Create(1);
  Stream(P, 0, 500, kTs, 40000);
  Stream(P, 600, 2000, kTs - Ticks(3600 * 1000), 20000);
  Run();
  const uint64_t reordered =
      audio_ ? ut30_stat_port_reordered(audio_, P) : ut40_stat_port_reordered(anc_, P);
  const uint64_t lost =
      audio_ ? ut30_stat_unrecovered(audio_) : ut40_stat_unrecovered(anc_);
  EXPECT_LE(reordered, Pkts(0, kBack));
  EXPECT_EQ(lost, 0u);
  EXPECT_EQ(
      Received() + (audio_ ? ut30_stat_redundant(audio_) : ut40_stat_redundant(anc_)),
      Pkts(0, 500) + Pkts(600, 2000));
}

INSTANTIATE_TEST_SUITE_P(Media, RxRestartTest,
                         ::testing::Values(Media{"audio_1ms", true, 48000, 48},
                                           Media{"anc_60", false, 90000, 1500},
                                           Media{"anc_50", false, 90000, 1800},
                                           Media{"anc_24", false, 90000, 3750}),
                         [](const auto& info) { return std::string(info.param.name); });

} /* namespace */
