/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The media time of mtl_session.h, from the put of a frame to the packets that the
 * session gives its transmitter: the RTP timestamp in their bytes, and the time at which
 * they leave.
 */

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "experimental/mtl_session.h"
#include "media_status_harness.h"
#include "media_time_harness.h"

namespace {

typedef unsigned __int128 u128;
constexpr uint64_t kMs = 1000000;
constexpr uint64_t kNow = 1798502437 * MTL_NS_PER_S; /* 2026-12-29 */

struct Rate {
  enum st_fps fps;
  uint32_t num, den; /* on purpose not from the helper */
  const char* name;
};
const Rate kRates[] = {
    {ST_FPS_P59_94, 60000, 1001, "59_94"},
    {ST_FPS_P50, 50, 1, "50"},
    {ST_FPS_P29_97, 30000, 1001, "29_97"},
    {ST_FPS_P25, 25, 1, "25"},
    {ST_FPS_P23_98, 24000, 1001, "23_98"},
    {ST_FPS_P24, 24, 1, "24"},
    {ST_FPS_P30, 30, 1, "30"},
    {ST_FPS_P60, 60, 1, "60"},
    {ST_FPS_P100, 100, 1, "100"},
    {ST_FPS_P120, 120, 1, "120"},
    {ST_FPS_P119_88, 120000, 1001, "119_88"},
};
void PrintTo(const Rate& r, std::ostream* os) {
  *os << r.name;
}
uint32_t RtpFloor(const Rate& r, uint64_t k) {
  return static_cast<uint32_t>(u128{k} * r.den * 90000 / r.num);
}
uint64_t Ns(const Rate& r, uint64_t k) {
  return static_cast<uint64_t>(u128{k} * r.den * MTL_NS_PER_S / r.num);
}
uint64_t IndexAt(const Rate& r, uint64_t time) {
  return mtl_index_at(mtl_rate_of(r.num, r.den), time);
}
uint64_t CommonStart(const Rate& r, uint64_t time) {
  return mtl_common_start(mtl_rate_of(r.num, r.den), time);
}
uint64_t Period(const Rate& r) {
  return Ns(r, 1);
}
uint64_t Diff(uint64_t a, uint64_t b) {
  return a > b ? a - b : b - a;
}

/* One TX stream. The pipelines have the same functions with other names. */
class Stream {
 public:
  virtual ~Stream() = default;
  virtual bool Put(uint64_t time, bool second_field = false) = 0;
  virtual std::vector<ut_app_pkt> Run(uint64_t now) = 0;
  virtual ut_app_result Result(int idx) = 0;
  virtual void SetClock(uint64_t now) = 0;
  virtual uint64_t Errors() = 0;
  /* The session takes the next frame and says that no port has sent it. */
  virtual int NotSent() = 0;

