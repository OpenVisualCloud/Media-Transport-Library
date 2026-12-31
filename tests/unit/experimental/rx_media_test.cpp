/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* What is missing between two received frames, by their RTP timestamps. */

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "experimental/mtl_time.h"
#include "rx_media_harness.h"

namespace {

constexpr uint32_t kVideoClock = 90000;

class Video {
 public:
  explicit Video(mtl_rate rate, uint32_t first_rtp = 4711)
      : rate_(rate), first_rtp_(first_rtp) {
    ut_media_start(kVideoClock, rate.num, rate.den, 0);
  }
  uint32_t Rtp(uint64_t n) const {
    return first_rtp_ + static_cast<uint32_t>(n * rate_.den * kVideoClock / rate_.num);
  }
  /* Frame n is ready, `late` ns after its time. */
  ut_media_result Take(uint64_t n, uint64_t late = 0, uint64_t known = 0,
                       uint64_t no_room = 0) const {
    return ut_media_take({mtl_media_time(rate_, n) + late, Rtp(n), known, no_room});
  }

 private:
  mtl_rate rate_;
  uint32_t first_rtp_;
};

const mtl_rate kRates[] = {{24000, 1001}, {25, 1},        {30000, 1001}, {50, 1},
                           {60000, 1001}, {120000, 1001}, {120, 1}};

TEST(RxMediaTest, EachGapAtEachRate) {
  for (mtl_rate rate : kRates) {
    SCOPED_TRACE(rate.num);
    Video v(rate);
    EXPECT_TRUE(v.Take(0).new_start);
    uint64_t n = 0, sum = 0;
    for (uint64_t gap : {0, 0, 1, 0, 2, 7, 0, 100, 0, 0, 0}) {
      n += 1 + gap;
      sum += gap;
      ut_media_result r = v.Take(n);
      EXPECT_FALSE(r.new_start);
      EXPECT_EQ(r.missing, gap) << n;
    }
    EXPECT_EQ(ut_media_unseen(), sum);
  }
}

/* The frame is ready up to 150 ms late, as the CPU was busy. */
TEST(RxMediaTest, AJitterOfTheArrivalIsNoGap) {
  Video v({50, 1});
  for (uint64_t n = 0; n < 1000; n++) {
    /* each second ten: the first one waits 140 ms, and those behind it come with it */
    ut_media_result r = v.Take(n, (7 - n % 10) * 20000000 * (n / 10 % 2 && n % 10 < 8));
    EXPECT_EQ(r.missing, 0u) << n;
    EXPECT_EQ(r.new_start, n == 0) << n;
  }
}

TEST(RxMediaTest, LongPausesAndTheWrapOfTheTimestamp) {
  /* 90 kHz wraps after 13.25 h, and half of it is 6.6 h */
  Video v({50, 1}, 0xfffff000);
  v.Take(0);
  uint64_t n = 0;
  for (uint64_t seconds : {1, 60, 3600, 7 * 3600, 14 * 3600, 100 * 3600}) {
    n += seconds * 50;
    ut_media_result r = v.Take(n);
    EXPECT_FALSE(r.new_start) << seconds;
    EXPECT_EQ(r.missing, seconds * 50 - 1);
  }
}

TEST(RxMediaTest, ASenderThatBeginsAgain) {
  Video v({50, 1});
  v.Take(0);
  v.Take(1);
  EXPECT_EQ(ut_media_restarts(), 0u);
  /* its clock is now 2 s beside the old one */
  for (int64_t off : {2, -2}) {
    ut_media_result r = ut_media_take(
        {40000000, v.Rtp(2) + static_cast<uint32_t>(off * int64_t{kVideoClock}), 0, 0});
    EXPECT_TRUE(r.new_start) << off;
    EXPECT_EQ(r.missing, 0u) << off;
  }
  EXPECT_EQ(ut_media_restarts(), 2u);
  EXPECT_EQ(ut_media_unseen(), 0u);
}

/* Each lost frame counts once: here if nothing of it came, else in the session. */
TEST(RxMediaTest, TheSessionCountsSomeOfThem) {
  Video v({50, 1});
  uint64_t known = 0;
  v.Take(0);
  EXPECT_EQ(v.Take(3, 0, ++known).missing, 2u); /* one of the two was incomplete */
  v.Take(4, 0, known);
  v.Take(5, 0, known);
  EXPECT_EQ(ut_media_unseen(), 1u);
  /* the session gives up an incomplete frame when the one behind the next one starts */
  EXPECT_EQ(v.Take(7, 0, known).missing, 1u);
  v.Take(8, 0, ++known);
  v.Take(9, 0, known);
  v.Take(10, 0, known);
  EXPECT_EQ(ut_media_unseen(), 1u);
}

TEST(RxMediaTest, NoRoomIsAnotherCause) {
  Video v({50, 1});
  v.Take(0);
  EXPECT_EQ(v.Take(4, 0, 0, 3).missing, 3u);
  for (uint64_t n = 5; n < 9; n++) v.Take(n, 0, 0, 3);
  EXPECT_EQ(ut_media_no_buffer(), 3u);
  EXPECT_EQ(v.Take(10, 0, 0, 3).missing, 1u);
  for (uint64_t n = 11; n < 15; n++) v.Take(n, 0, 0, 3);
  EXPECT_EQ(ut_media_no_buffer(), 3u);
  EXPECT_EQ(ut_media_unseen(), 1u);
}

/* With INCOMPLETE and two legs a damaged frame can be ready behind the next one. */
TEST(RxMediaTest, AFrameBehindTheNextOneIsNotMissing) {
  for (int behind = 1; behind <= 2; behind++) {
    SCOPED_TRACE(behind);
    Video v({50, 1});
    v.Take(0);
    EXPECT_EQ(v.Take(2).missing, 1u);
    if (behind == 2) {
      EXPECT_EQ(v.Take(3).missing, 0u);
    }
    ut_media_result late = v.Take(1, 60000000);
    EXPECT_EQ(late.missing, 0u);
    EXPECT_FALSE(late.new_start);
    for (uint64_t n = 4; n < 10; n++) EXPECT_EQ(v.Take(n).missing, n == 4 && behind == 1);
    EXPECT_EQ(ut_media_unseen(), behind == 1 ? 1u : 0u) << "number 3";
  }
}

TEST(RxMediaTest, AudioCountsSamples) {
  for (uint32_t samples : {4u, 48u, 480u}) {
    SCOPED_TRACE(samples);
    ut_media_start(48000, 48000, 1, samples);
    uint64_t at = 0;
    auto take = [&](uint64_t steps) {
      at += steps;
      return ut_media_take(
          {mtl_media_time({48000, 1}, at), static_cast<uint32_t>(at), 0, 0});
    };
    EXPECT_TRUE(take(0).new_start);
    EXPECT_EQ(take(samples).missing, 0u);
    EXPECT_EQ(take(uint64_t{3} * samples).missing, uint64_t{2} * samples);
    /* the frames of a receiver begin again at any packet */
    EXPECT_EQ(take(samples + 1).missing, 1u);
    for (int i = 0; i < 4; i++) EXPECT_EQ(take(samples).missing, 0u);
    EXPECT_EQ(ut_media_unseen(), 3u);
  }
}

TEST(RxMediaTest, AncWithoutARate) {
  ut_media_start(kVideoClock, 0, 0, 0);
  EXPECT_TRUE(ut_media_take({0, 0, 0, 0}).new_start);
  ut_media_result r = ut_media_take({1000000000, kVideoClock, 0, 0});
  EXPECT_FALSE(r.new_start);
  EXPECT_EQ(r.missing, 0u);
  EXPECT_EQ(ut_media_unseen(), 0u);
}

/* ---- with the numbers of the packets ---- */

enum { kNone, kPause, kRestart, kRestartAgain }; /* enum st_rx_media_jump */

/* A sender of 50 frames/s, and the receiver of one or two legs. */
class Sender {
 public:
  Sender(int bits, uint32_t pkts, uint32_t seq, int legs = 1)
      : seq_(seq), bits_(bits), pkts_(pkts), legs_(legs) {
    ut_media_start(kVideoClock, 50, 1, 0);
    if (bits == 32 || pkts > 1) ut_media_same_pkts();
  }
  void Pause(uint64_t frames) {
    n_ += frames;
  }
  void Restart(uint32_t seq) {
    seq_ = seq;
  }
  /* These frames do not arrive on these legs. */
  void Lose(uint64_t frames, unsigned legs) {
    for (uint64_t i = 0; i < frames; i++, n_++)
      for (uint32_t p = 0; p < pkts_; p++, seq_++) Packet(~legs);
  }
  ut_media_result Send() {
    for (uint32_t p = 0; p < pkts_; p++, seq_++) Packet(~0u);
    ut_media_result r = ut_media_take({n_ * 20000000, Rtp(), 0, 0});
    n_++;
    return r;
  }
  int jump = kNone; /* the last one */

 private:
  uint32_t Rtp() const {
    return 4711 + static_cast<uint32_t>(n_ * 1800);
  }
  void Packet(unsigned legs) {
    for (int leg = 0; leg < legs_; leg++) {
      if (!(legs >> leg & 1)) continue;
      int now = ut_media_packet(leg, bits_ == 16 ? seq_ & 0xffff : seq_, bits_, Rtp(), 0);
      if (now) jump = now;
    }
  }
  uint64_t n_ = 0;
  uint32_t seq_;
  int bits_;
  uint32_t pkts_;
  int legs_;
};

void ExpectGoesOn(Sender* s) {
  for (int i = 0; i < 5; i++) {
    ut_media_result r = s->Send();
    EXPECT_EQ(r.missing, 0u) << i;
    EXPECT_FALSE(r.new_start) << i;
  }
}

struct Kind {
  int bits;
  uint32_t pkts;
};
const Kind kKinds[] = {{32, 400}, {16, 80}, {16, 1}}; /* video, compressed, ANC */

TEST(RxMediaTest, APauseIsNoLoss) {
  for (Kind k : kKinds)
    for (uint32_t seq : {0u, 0xfffffe00u})
      for (uint64_t pause : {1, 2, 330, 3600 * 50}) {
        SCOPED_TRACE(std::to_string(k.pkts) + " pause " + std::to_string(pause));
        Sender s(k.bits, k.pkts, seq);
        EXPECT_TRUE(s.Send().new_start);
        ExpectGoesOn(&s);
        s.Pause(pause);
        EXPECT_EQ(s.Send().missing, pause) << "the time goes on";
        ExpectGoesOn(&s);
        EXPECT_EQ(s.jump, kPause);
        EXPECT_EQ(ut_media_unseen(), 0u);
        EXPECT_EQ(ut_media_restarts(), 0u);
      }
}

TEST(RxMediaTest, ALossInAPauseIsCounted) {
  for (Kind k : kKinds) {
    SCOPED_TRACE(k.pkts);
    Sender s(k.bits, k.pkts, 7);
    s.Send();
    ExpectGoesOn(&s);
    s.Lose(3, 1);
    s.Pause(300);
    EXPECT_EQ(s.Send().missing, 303u);
    ExpectGoesOn(&s);
    EXPECT_EQ(ut_media_unseen(), 3u);
    EXPECT_EQ(ut_media_unseen_pkts(), k.pkts > 1 ? 3u * k.pkts : 0u);
    s.Lose(2, 1);
    EXPECT_EQ(s.Send().missing, 2u) << "without a pause";
    ExpectGoesOn(&s);
    EXPECT_EQ(ut_media_unseen(), 5u);
  }
}

TEST(RxMediaTest, NumbersThatBeginAgainAreARestart) {
  for (Kind k : kKinds)
    for (uint32_t before : {20000u, 40000u}) {
      SCOPED_TRACE(std::to_string(k.pkts) + " from " + std::to_string(before));
      Sender s(k.bits, k.pkts, before);
      s.Send();
      ExpectGoesOn(&s);
      s.Pause(20);
      s.Restart(0);
      ut_media_result r = s.Send();
      EXPECT_FALSE(r.new_start) << "its clock is the same";
      EXPECT_EQ(r.missing, 20u);
      ExpectGoesOn(&s);
      EXPECT_EQ(s.jump, kRestart);
      EXPECT_EQ(ut_media_restarts(), 1u);
      EXPECT_EQ(ut_media_unseen(), 0u);
    }
}

TEST(RxMediaTest, OneLegThatLostNothingKnowsThePause) {
  for (Kind k : kKinds)
    for (unsigned bad : {1u, 2u}) {
      SCOPED_TRACE(std::to_string(k.pkts) + " leg " + std::to_string(bad));
      Sender s(k.bits, k.pkts, 7, 2);
      s.Send();
      ExpectGoesOn(&s);
      s.Pause(100);
      s.Lose(1, 3); /* on both */
      s.Lose(2, bad);
      EXPECT_EQ(s.Send().missing, 103u) << "no frame was ready from the good leg";
      ExpectGoesOn(&s);
      EXPECT_EQ(ut_media_unseen(), 3u);
      s.Pause(10);
      s.Restart(3);
      EXPECT_EQ(s.Send().missing, 10u);
      EXPECT_EQ(s.jump, kRestartAgain);
      ExpectGoesOn(&s);
      EXPECT_EQ(ut_media_restarts(), 1u);
    }
}

/* The first packet after the pause ends the frame before it. */
TEST(RxMediaTest, AFrameThatWaitedForItsEnd) {
  ut_media_start(kVideoClock, 50, 1, 0);
  ut_media_packet(0, 1, 32, 1000, 0);
  ut_media_take({0, 1000, 0, 0});
  ut_media_packet(0, 2, 32, 2800, 0);
  EXPECT_EQ(ut_media_packet(0, 3, 32, 2800 + 300 * 1800, 0), kPause);
  ut_media_result r = ut_media_take({6020000000, 2800, 0, 0});
  EXPECT_FALSE(r.new_start);
  EXPECT_EQ(r.missing, 0u);
  r = ut_media_take({6020000001, 2800 + 300 * 1800, 0, 0});
  EXPECT_FALSE(r.new_start);
  EXPECT_EQ(r.missing, 299u);
  EXPECT_EQ(ut_media_unseen(), 0u);
  EXPECT_EQ(ut_media_restarts(), 0u);
}

TEST(RxMediaTest, AudioPacketsTellAPauseToTheSample) {
  constexpr uint32_t kFrame = 480, kPkt = 48;
  ut_media_start(48000, 48000, 1, kFrame);
  uint32_t seq = 65530, rtp = 5;
  uint64_t start = rtp;
  auto frame = [&] {
    uint32_t first = rtp;
    int jump = kNone;
    for (uint32_t i = 0; i < kFrame; i += kPkt, rtp += kPkt, seq++) {
      int now = ut_media_packet(0, seq & 0xffff, 16, rtp, kPkt);
      if (now) jump = now;
    }
    ut_media_result r =
        ut_media_take({mtl_media_time({48000, 1}, first - start), first, 0, 0});
    return std::make_pair(jump, r.missing);
  };
  auto good = std::make_pair(int{kNone}, uint64_t{0});
  EXPECT_EQ(frame(), good);
  EXPECT_EQ(frame(), good);
  rtp += 48000 * 6 + 13;
  EXPECT_EQ(frame(), std::make_pair(int{kPause}, uint64_t{48000 * 6 + 13}));
  EXPECT_EQ(frame(), good);
  EXPECT_EQ(ut_media_unseen(), 0u);
  rtp += 48000 + 20 * kPkt; /* and 20 packets are lost */
  seq += 20;
  EXPECT_EQ(frame(), std::make_pair(int{kNone}, 48000 + uint64_t{20} * kPkt));
  EXPECT_EQ(frame(), good);
  EXPECT_EQ(frame(), good);
  EXPECT_EQ(ut_media_unseen(), 2u);
  rtp += 20 * kPkt;
  seq += 20;
  EXPECT_EQ(frame(), std::make_pair(int{kNone}, uint64_t{20} * kPkt));
  EXPECT_EQ(frame(), good);
  EXPECT_EQ(frame(), good);
  EXPECT_EQ(ut_media_unseen(), 4u);
}

/* Of a compressed frame, all packets with 16 bits. */
void Compressed(uint64_t n, uint32_t* seq, uint32_t pkts) {
  for (uint32_t p = 0; p < pkts; p++, ++*seq) {
    if (p + 1 < pkts)
      ut_media_packet(0, *seq & 0xffff, 16, n * 1800, 0);
    else
      ut_media_last_packet(0, *seq & 0xffff, 16, n * 1800);
  }
}

TEST(RxMediaTest, ALostFrameThatIsSmallerThanTheOneBefore) {
  ut_media_start(kVideoClock, 50, 1, 0);
  ut_media_same_pkts();
  uint32_t seq = 9;
  uint64_t n = 0;
  auto good = [&](uint32_t pkts) {
    Compressed(n, &seq, pkts);
    ut_media_take({n * 20000000, static_cast<uint32_t>(n * 1800), 0, 0});
    n++;
  };
  for (uint32_t pkts : {80, 80, 80}) good(pkts);
  uint64_t lost = 0;
  for (uint32_t small : {79, 60, 20, 1}) {
    seq += small;
    n++;
    lost++;
    for (uint32_t pkts : {80, 80, 80}) good(pkts);
    EXPECT_EQ(ut_media_unseen(), lost) << small;
  }
}

TEST(RxMediaTest, ALostFrameThatIsMuchLargerThanTheOnesBefore) {
  ut_media_start(kVideoClock, 50, 1, 0);
  ut_media_same_pkts();
  uint32_t seq = 9;
  uint64_t n = 0;
  auto good = [&](uint32_t pkts) {
    Compressed(n, &seq, pkts);
    ut_media_take({n * 20000000, static_cast<uint32_t>(n * 1800), 0, 0});
    n++;
  };
  for (uint32_t pkts : {400, 10, 10}) good(pkts);
  seq += 400;
  n++;
  for (uint32_t pkts : {10, 10, 10}) good(pkts);
  EXPECT_EQ(ut_media_restarts(), 0u);
  EXPECT_GE(ut_media_unseen(), 1u);
}

/* The RTP timestamp goes round in 13 h, and looks as if it went back after half of it. */
TEST(RxMediaTest, APauseOfManyHours) {
  for (uint64_t hours : {1, 7, 8, 13, 14, 30, 100}) {
    SCOPED_TRACE(hours);
    ut_media_start(kVideoClock, 50, 1, 0);
    uint32_t seq = 9;
    for (uint64_t n = 0; n < 8; n++) {
      uint64_t frame = n + (n < 4 ? 0 : hours * 3600 * 50);
      ut_media_now(frame * 20000000);
      ut_media_packet(0, seq++, 16, static_cast<uint32_t>(frame * 1800), 0);
      ut_media_take({frame * 20000000, static_cast<uint32_t>(frame * 1800), 0, 0});
    }
    EXPECT_EQ(ut_media_unseen(), 0u);
    EXPECT_EQ(ut_media_restarts(), 0u);
  }
}

/* Between the frames the numbers can have gone round. */
TEST(RxMediaTest, ALossOfMoreThanAllNumbers) {
  for (uint32_t frames : {10, 16, 20, 29, 30, 31, 35, 45, 60, 100}) {
    SCOPED_TRACE(frames);
    ut_media_start(kVideoClock, 50, 1, 0);
    ut_media_same_pkts();
    const uint32_t kPkts = 2200;
    uint32_t seq = 50000;
    for (uint64_t n = 0; n < 6 + frames; n++) {
      if (n >= 3 && n < 3 + frames) {
        seq += kPkts;
        continue;
      }
      Compressed(n, &seq, kPkts);
      ut_media_take({n * 20000000, static_cast<uint32_t>(n * 1800), 0, 0});
    }
    EXPECT_EQ(ut_media_unseen(), frames);
    EXPECT_EQ(ut_media_restarts(), 0u);
  }
}

/* A short burst between two pauses, and one leg loses a packet of it. The other leg is a
 * packet behind, or the whole burst. */
TEST(RxMediaTest, AudioThatOneLegHadIsNotLost) {
  constexpr uint32_t kFrame = 480, kPkt = 48;
  uint32_t seq = 0, rtp = 0;
  auto packet = [&](int leg, int i) {
    ut_media_packet(leg, seq + i, 16, rtp + i * kPkt, kPkt);
  };
  auto packets = [&](int count, int bad, int gone, bool far) {
    if (far) {
      for (int i = 0; i < count; i++)
        if (bad != 0 || i != gone) packet(0, i);
    }
    for (int i = 0; i < count; i++) {
      if (!far && (bad != 0 || i != gone)) packet(0, i);
      if (bad != 1 || i != gone) packet(1, i);
    }
    ut_media_take({mtl_media_time({48000, 1}, rtp), rtp, 0, 0});
    seq += count;
    rtp += count * kPkt;
  };
  for (int bad : {0, 1})
    for (int burst : {1, 2, 5, 10})
      for (int gone = 0; gone < burst; gone++)
        for (bool far : {false, true}) {
          SCOPED_TRACE(testing::Message() << "leg " << bad << " packet " << gone << " of "
                                          << burst << (far ? " far" : ""));
          ut_media_start(48000, 48000, 1, kFrame);
          seq = rtp = 0;
          for (int i = 0; i < 3; i++) packets(10, 0, -1, far);
          rtp += 48000 / 5;
          packets(burst, bad, gone, far);
          rtp += 48000 / 5;
          for (int i = 0; i < 4; i++) packets(10, 0, -1, far);
          EXPECT_EQ(ut_media_unseen(), 0u);
          EXPECT_EQ(ut_media_restarts(), 0u);
        }
}

TEST(RxMediaTest, AudioThatBothLegsLostIsLost) {
  constexpr uint32_t kFrame = 480, kPkt = 48;
  ut_media_start(48000, 48000, 1, kFrame);
  uint32_t seq = 0, rtp = 0;
  auto good = [&] {
    for (int i = 0; i < 10; i++)
      for (int leg = 0; leg < 2; leg++)
        ut_media_packet(leg, seq + i, 16, rtp + i * kPkt, kPkt);
    ut_media_take({mtl_media_time({48000, 1}, rtp), rtp, 0, 0});
    seq += 10;
    rtp += kFrame;
  };
  for (int i = 0; i < 3; i++) good();
  rtp += 48000 + 2 * kFrame;
  seq += 20;
  for (int i = 0; i < 4; i++) good();
  EXPECT_EQ(ut_media_unseen(), 2u);
}

/* A lone frame between two pauses, which one leg loses, and the other leg is behind. */
TEST(RxMediaTest, ALoneAncFrameThatOneLegHadIsNotLost) {
  for (int bad : {0, 1}) {
    SCOPED_TRACE(bad);
    ut_media_start(kVideoClock, 50, 1, 0);
    uint32_t seq = 9;
    uint64_t n = 0;
    auto frame = [&](unsigned legs) {
      auto rtp = static_cast<uint32_t>(n * 1800);
      if (legs & 1) ut_media_last_packet(0, seq, 16, rtp);
      if (legs == 2) ut_media_last_packet(1, seq, 16, rtp);
      if (legs) ut_media_take({n * 20000000, rtp, 0, 0});
      if (legs == 3) ut_media_last_packet(1, seq, 16, rtp);
      seq++;
      n++;
    };
    for (int i = 0; i < 4; i++) frame(3);
    n += 20;
    frame(bad ? 1 : 2);
    n += 20;
    for (int i = 0; i < 4; i++) frame(3);
    EXPECT_EQ(ut_media_unseen(), 0u);
    n += 20;
    frame(0); /* on both */
    n += 20;
    for (int i = 0; i < 4; i++) frame(3);
    EXPECT_EQ(ut_media_unseen(), 1u);
    EXPECT_EQ(ut_media_restarts(), 0u);
  }
}

/* A packet of the frame before, or the same one again. */
TEST(RxMediaTest, PacketsOutOfOrderAreNoJump) {
  ut_media_start(kVideoClock, 50, 1, 0);
  EXPECT_EQ(ut_media_packet(0, 10, 16, 0, 0), kNone);
  EXPECT_EQ(ut_media_packet(0, 12, 16, 1800, 0), kNone);
  EXPECT_EQ(ut_media_packet(0, 11, 16, 0, 0), kNone);
  EXPECT_EQ(ut_media_packet(0, 12, 16, 1800, 0), kNone);
  EXPECT_EQ(ut_media_packet(0, 14, 16, 1800, 0), kNone);
  EXPECT_EQ(ut_media_packet(0, 13, 16, 1800, 0), kNone);
  EXPECT_EQ(ut_media_packet(0, 15, 16, 3600, 0), kNone);
}

/* Frames that the program does not get are missing before the next one. */
TEST(RxMediaTest, HiddenFramesAreMissing) {
  Video v({50, 1});
  std::vector<ut_media_result> r;
  for (uint64_t n : {0, 1, 3, 4, 5}) r.push_back(v.Take(n));
  ut_media_give(&r[0]);
  ut_media_drop(&r[1]);
  ut_media_drop(&r[2]);
  ut_media_give(&r[3]);
  ut_media_give(&r[4]);
  EXPECT_EQ(r[3].missing, 3u);
  EXPECT_EQ(r[4].missing, 0u);

  Video again({50, 1});
  r = {again.Take(0), again.Take(1)};
  ut_media_drop(&r[0]);
  ut_media_give(&r[1]);
  EXPECT_TRUE(r[1].new_start);
  EXPECT_EQ(r[1].missing, 0u);
}

}  // namespace