  /* The frame is ready at `now`, and the session looks for it there. The session of
   * compressed video builds the packets when the start has come. */
  void Send(uint64_t time, uint64_t now, bool second_field = false, uint64_t start = 0) {
    SetClock(now);
    ASSERT_TRUE(Put(time, second_field));
    pkts = Run(now);
    result = Result(idx);
    if (result.news) return;
    std::vector<ut_app_pkt> more = Run(start ? start : result.start);
    pkts.insert(pkts.end(), more.begin(), more.end());
    result = Result(idx);
  }
  int open = -1;
  int idx = 0; /* of the last put */
  std::vector<ut_app_pkt> pkts;
  ut_app_result result;
};

#define UT_STREAM(Name, SESSION, PIPE, IDX, VISITS)                     \
  class Name : public Stream { /* NOLINT(bugprone-macro-parentheses) */ \
   public:                                                              \
    template <typename... Args>                                         \
    explicit Name(Args... args) {                                       \
      open = PIPE##_app_open(p, s, args...);                            \
    }                                                                   \
    ~Name() override {                                                  \
      if (open == 0) SESSION##_app_teardown(s);                         \
      PIPE##_ctx_destroy(p);                                            \
      SESSION##_destroy(s);                                             \
    }                                                                   \
    bool Put(uint64_t time, bool second_field) override {               \
      auto* f = PIPE##_get_frame(p);                                    \
      if (!f) return false;                                             \
      SetField(f, second_field);                                        \
      idx = IDX(f);                                                     \
      PIPE##_app_submit(p, f, time);                                    \
      return PIPE##_put_frame(p, f) == 0;                               \
    }                                                                   \
    std::vector<ut_app_pkt> Run(uint64_t now) override {                \
      std::vector<ut_app_pkt> v(64);                                    \
      v.resize(SESSION##_app_run(s, now, VISITS, v.data(), 64));        \
      return v;                                                         \
    }                                                                   \
    ut_app_result Result(int i) override {                              \
      ut_app_result r;                                                  \
      PIPE##_app_result(p, i, &r);                                      \
      return r;                                                         \
    }                                                                   \
    void SetClock(uint64_t now) override {                              \
      SESSION##_app_run(s, now, 0, nullptr, 0);                         \
    }                                                                   \
    uint64_t Errors() override {                                        \
      return SESSION##_stat_error_user_timestamp(s);                    \
    }                                                                   \
    int NotSent() override {                                            \
      uint16_t i = 0;                                                   \
      if (PIPE##_next_frame(p, &i) < 0) return -1;                      \
      return PIPE##_frame_done_status(p, i, ST_FRAME_STATUS_DROPPED);   \
    }                                                                   \
    SESSION##_ctx* s = SESSION##_create();                              \
    PIPE##_ctx* p = PIPE##_ctx_create(UT_APP_FRAMES);                   \
  };

template <typename F>
void SetField(F* f, bool second_field) {
  f->second_field = second_field;
}
void SetField(struct st30_frame*, bool) {
}

UT_STREAM(St20, ut_txv, ut20p_tx, ut20p_tx_frame_idx, 3)
UT_STREAM(St22, ut_txv, ut22p_tx, ut22p_tx_frame_idx, 2)
UT_STREAM(St40, ut_txa, ut40p_tx, ut40p_tx_frame_idx, 1)

struct Mode {
  enum st30_sampling sampling;
  enum st30_ptime ptime;
  uint32_t rate;
  int samples, pkts; /* in a packet, in a frame */
  uint64_t Ns(uint64_t sample) const {
    return static_cast<uint64_t>(u128{sample} * MTL_NS_PER_S / rate);
  }
  uint64_t Sample(uint64_t time) const { /* the nearest */
    return static_cast<uint64_t>((u128{time} * rate + MTL_NS_PER_S / 2) / MTL_NS_PER_S);
  }
};
const Mode kModes[] = {{ST30_SAMPLING_48K, ST30_PTIME_1MS, 48000, 48, 10},
                       {ST30_SAMPLING_48K, ST30_PTIME_125US, 48000, 6, 40},
                       {ST30_SAMPLING_48K, ST30_PTIME_333US, 48000, 16, 30},
                       {ST30_SAMPLING_96K, ST30_PTIME_1MS, 96000, 96, 10},
                       {ST31_SAMPLING_44K, ST31_PTIME_1_09MS, 44100, 48, 10}};
UT_STREAM(St30, ut_txa30, ut30p_tx, ut30p_tx_frame_idx, 64)

std::unique_ptr<St30> OpenAudio(const Mode& m, uint64_t delay, bool media = true) {
  std::unique_ptr<St30> s(new St30(media, delay, m.sampling, m.ptime, m.pkts));
  EXPECT_EQ(s->open, 0);
  return s;
}

typedef std::vector<std::unique_ptr<Stream>> Streams;
Streams Open(const Rate& r, uint64_t delay, bool interlaced = false, bool media = true) {
  Streams v;
  v.emplace_back(new St20(media, delay, r.fps, interlaced, 3));
  v.emplace_back(new St22(media, delay, r.fps, interlaced, 1));
  v.emplace_back(new St40(media, delay, r.fps, interlaced, 1));
  for (auto& s : v) EXPECT_EQ(s->open, 0);
  return v;
}
const char* Name(size_t i) {
  static const char* const names[] = {"video", "compressed", "anc"};
  return names[i];
}
bool IsAnc(Stream* s) {
  return dynamic_cast<St40*>(s) != nullptr;
}

/* All packets have the RTP timestamp of frame k, and leave at frame start `slot`. */
void ExpectAt(Stream* s, const Rate& r, uint64_t k, uint64_t slot) {
  ASSERT_FALSE(s->pkts.empty());
  for (const auto& p : s->pkts) ASSERT_EQ(p.rtp, RtpFloor(r, k));
  uint64_t first = s->pkts[0].tsc;
  if (IsAnc(s)) {
    ASSERT_LE(Diff(first, Ns(r, slot)), 1u);
  } else {
    ASSERT_GT(first, Ns(r, slot));
    ASSERT_LT(first, Ns(r, slot) + Period(r) / 25); /* the TR offset is 43/1125 */
  }
}
void ExpectSent(Stream* s, const Rate& r, uint64_t k, uint64_t slot) {
  ASSERT_NO_FATAL_FAILURE(ExpectAt(s, r, k, slot));
  ASSERT_TRUE(s->result.news);
  ASSERT_EQ(s->result.cause, MTL_CAUSE_NONE);
  ASSERT_EQ(s->result.index, k);
  ASSERT_GE(s->result.margin_ns, 0);
}
void ExpectNotSent(Stream* s, enum mtl_cause cause, uint64_t k) {
  ASSERT_TRUE(s->pkts.empty());
  ASSERT_TRUE(s->result.news);
  ASSERT_EQ(s->result.cause, cause);
  ASSERT_EQ(s->result.index, k);
}

/* now, and 2 s before the RTP timestamps of 90 kHz and of 48 kHz start again */
std::vector<uint64_t> Starts() {
  auto before = [](uint64_t rate) {
    uint64_t round = static_cast<uint64_t>(u128{kNow} * rate / MTL_NS_PER_S >> 32) + 1;
    return static_cast<uint64_t>((u128{round} << 32) * MTL_NS_PER_S / rate) -
           2 * MTL_NS_PER_S;
  };
  return {kNow, before(90000), before(48000)};
}

class MediaTimeTest : public ::testing::TestWithParam<Rate> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
  }
};
INSTANTIATE_TEST_SUITE_P(Fps, MediaTimeTest, ::testing::ValuesIn(kRates),
                         [](const auto& info) { return std::string(info.param.name); });

TEST_P(MediaTimeTest, TheTimeMakesTheRtpAndTheDelayMovesTheStart) {
  const Rate r = GetParam();
  for (uint64_t now : Starts()) {
    for (uint64_t delay = 0; delay <= 2; delay++) {
      Streams v = Open(r, Ns(r, delay));
      uint64_t k0 = IndexAt(r, CommonStart(r, now + 100 * kMs));
      for (int j = 0; j < 600; j++) {
        uint64_t k = k0 + j, ready = j ? Ns(r, k + delay) - Period(r) / 2 : now;
        /* times that jitter belong to the nearest frame */
        uint64_t time = Ns(r, k) + (j % 3 - 1) * static_cast<int64_t>(Period(r) * 2 / 5);
        for (size_t i = 0; i < v.size(); i++) {
          SCOPED_TRACE(std::string(Name(i)) + " delay " + std::to_string(delay) +
                       " frame " + std::to_string(j));
          v[i]->Send(time, ready);
          ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, k + delay));
          uint64_t margin = Ns(r, k + delay) - ready;
          ASSERT_GE(v[i]->result.margin_ns, static_cast<int64_t>(margin));
          ASSERT_LT(v[i]->result.margin_ns,
                    static_cast<int64_t>(margin + Period(r) / 25));
        }
      }
      for (auto& s : v) EXPECT_EQ(s->Errors(), 0u);
    }
  }
}

TEST_P(MediaTimeTest, ADelayThatIsRoundedIsNotAFrameMore) {
  const Rate r = GetParam();
  uint64_t p = Period(r);
  struct {
    uint64_t ns, slots;
  } const cases[] = {{1, 0},           {p, 1},     {p + 1, 1},       {2 * p, 2},
                     {2 * (p + 1), 2}, {p / 2, 1}, {p + p / 100, 2}, {p - 1000, 1}};
  for (const auto& c : cases) {
    Streams v = Open(r, c.ns);
    uint64_t k = IndexAt(r, kNow + 100 * kMs);
    for (size_t i = 0; i < v.size(); i++) {
      SCOPED_TRACE(std::string(Name(i)) + " delay " + std::to_string(c.ns));
      v[i]->Send(Ns(r, k), kNow);
      ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, k + c.slots));
    }
  }
}

TEST_P(MediaTimeTest, AudioHasTheTimeOfItsFirstSample) {
  const Rate r = GetParam();
  for (uint64_t now : Starts()) {
    for (int delay = 0; delay <= 2; delay++) {
      for (const Mode& m : kModes) {
        auto audio = OpenAudio(m, Ns(r, delay));
        St30& a = *audio;
        uint64_t s0 = m.Sample(CommonStart(r, now + 100 * kMs));
        for (int i = 0; i < 300; i++) {
          uint64_t first = s0 + uint64_t(i) * m.samples * m.pkts;
          uint64_t due = m.Ns(first) + Ns(r, delay);
          a.Send(m.Ns(first), due - kMs);
          ASSERT_EQ(a.pkts.size(), size_t(m.pkts));
          for (int p = 0; p < m.pkts; p++) {
            ASSERT_EQ(a.pkts[p].rtp,
                      static_cast<uint32_t>(first + (uint64_t)p * m.samples));
            ASSERT_LE(Diff(a.pkts[p].tsc, due + m.Ns(uint64_t(p) * m.samples)), 1100u);
          }
          ASSERT_EQ(a.pkts[0].tsc, due);
          ASSERT_TRUE(a.result.news);
          ASSERT_EQ(a.result.cause, MTL_CAUSE_NONE);
          ASSERT_EQ(a.result.index, first);
          ASSERT_EQ(a.result.margin_ns, static_cast<int64_t>(kMs));
        }
        EXPECT_EQ(a.Errors(), 0u);
      }
    }
  }
}

/* The conversion is before the margin: a slow one makes it smaller. */
TEST_P(MediaTimeTest, TheMarginStartsAfterTheConversion) {
  const Rate r = GetParam();
  const uint64_t start = Ns(r, IndexAt(r, kNow)), p = Period(r);
  enum { kInternal, kPlugin, kCodec };
  for (int way : {kInternal, kPlugin, kCodec}) {
    SCOPED_TRACE(way);
    St20 st20(true, 0, r.fps, false, 3);
    St22 st22(true, 0, r.fps, false, 1);
    ut20p_tx_app_converter(st20.p, way == kPlugin, start - p / 2);
    ut22p_tx_ctx_set_encoder(st22.p);
    Stream* s = way == kCodec ? static_cast<Stream*>(&st22) : &st20;
    ASSERT_EQ(s->open, 0);
    s->SetClock(start - 2 * p);
    ASSERT_TRUE(s->Put(start));
    if (way != kInternal) {
      EXPECT_TRUE(s->Run(start - p).empty()) << "it is not converted yet";
      s->SetClock(start - p / 2);
      ASSERT_EQ(
          way == kCodec ? ut22p_tx_encode(st22.p, 0) : ut20p_tx_app_convert(st20.p, 0),
          0);
    }
    s->Run(start - p / 2);
    s->Run(start + p / 25);
    ut_app_result result = s->Result(s->idx);
    ASSERT_TRUE(result.news);
    EXPECT_EQ(result.cause, MTL_CAUSE_NONE);
    EXPECT_GE(result.margin_ns, static_cast<int64_t>(p / 2));
    EXPECT_LT(result.margin_ns, static_cast<int64_t>(p / 2 + p / 25));
  }
}

/* The time that a frame waits in MTL for its turn does not make the margin smaller. */
TEST_P(MediaTimeTest, TheMarginStartsWhenTheFrameIsReady) {
  const Rate r = GetParam();
  for (auto& s : Open(r, 0)) {
    uint64_t k = IndexAt(r, kNow) + 8;
    uint64_t start = Ns(r, k);
    for (uint64_t wait : {uint64_t{0}, Period(r)}) {
      s->SetClock(start - 2 * Period(r));
      ASSERT_TRUE(s->Put(start));
      s->Run(start - 2 * Period(r) + wait);
      s->Run(start + Period(r) / 25);
      ut_app_result result = s->Result(s->idx);
      ASSERT_TRUE(result.news);
      EXPECT_EQ(result.cause, MTL_CAUSE_NONE);
      EXPECT_GE(result.margin_ns, static_cast<int64_t>(2 * Period(r) - 2));
      k += 20;
      start = Ns(r, k);
    }
  }
}

TEST_P(MediaTimeTest, TheLastMomentToTheNanosecond) {
  const Rate r = GetParam();
  const uint64_t p = Period(r);
  for (uint64_t delay = 0; delay <= 2; delay++) {
    Streams v = Open(r, Ns(r, delay));
    /* as with rate limit pacing: 128 packets before the first one */
    ut_txv_set_warm_pkts(static_cast<St20*>(v[0].get())->s, 128);
    for (size_t i = 0; i < v.size(); i++) {
      Stream* s = v[i].get();
      uint64_t k = IndexAt(r, kNow);
      s->Send(Ns(r, k), Ns(r, k + delay) - p / 2);
      ASSERT_NO_FATAL_FAILURE(ExpectSent(s, r, k, k + delay));
      uint64_t last = s->result.margin_ns - p / 2; /* from the start of its slot */
      uint64_t start = s->result.start - Ns(r, k + delay);
      double lead = i ? 0 : 128.0 * (double)p * 1080 / 1125 / 4115;
      EXPECT_NEAR(static_cast<double>(start - last), lead, i ? 0 : 2);

      for (uint64_t late : {uint64_t{1}, p / 2, p, 5 * p}) {
        SCOPED_TRACE(std::string(Name(i)) + " delay " + std::to_string(delay) + " late " +
                     std::to_string(late));
        k += 20;
        uint64_t now = Ns(r, k + delay) + last + late;
        s->Send(Ns(r, k), now);
        ASSERT_NO_FATAL_FAILURE(ExpectNotSent(s, MTL_CAUSE_LATE, k));
        EXPECT_LE(Diff(-s->result.margin_ns, late), 2u);
        uint64_t next = k + 1 + (late + 2) / p; /* the first one that can be in time */
        s->Send(Ns(r, next), now);
        ASSERT_NO_FATAL_FAILURE(ExpectSent(s, r, next, next + delay));
      }
      k += 20;
      s->Send(Ns(r, k), Ns(r, k + delay) + last - 2);
      ASSERT_NO_FATAL_FAILURE(ExpectSent(s, r, k, k + delay));
      EXPECT_LE(s->result.margin_ns, 4);
    }
  }
}

TEST_P(MediaTimeTest, AfterLateFramesTheNextIsOnTime) {
  const Rate r = GetParam();
  Streams v = Open(r, Ns(r, 1));
  uint64_t k = IndexAt(r, kNow), now = Ns(r, k + 3) + Period(r) / 2;
  for (size_t i = 0; i < v.size(); i++) {
    SCOPED_TRACE(Name(i));
    Stream* s = v[i].get();
    int idx[4];
    s->SetClock(Ns(r, k));
    for (int j = 0; j < 4; j++) {
      ASSERT_TRUE(s->Put(Ns(r, k + j)));
      idx[j] = s->idx;
    }
    s->pkts = s->Run(now); /* the slots k + 1 to k + 3 have passed */
    if (s->pkts.empty()) s->pkts = s->Run(Ns(r, k + 4) + 2 * kMs);
    s->result = s->Result(idx[3]);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(s, r, k + 3, k + 4));
    for (int j = 0; j < 3; j++) {
      ut_app_result res = s->Result(idx[j]);
      EXPECT_TRUE(res.news);
      EXPECT_EQ(res.cause, MTL_CAUSE_LATE);
      EXPECT_EQ(res.index, k + j);
      EXPECT_LT(res.margin_ns, 0);
      EXPECT_FALSE(s->Result(idx[j]).news) << "once";
    }
  }
}

TEST_P(MediaTimeTest, FramesComeBackInOrder) {
  const Rate r = GetParam();
  Streams v = Open(r, 0);
  v.push_back(OpenAudio(kModes[0], 0));
  for (size_t i = 0; i < v.size(); i++) {
    SCOPED_TRACE(i);
    uint64_t k = IndexAt(r, kNow + 100 * kMs);
    std::vector<int> order;
    for (int j = 0; j < 20; j++) {
      v[i]->Send(j % 5 == 2 ? kNow : Ns(r, k + uint64_t(2) * j), kNow + 100 * kMs - 1);
      ASSERT_EQ(v[i]->result.cause, j % 5 == 2 ? MTL_CAUSE_LATE : MTL_CAUSE_NONE);
      order.push_back(v[i]->idx);
      if (j >= 2 * UT_APP_FRAMES) {
        EXPECT_EQ(order[j], order[j - UT_APP_FRAMES]);
        EXPECT_NE(order[j], order[j - 1]);
      }
    }
  }
}

TEST_P(MediaTimeTest, AGapOrAJumpInTheInputIsNotLate) {
  const Rate r = GetParam();
  for (uint64_t delay = 0; delay <= 2; delay++) {
    Streams v = Open(r, Ns(r, delay));
    uint64_t k0 = IndexAt(r, kNow + 100 * kMs), now = kNow;
    uint64_t far = r.num / r.den / 2; /* half a second */
    for (uint64_t j : {uint64_t{0}, uint64_t{1}, uint64_t{4}, uint64_t{5}, 5 + far,
                       6 + far, 9 + 5 * far, 10 + 5 * far}) {
      for (size_t i = 0; i < v.size(); i++) {
        SCOPED_TRACE(std::string(Name(i)) + " frame " + std::to_string(j));
        if (j == 9 + 5 * far) now = Ns(r, k0 + j) - 3 * kMs;
        v[i]->Send(Ns(r, k0 + j), now);
        ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k0 + j, k0 + j + delay));
      }
    }
    for (auto& s : v) EXPECT_EQ(s->Errors(), 0u);
  }
}

TEST_P(MediaTimeTest, TheSameTimeTwiceAndATimeThatGoesBack) {
  const Rate r = GetParam();
  Streams v = Open(r, 0);
  uint64_t k = IndexAt(r, kNow + 100 * kMs), now = kNow + 10 * kMs;
  for (size_t i = 0; i < v.size(); i++) {
    SCOPED_TRACE(Name(i));
    Stream* s = v[i].get();
    s->Send(Ns(r, k), now);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(s, r, k, k));
    s->Send(Ns(r, k) + Period(r) / 4, now);
    ASSERT_NO_FATAL_FAILURE(ExpectNotSent(s, MTL_CAUSE_SAME_TIME, k));
    /* a session that looks for it only after the first one began */
    s->Send(Ns(r, k), Ns(r, k) + Period(r) / 2);
    ASSERT_NO_FATAL_FAILURE(ExpectNotSent(s, MTL_CAUSE_SAME_TIME, k));
    s->Send(Ns(r, k - 2), now);
    ASSERT_NO_FATAL_FAILURE(ExpectNotSent(s, MTL_CAUSE_LATE, k - 2));
    EXPECT_LE(Diff(-s->result.margin_ns, Ns(r, k) - Ns(r, k - 2)), 2u);
    s->Send(Ns(r, k + 1), now);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(s, r, k + 1, k + 1));
  }
}

/* A frame without a time goes behind the last one, although this one is almost 1 s ahead.
 */
TEST_P(MediaTimeTest, WithoutATimeBehindAFrameFarAhead) {
  const Rate r = GetParam();
  Streams v = Open(r, 0);
  uint64_t k = IndexAt(r, kNow), now = Ns(r, k) - 1;
  uint64_t far = k + r.num / r.den - 1; /* its start is less than 1 s ahead */
  for (size_t i = 0; i < v.size(); i++) {
    SCOPED_TRACE(Name(i));
    v[i]->Send(Ns(r, far), now);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, far, far));
    v[i]->Send(0, now);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, far + 1, far + 1));
  }
}

/* PTP that locks can set the clock 37 s back. */
TEST_P(MediaTimeTest, AClockThatGoesBackDoesNotStopTheStream) {
  const Rate r = GetParam();
  for (uint64_t time_given : {1, 0}) {
    Streams v = Open(r, Ns(r, 1));
    for (uint64_t now : {kNow, kNow - 37 * MTL_NS_PER_S}) {
      uint64_t k0 = IndexAt(r, now + 100 * kMs);
      for (int j = 0; j < 5; j++) {
        for (size_t i = 0; i < v.size(); i++) {
          SCOPED_TRACE(std::string(Name(i)) + " time " + std::to_string(time_given));
          uint64_t k = k0 + j;
          v[i]->Send(Ns(r, k) * time_given, Ns(r, k + 1) - Period(r) / 2);
          if (time_given) {
            ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, k + 1));
          } else {
            ASSERT_FALSE(v[i]->pkts.empty());
            ASSERT_LE(Diff(v[i]->pkts[0].tsc, Ns(r, k + 1)), 2 * Period(r));
          }
        }
      }
    }
  }
}

TEST_P(MediaTimeTest, AFieldKeepsItsParity) {
  const Rate r = GetParam();
  for (uint64_t fields = 0; fields <= 4; fields++) {
    uint64_t slots = fields + (fields & 1); /* one more for an odd delay */
    Streams v = Open(r, Ns(r, fields), true);
    uint64_t k0 = IndexAt(r, kNow + 100 * kMs);
    for (int j = 0; j < 100; j++) {
      uint64_t k = k0 + j;
      for (size_t i = 0; i < v.size(); i++) {
        SCOPED_TRACE(std::string(Name(i)) + " fields " + std::to_string(fields) +
                     " field " + std::to_string(j));
        v[i]->Send(Ns(r, k), Ns(r, k + slots) - Period(r) / 2, k & 1);
        ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, k + slots));
      }
    }
  }
}

/* The submit refuses it, unless the clock goes back after it. Then the frame leaves at
 * the next free moment, as without a time, but with its own RTP timestamp. The frames
 * after it are on time. */
TEST_P(MediaTimeTest, MoreThanOneSecondAhead) {
  const Rate r = GetParam();
  Streams v = Open(r, 0);
  uint64_t far = IndexAt(r, kNow + 1200 * kMs);
  uint64_t free = IndexAt(r, kNow), now = Ns(r, free) + 1;
  for (size_t i = 0; i < v.size(); i++) {
    SCOPED_TRACE(Name(i));
    v[i]->Send(Ns(r, far), now);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, far, free));
    EXPECT_EQ(v[i]->result.margin_ns, 0);
    for (uint64_t k = IndexAt(r, kNow + 100 * kMs); k <= far; k++) {
      v[i]->Send(Ns(r, k), Ns(r, k) - Period(r) / 2);
      ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, k));
    }
  }
}

/* mtl_frame_submit() takes a start up to 996 ms ahead. The session must wait for it. */
TEST_P(MediaTimeTest, TheSessionWaitsAsLongAsTheSubmitAllows) {
  const Rate r = GetParam();
  for (bool interlaced : {false, true}) {
    Streams v = Open(r, 0, interlaced);
    ut_txv_set_warm_pkts(static_cast<St20*>(v[0].get())->s, 128);
    for (size_t i = 0; i < v.size(); i++) {
      SCOPED_TRACE(Name(i));
      uint64_t k = IndexAt(r, kNow + MTL_NS_PER_S);
      v[i]->Send(Ns(r, k), Ns(r, k) - 996 * kMs, k & 1);
      ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, k));
    }
  }
}

/* 576 interlaced lines have the longest TR offset. */
TEST_P(MediaTimeTest, TheSessionWaitsForTheLongestTrOffset) {
  const Rate r = GetParam();
  const uint64_t offset = Period(r) * 52 / 625;
  Streams v = Open(r, 0, true);
  ut_txv_set_tr_offset(static_cast<St20*>(v[0].get())->s, offset);
  ut_txv_set_tr_offset(static_cast<St22*>(v[1].get())->s, offset);
  for (size_t i = 0; i < 2; i++) {
    SCOPED_TRACE(Name(i));
    uint64_t k = IndexAt(r, kNow + MTL_NS_PER_S);
    v[i]->Send(Ns(r, k), Ns(r, k) - 996 * kMs, k & 1);
    ASSERT_FALSE(v[i]->pkts.empty());
    EXPECT_EQ(v[i]->pkts[0].rtp, RtpFloor(r, k));
    EXPECT_GT(v[i]->pkts[0].tsc, Ns(r, k));
    EXPECT_LE(v[i]->pkts[0].tsc, Ns(r, k) + offset + 1000);
  }
}

/* The two fields of one frame, and those after them: none shares its slot, and each keeps
 * its parity. */
TEST_P(MediaTimeTest, FieldsMoreThanOneSecondAhead) {
  const Rate r = GetParam();
  Streams v = Open(r, 0, true);
  uint64_t far = IndexAt(r, kNow + 5000 * kMs);
  uint64_t now = Ns(r, IndexAt(r, kNow)) + 1;
  far += far & 1;
  for (size_t i = 0; i < v.size(); i++) {
    uint64_t last = 0;
    for (uint64_t k = far; k < far + 6; k++) {
      SCOPED_TRACE(std::string(Name(i)) + " field " + std::to_string(k - far));
      v[i]->Send(Ns(r, k), now, k & 1);
      ASSERT_FALSE(v[i]->pkts.empty());
      uint64_t slot = IndexAt(r, v[i]->pkts[0].tsc + 1) - 1;
      EXPECT_EQ(slot & 1, k & 1);
      if (last) {
        EXPECT_EQ(slot, last + 1);
      }
      ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, slot));
      last = slot;
    }
  }
}

/* The longest delay that a session can have, and a submit well before the media time. */
TEST_P(MediaTimeTest, TheLongestDelayIsKept) {
  const Rate r = GetParam();
  const uint64_t delay = 500 * kMs;
  for (bool interlaced : {false, true}) {
    uint64_t slots =
        (u128{delay - 1000} * r.num / r.den + MTL_NS_PER_S - 1) / MTL_NS_PER_S;
    if (interlaced) slots += slots & 1;
    Streams v = Open(r, delay, interlaced);
    for (size_t i = 0; i < v.size(); i++) {
      uint64_t k = IndexAt(r, kNow + 250 * kMs);
      for (int j = 0; j < 3; j++, k++) {
        SCOPED_TRACE(std::string(Name(i)) + " frame " + std::to_string(j));
        v[i]->Send(Ns(r, k), kNow + j, k & 1);
        ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, k + slots));
      }
    }
  }
}

/* ---- without a time ---- */

/* The older flags moved the start of compressed video to the next tick of its RTP
 * timestamp, and that of ANC to the nearest one. */
const uint64_t kSnap[] = {0, 11112, 5556};

/* Time 0 with delay 0 is what the session did before it had a media time: the same RTP
 * timestamps and the same start times, whatever the moment of the put. */
TEST_P(MediaTimeTest, WithoutATimeAllIsAsBefore) {
  const Rate r = GetParam();
  for (bool interlaced : {false, true}) {
    Streams v = Open(r, 0, interlaced), old = Open(r, 0, interlaced, false);
    if (interlaced)
      v.pop_back(); /* the old ANC gives a field the time of the other one */
    for (size_t i = 0; i < v.size(); i++) {
      uint64_t now = kNow;
      for (int j = 0; j < 300; j++) {
        SCOPED_TRACE(std::string(Name(i)) + " frame " + std::to_string(j));
        bool second = interlaced && (j & 1);
        v[i]->Send(0, now, second);
        old[i]->Send(0, now, second, v[i]->result.start + 11112);
        ASSERT_EQ(v[i]->pkts.size(), old[i]->pkts.size());
        ASSERT_FALSE(v[i]->pkts.empty());
        uint64_t k = v[i]->result.index;
        for (size_t p = 0; p < v[i]->pkts.size(); p++) {
          ASSERT_EQ(v[i]->pkts[p].rtp, RtpFloor(r, k));
          /* the older flags round it to the nearest tick, this one down */
          ASSERT_LE(old[i]->pkts[p].rtp - v[i]->pkts[p].rtp, i == 1 ? 200u : 1u);
          ASSERT_LE(Diff(v[i]->pkts[p].tsc, old[i]->pkts[p].tsc), kSnap[i]);
        }
        ASSERT_EQ(v[i]->result.margin_ns, 0);
        if (interlaced && i < 2) {
          ASSERT_EQ(k & 1, uint64_t{second});
        }
        now += Period(r) * (j % 7 == 6 ? 3 : 1) + (j % 5) * Period(r) / 9 - Period(r) / 9;
        if (j % 50 == 49) now += 2 * MTL_NS_PER_S;
      }
      EXPECT_EQ(v[i]->Errors(), 0u);
    }
  }
}

/* For all media, with and without a time: the RTP timestamp is the start of the frame,
 * less the delay. Interlaced: the first frame is a first field, and each has the time of
 * its own field, whenever the program starts and also after a pause. */
TEST_P(MediaTimeTest, TheRtpTimestampIsTheStartOfTheFrame) {
  const Rate r = GetParam();
  for (bool interlaced : {false, true})
    for (uint64_t odd : {0, 1})
      for (uint64_t delay : {0, 2}) {
        Streams v = Open(r, Ns(r, delay), interlaced);
        for (size_t i = 0; i < v.size(); i++) {
          uint64_t k = (IndexAt(r, kNow) & ~uint64_t{1}) + odd;
          for (int j = 0; j < 20; j++) {
            SCOPED_TRACE(std::string(Name(i)) + " interlaced " +
                         std::to_string(interlaced) + " frame " + std::to_string(j));
            const bool second = interlaced && (j & 1);
            const bool timed = j % 6 >= 4; /* 4: a first field, 5: a second one */
            uint64_t at = timed ? ((k + 3) & ~uint64_t{1}) + (j & 1) : 0;
            v[i]->Send(at ? Ns(r, at) : 0, Ns(r, k) + 1, second);
            uint64_t got = v[i]->result.index;
            if (timed) {
              ASSERT_EQ(got, at);
            }
            ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, got, got + delay));
            if (interlaced) {
              ASSERT_EQ(got & 1, j & 1u);
            }
            if (interlaced && IsAnc(v[i].get())) {
              ASSERT_EQ(v[i]->pkts[0].field, second ? 3 : 2);
            }
            k = got + delay + (j % 5 == 4 ? 7 : 0); /* a pause of odd length */
          }
        }
      }
}

TEST_P(MediaTimeTest, WithoutATimeTheMediaTimeIsTheDelayBefore) {
  const Rate r = GetParam();
  for (uint64_t delay : {1, 2}) {
    Streams v = Open(r, Ns(r, delay));
    uint64_t k = IndexAt(r, kNow);
    for (size_t i = 0; i < v.size(); i++) {
      SCOPED_TRACE(Name(i));
      for (int j = 0; j < 20; j++) {
        v[i]->Send(0, Ns(r, k + j));
        ASSERT_NO_FATAL_FAILURE(
            ExpectSent(v[i].get(), r, v[i]->result.index, v[i]->result.index + delay));
      }
    }
  }
}

TEST_P(MediaTimeTest, WithAndWithoutATimeInOneSession) {
  const Rate r = GetParam();
  Streams v = Open(r, 0);
  uint64_t k = IndexAt(r, kNow + 200 * kMs);
  for (size_t i = 0; i < v.size(); i++) {
    SCOPED_TRACE(Name(i));
    v[i]->Send(Ns(r, k), kNow);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k, k));
    v[i]->Send(0, kNow);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k + 1, k + 1));
    v[i]->Send(Ns(r, k + 1), kNow);
    ASSERT_NO_FATAL_FAILURE(ExpectNotSent(v[i].get(), MTL_CAUSE_SAME_TIME, k + 1));
    v[i]->Send(Ns(r, k + 2), kNow);
    ASSERT_NO_FATAL_FAILURE(ExpectSent(v[i].get(), r, k + 2, k + 2));
  }
}

/* ---- MTL_DELAY_ANY ---- */

TEST_P(MediaTimeTest, AnyDelayTakesTheNextFreeMoment) {
  const Rate r = GetParam();
  for (bool interlaced : {false, true}) {
    Streams v = Open(r, MTL_DELAY_ANY, interlaced), old = Open(r, 0, interlaced, false);
    uint64_t k = IndexAt(r, kNow);
    k += k & 1;
    for (size_t i = 0; i < v.size(); i++) {
      /* far in the past, twice the same, back, far ahead */
      const int64_t frames[] = {-100000, -100000, -100001, 5, 100000, 0, 1, 2};
      bool second = false;
      for (int64_t f : frames) {
        SCOPED_TRACE(std::string(Name(i)) + " frame " + std::to_string(f));
        v[i]->Send(Ns(r, k + f), kNow, second);
        old[i]->Send(0, kNow, second, v[i]->result.start + 11112);
        ASSERT_FALSE(v[i]->pkts.empty());
        ASSERT_FALSE(old[i]->pkts.empty());
        for (const auto& p : v[i]->pkts) ASSERT_EQ(p.rtp, RtpFloor(r, k + f));
        if (!interlaced || i < 2) {
          ASSERT_LE(Diff(v[i]->pkts[0].tsc, old[i]->pkts[0].tsc), kSnap[i]);
        }
        ASSERT_EQ(v[i]->result.cause, MTL_CAUSE_NONE);
        ASSERT_EQ(v[i]->result.index, k + f);
        if (interlaced && IsAnc(v[i].get())) {
          ASSERT_EQ(v[i]->pkts[0].field, second ? 3 : 2);
        }
        if (interlaced) second = !second;
      }
      EXPECT_EQ(v[i]->Errors(), 0u);
    }
  }
}

/* ---- audio ---- */

class MediaTimeAudioTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_txv_init(), 0);
  }
};

TEST_F(MediaTimeAudioTest, LateSameBackAndGap) {
  const Mode& m = kModes[0];
  const uint64_t delay = 16683333;
  auto audio = OpenAudio(m, delay);
  St30& a = *audio;
  uint64_t t = kNow;
  for (uint64_t late : {uint64_t{1}, 5 * kMs, 10 * kMs, 50 * kMs}) {
    SCOPED_TRACE(late);
    a.Send(t, t + delay + late);
    ASSERT_NO_FATAL_FAILURE(ExpectNotSent(&a, MTL_CAUSE_LATE, m.Sample(t)));
    EXPECT_EQ(a.result.margin_ns, -static_cast<int64_t>(late));
    t += 100 * kMs;
    a.Send(t, t + delay); /* the last moment, after a gap */
    ASSERT_EQ(a.pkts.size(), 10u);
    EXPECT_EQ(a.pkts[0].tsc, t + delay);
    EXPECT_EQ(a.pkts[9].tsc, t + delay + 9 * kMs);
    EXPECT_EQ(a.pkts[9].rtp, static_cast<uint32_t>(m.Sample(t) + UINT64_C(9) * 48));
    EXPECT_EQ(a.result.margin_ns, 0);
    a.Send(t + 10, t);
    ASSERT_NO_FATAL_FAILURE(ExpectNotSent(&a, MTL_CAUSE_SAME_TIME, m.Sample(t)));
    a.Send(t - 10 * kMs, t);
    ASSERT_NO_FATAL_FAILURE(ExpectNotSent(&a, MTL_CAUSE_LATE, m.Sample(t - 10 * kMs)));
    t += 100 * kMs;
  }
}

/* A frame that begins in the last one is not sent, and the next one that fits is. One
 * sample decides, whatever the ns of the times are rounded to. */
TEST_F(MediaTimeAudioTest, FramesThatOverlap) {
  for (const Mode& m : kModes) {
    SCOPED_TRACE(std::to_string(m.rate) + " " + std::to_string(m.samples));
    for (uint64_t delay : {uint64_t{0}, uint64_t{16683333}}) {
      auto audio = OpenAudio(m, delay);
      St30& a = *audio;
      const uint64_t length = uint64_t(m.samples) * m.pkts;
      uint64_t s0 = m.Sample(kNow + 100 * kMs);
      for (int i = 0; i < 300; i++) { /* each second one overlaps, by 1 sample to all */
        uint64_t sample = s0 + i * length, late = i % length;
        a.Send(m.Ns(sample), m.Ns(sample) + delay - kMs);
        ASSERT_EQ(a.pkts.size(), size_t(m.pkts)) << i;
        ASSERT_EQ(a.result.cause, MTL_CAUSE_NONE);
        a.Send(m.Ns(sample + length - 1 - late), m.Ns(sample) + delay - kMs);
        ASSERT_NO_FATAL_FAILURE(
            ExpectNotSent(&a, MTL_CAUSE_SAME_TIME, sample + length - 1 - late))
            << i;
      }
    }
  }
}

/* Without a time it starts behind the last one. A time in it is taken too. */
TEST_F(MediaTimeAudioTest, AFrameThatOverlapsOneWithoutATime) {
  for (const Mode& m : kModes) {
    auto audio = OpenAudio(m, 0);
    St30& a = *audio;
    a.Send(0, kNow);
    ASSERT_EQ(a.pkts.size(), size_t(m.pkts));
    uint64_t end = a.result.index + uint64_t(m.samples) * m.pkts;
    a.Send(m.Ns(end - 1), kNow);
    ASSERT_NO_FATAL_FAILURE(ExpectNotSent(&a, MTL_CAUSE_SAME_TIME, end - 1));
    a.Send(m.Ns(end), kNow);
    ASSERT_EQ(a.pkts.size(), size_t(m.pkts));
  }
}

/* any sample can be the first, also one off the packet grid */
TEST_F(MediaTimeAudioTest, OffThePacketGrid) {
  const Mode& m = kModes[0];
  auto audio = OpenAudio(m, 0);
  St30& a = *audio;
  uint64_t s0 = m.Sample(kNow) + 17;
  for (int i = 0; i < 50; i++) {
    uint64_t first = s0 + (uint64_t)i * 480;
    a.Send(m.Ns(first), m.Ns(first) - kMs);
    ASSERT_EQ(a.pkts.size(), 10u);
    ASSERT_EQ(a.pkts[0].tsc, m.Ns(first));
    ASSERT_EQ(a.pkts[0].rtp, static_cast<uint32_t>(first));
  }
}

/* All packets of the frame at their pace, and the frames after it are on time. */
TEST_F(MediaTimeAudioTest, MoreThanOneSecondAhead) {
  for (const Mode& m : kModes) {
    for (uint64_t ahead : {1005 * kMs, 1500 * kMs, 3600000 * kMs}) {
      SCOPED_TRACE(std::to_string(m.rate) + " " + std::to_string(ahead));
      auto audio = OpenAudio(m, 0);
      St30& a = *audio;
      uint64_t far = m.Sample(kNow + ahead);
      a.Send(m.Ns(far), kNow);
      ASSERT_EQ(a.pkts.size(), size_t(m.pkts));
      uint64_t start = a.result.start; /* the first packet can be a little late */
      EXPECT_LE(Diff(start, kNow), m.Ns(m.samples));
      EXPECT_LE(Diff(a.pkts[0].tsc, start), m.Ns(m.samples));
      for (int p = 0; p < m.pkts; p++) {
        EXPECT_EQ(a.pkts[p].rtp, static_cast<uint32_t>(far + (uint64_t)p * m.samples));
        if (p) {
          EXPECT_LE(Diff(a.pkts[p].tsc, start + m.Ns(uint64_t(p) * m.samples)), 1100u);
        }
      }
      EXPECT_EQ(a.result.cause, MTL_CAUSE_NONE);
      EXPECT_EQ(a.result.index, far);
      EXPECT_EQ(a.result.margin_ns, 0);
      uint64_t next = m.Sample(kNow + 20 * kMs);
      a.Send(m.Ns(next), kNow + 15 * kMs);
      ASSERT_EQ(a.pkts.size(), size_t(m.pkts));
      EXPECT_EQ(a.pkts[0].tsc, m.Ns(next));
      EXPECT_EQ(a.result.cause, MTL_CAUSE_NONE);
    }
  }
}

TEST_F(MediaTimeAudioTest, TheLongestDelayIsKept) {
  for (const Mode& m : kModes) {
    auto audio = OpenAudio(m, 500 * kMs);
    uint64_t first = m.Sample(kNow + 450 * kMs);
    audio->Send(m.Ns(first), kNow);
    ASSERT_EQ(audio->pkts.size(), size_t(m.pkts));
    EXPECT_EQ(audio->pkts[0].tsc, m.Ns(first) + 500 * kMs);
    EXPECT_EQ(audio->result.cause, MTL_CAUSE_NONE);
  }
}

TEST_F(MediaTimeAudioTest, WithoutATimeAllIsAsBefore) {
  for (const Mode& m : kModes) {
    SCOPED_TRACE(m.rate);
    auto audio = OpenAudio(m, 0), before = OpenAudio(m, 0, false);
    St30 &a = *audio, &old = *before;
    uint64_t now = kNow + 12345, length = m.Ns(uint64_t(m.samples) * m.pkts);
    for (int i = 0; i < 300; i++) {
      SCOPED_TRACE(i);
      a.Send(0, now);
      old.Send(0, now, false, a.result.start);
      ASSERT_EQ(a.pkts.size(), size_t(m.pkts));
      ASSERT_EQ(old.pkts.size(), size_t(m.pkts));
      for (int p = 0; p < m.pkts; p++) {
        ASSERT_LE(Diff(a.pkts[p].tsc, old.pkts[p].tsc), 1100u);
        ASSERT_LE(Diff(a.pkts[p].rtp, old.pkts[p].rtp), 1u);
        ASSERT_EQ(a.pkts[p].rtp,
                  static_cast<uint32_t>(a.result.index + (uint64_t)p * m.samples));
      }
      now += length;
      if (i % 30 == 7) now += 3 * kMs; /* a little late: no gap */
      if (i % 30 == 9) now -= 3 * kMs;
      if (i % 100 == 50) now += 700 * kMs + 1234; /* a pause */
    }
  }
}

TEST_F(MediaTimeAudioTest, AnyDelayTakesTheNextFreeMoment) {
  const Mode& m = kModes[0];
  auto audio = OpenAudio(m, MTL_DELAY_ANY);
  St30& a = *audio;
  uint64_t start = 0;
  for (int64_t ms : {-100000, -100000, 100000, 0, 10}) {
    a.Send(kNow + ms * static_cast<int64_t>(kMs), kNow);
    ASSERT_EQ(a.pkts.size(), 10u);
    EXPECT_EQ(a.pkts[0].rtp,
              static_cast<uint32_t>(m.Sample(kNow + ms * static_cast<int64_t>(kMs))));
    EXPECT_EQ(a.result.cause, MTL_CAUSE_NONE);
    if (start) {
      EXPECT_EQ(a.pkts[0].tsc, start + 10 * kMs) << "without a gap";
    }
    start = a.pkts[0].tsc;
  }
}

/* also a start that was far ahead by the old clock */
TEST_F(MediaTimeAudioTest, WithoutATimeAfterTheClockWentBack) {
  auto audio = OpenAudio(kModes[0], 0);
  for (uint64_t now : {kNow, kNow - 37 * MTL_NS_PER_S}) {
    audio->Send(0, now);
    ASSERT_EQ(audio->pkts.size(), 10u);
    EXPECT_LE(Diff(audio->pkts[0].tsc, now), kMs);
    EXPECT_LE(Diff(audio->pkts[9].tsc, now + 9 * kMs), kMs);
  }
}

/* As with no link on any port. */
TEST_F(MediaTimeAudioTest, AFrameThatNoPortSent) {
  Streams all = Open(kRates[0], 0);
  all.emplace_back(OpenAudio(kModes[0], 0));
  for (auto& s : all) {
    s->SetClock(kNow);
    ASSERT_TRUE(s->Put(0));
    ASSERT_EQ(s->NotSent(), 0);
    ut_app_result result = s->Result(s->idx);
    EXPECT_TRUE(result.news);
    EXPECT_EQ(result.cause, MTL_CAUSE_NOT_SENT);
  }
}

}  // namespace
