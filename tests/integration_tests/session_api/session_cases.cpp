/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* The cases that each media has: SESSION_COMMON_CASES() of session_harness.hpp. */

#include <arpa/inet.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <map>

#include "session_harness.hpp"

namespace session_test {

namespace {

constexpr mtl_session_dir kDirs[] = {MTL_SESSION_TX, MTL_SESSION_RX};

/* The sessions of MTL below: of one media and direction, or all. */
int SessionCount(mtl_session_media media, mtl_session_dir dir) {
  st_var_info v = {};
  EXPECT_EQ(st_get_var_info(st_test_ctx()->handle, &v), 0);
  const bool tx = dir == MTL_SESSION_TX;
  switch (media) {
    case MTL_SESSION_VIDEO:
      return tx ? v.st20_tx_sessions_cnt : v.st20_rx_sessions_cnt;
    case MTL_SESSION_COMPRESSED:
      return tx ? v.st22_tx_sessions_cnt : v.st22_rx_sessions_cnt;
    case MTL_SESSION_AUDIO:
      return tx ? v.st30_tx_sessions_cnt : v.st30_rx_sessions_cnt;
    case MTL_SESSION_ANC:
      return tx ? v.st40_tx_sessions_cnt : v.st40_rx_sessions_cnt;
  }
  return -1;
}

int SessionCount() {
  int count = 0;
  for (auto media :
       {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED, MTL_SESSION_AUDIO, MTL_SESSION_ANC})
    for (auto dir : kDirs) count += SessionCount(media, dir);
  return count;
}

const char* Name(mtl_session_dir dir) {
  return dir == MTL_SESSION_TX ? "TX" : "RX";
}

mtl_session_config ConfigOnNewPort(const Stream& s, mtl_session_dir dir) {
  mtl_session_config c = s.Config(dir);
  c.leg[0].udp_port = NextUdpPort();
  return c;
}

/* Complete frames with the right content, at the right rate. */
void ExpectFrames(Receiver* r, const Stream& s, const char* when) {
  constexpr int kFrames = 30;
  SCOPED_TRACE(when);
  const Received got = r->Get(kFrames);
  EXPECT_EQ(got.complete, kFrames);
  CheckRate(got, s);
}

}  // namespace

void SessionTest::SetUp() {
  MTL_TEST_REQUIRE_PORTS(st_test_ctx(), 2);
}

void SessionTest::TearDown() {
  EXPECT_EQ(SessionCount(), 0) << "the test left sessions behind";
}

void CreateAndFree(const Stream& s) {
  const int schedulers = st_test_sch_cnt(st_test_ctx());
  for (auto dir : kDirs) {
    SCOPED_TRACE(Name(dir));
    auto create = [&](int count) {
      std::vector<Session> batch;
      const int before = SessionCount(s.c.media, dir);
      for (int i = 0; i < count; i++) {
        batch.emplace_back(ConfigOnNewPort(s, dir));
        EXPECT_EQ(SessionCount(s.c.media, dir), before + i + 1);
      }
      return batch;
    };
    /* from none to one and back, so that the scheduler starts and stops */
    for (int i = 0; i < 3; i++) {
      create(1).clear();
      EXPECT_EQ(SessionCount(), 0);
      EXPECT_EQ(st_test_sch_cnt(st_test_ctx()), schedulers);
    }
    {
      std::vector<Session> stay = create(2);
      for (int i = 0; i < 4; i++) create(3).clear();
      EXPECT_EQ(SessionCount(s.c.media, dir), 2);
    }
    EXPECT_EQ(SessionCount(), 0);
    EXPECT_EQ(st_test_sch_cnt(st_test_ctx()), schedulers);
  }

  /* who holds a frame cannot free the session */
  Session tx(s, MTL_SESSION_TX);
  mtl_frame* f = nullptr;
  SESSION_OK(mtl_frame_acquire(tx.get(), &f, MTL_MS(1000)));
  ASSERT_NE(f, nullptr);
  EXPECT_EQ(mtl_session_free(tx.get(), 0), -EBUSY);
  SESSION_OK(mtl_frame_release(f));
}

void MostSessions(const Stream& s) {
  const int schedulers = st_test_sch_cnt(st_test_ctx());
  for (auto dir : kDirs) {
    SCOPED_TRACE(Name(dir));
    {
      std::vector<Session> sessions;
      while (sessions.size() < TEST_CREATE_FREE_MAX) {
        const mtl_session_config c = ConfigOnNewPort(s, dir);
        mtl_session_handle h = nullptr;
        const int ret = mtl_session_create(st_test_ctx()->handle, &c, &h);
        if (ret) {
          EXPECT_EQ(ret, -EIO) << mtl_last_error();
          EXPECT_EQ(h, nullptr);
          EXPECT_STRNE(mtl_last_error(), "");
          break;
        }
        sessions.emplace_back(h, c);
      }
      info("%s, %s: %zu sessions\n", __func__, Name(dir), sessions.size());
      EXPECT_GE(sessions.size(), 2u);
      EXPECT_EQ(SessionCount(s.c.media, dir), static_cast<int>(sessions.size()));
    }
    EXPECT_EQ(SessionCount(), 0);
    EXPECT_EQ(st_test_sch_cnt(st_test_ctx()), schedulers);
    Session again(ConfigOnNewPort(s, dir));
  }
  EXPECT_EQ(st_test_sch_cnt(st_test_ctx()), schedulers);
}

void WrongSettings(const Stream& s, const std::vector<Mistake>& of_media) {
  using Config = mtl_session_config;
  std::vector<Mistake> mistakes = {
      {"size", -EINVAL, [](Config& c) { c.size--; }},
      {"dir", -EINVAL, [](Config& c) { c.dir = static_cast<mtl_session_dir>(3); }},
      {"media", -EINVAL, [](Config& c) { c.media = static_cast<mtl_session_media>(9); }},
      {"flags", -ENOTSUP, [](Config& c) { c.flags = MTL_BIT32(31); }},
      {"leg[0].ip", -EINVAL, [](Config& c) { c.leg[0].ip[0] = 0; }},
      {"leg[0].ip", -EINVAL, [](Config& c) { strcpy(c.leg[0].ip, "1.2.3"); }},
      {"leg[0].port", -EINVAL, [](Config& c) { strcpy(c.leg[0].port, "no_port"); }},
      {"leg[1].port", -EINVAL, [](Config& c) { c.leg[1] = c.leg[0]; }},
      {"payload_type", -EINVAL, [](Config& c) { c.payload_type = 128; }},
      {"frame_count", -EINVAL, [](Config& c) { c.frame_count = 1; }},
      {"delay_ns", -EINVAL, [](Config& c) { c.delay_ns = MTL_MS(501); }},
  };
  mistakes.insert(mistakes.end(), of_media.begin(), of_media.end());
  for (auto dir : kDirs)
    for (size_t i = 0; i < mistakes.size(); i++) {
      const Mistake& m = mistakes[i];
      SCOPED_TRACE(std::string(Name(dir)) + ", mistake " + std::to_string(i) + ": " +
                   m.field);
      Config c = s.Config(dir);
      m.make(c);
      auto h = reinterpret_cast<mtl_session_handle>(&c);
      EXPECT_EQ(mtl_session_create(st_test_ctx()->handle, &c, &h), m.error);
      EXPECT_EQ(h, nullptr);
      EXPECT_NE(strstr(mtl_last_error(), m.field), nullptr) << mtl_last_error();
    }
  EXPECT_EQ(SessionCount(), 0);
  for (auto dir : kDirs) Session good(s, dir);
}

void FramesAndInfo(Stream s, size_t buffer_size) {
  constexpr uint32_t kFrames = 5;
  const auto* ctx = st_test_ctx();
  s.c.frame_count = kFrames;
  for (auto dir : kDirs) {
    SCOPED_TRACE(Name(dir));
    Session session(s, dir);
    const mtl_session_info info = session.Info();
    EXPECT_EQ(info.frame_count, kFrames);
    EXPECT_EQ(info.buffer_size, buffer_size);
    char ip[MTL_IP_TEXT_LEN];
    inet_ntop(AF_INET,
              ctx->para.sip_addr[dir == MTL_SESSION_TX ? MTL_PORT_P : MTL_PORT_R], ip,
              sizeof(ip));
    EXPECT_STREQ(info.src_ip[0], ip);
    EXPECT_STREQ(info.src_ip[1], "");
  }

  Session tx(s, MTL_SESSION_TX);
  std::set<void*> memory;
  std::set<uint32_t> index;
  std::vector<mtl_frame*> held;
  mtl_frame* f = nullptr;
  for (uint32_t i = 0; i < kFrames; i++) {
    SESSION_OK(mtl_frame_acquire(tx.get(), &f, MTL_MS(1000)));
    ASSERT_NE(f, nullptr);
    held.push_back(f);
    memory.insert(f->addr[0]);
    index.insert(f->index);
    EXPECT_EQ(f->buffer_size, buffer_size);
    /* it is all of this frame: another one would lose it */
    memset(f->addr[0], static_cast<int>(i), buffer_size);
  }
  EXPECT_EQ(memory.size(), kFrames);
  EXPECT_EQ(memory.count(nullptr), 0u);
  EXPECT_EQ(index.size(), kFrames);
  EXPECT_EQ(*index.rbegin(), kFrames - 1);
  EXPECT_EQ(mtl_frame_acquire(tx.get(), &f, 0), -ETIMEDOUT);
  EXPECT_EQ(f, nullptr);
  for (uint32_t i = 0; i < kFrames; i++) {
    const auto* p = static_cast<const uint8_t*>(held[i]->addr[0]);
    EXPECT_EQ(std::count(p, p + buffer_size, static_cast<uint8_t>(i)),
              static_cast<ptrdiff_t>(buffer_size));
    SESSION_OK(mtl_frame_release(held[i]));
  }
}

void ReleaseWithoutSubmit(const Stream& s) {
  constexpr int kNotSent = 900;
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  const int more = static_cast<int>(tx.Info().frame_count) + 2;
  mtl_frame* f = nullptr;
  for (int i = 0; i < more; i++) {
    SESSION_OK(mtl_frame_acquire(tx.get(), &f, MTL_MS(1000)));
    ASSERT_NE(f, nullptr) << "a release did not give the frame back, round " << i;
    s.content->Write(f, kNotSent + i);
    SESSION_OK(mtl_frame_release(f));
    EXPECT_EQ(mtl_frame_release(f), -EINVAL);
    EXPECT_EQ(mtl_frame_submit(tx.get(), f, 0), -EINVAL);
  }
  /* several frame times */
  EXPECT_EQ(mtl_frame_acquire(rx.get(), &f, MTL_MS(150)), -ETIMEDOUT) << "it was sent";
  if (f) {
    SESSION_OK(mtl_frame_release(f));
  }
  EXPECT_EQ(tx.Status().frames_total, 0u);
  EXPECT_EQ(tx.Status().leg[0].pkts, 0u);

  Sender sender(tx, s);
  for (int i = 0; i < more; i++) {
    SESSION_OK(mtl_frame_acquire(rx.get(), &f, MTL_MS(8000)));
    ASSERT_NE(f, nullptr) << "a release did not give the frame back, round " << i;
    const int n = s.content->Read(f);
    EXPECT_GE(n, 0);
    EXPECT_LT(n, kNotSent);
    SESSION_OK(mtl_frame_release(f));
    EXPECT_EQ(mtl_frame_release(f), -EINVAL);
  }
}

void PayloadTypeAndSsrc(const Stream& stream) {
  Stream s = stream;
  s.c.payload_type = 112;
  s.c.ssrc = 54321;
  Session tx(s, MTL_SESSION_TX);
  Sender sender(tx, s);
  const struct {
    uint8_t payload_type;
    uint32_t ssrc;
    bool passes;
  } cases[] = {
      {112, 54321, true}, {0, 0, true}, {113, 54321, false}, {112, 54322, false}};
  for (const auto& k : cases) {
    SCOPED_TRACE("RX with payload type " + std::to_string(k.payload_type) + " and SSRC " +
                 std::to_string(k.ssrc));
    Stream of_rx = s;
    of_rx.c.payload_type = k.payload_type;
    of_rx.c.ssrc = k.ssrc;
    Session rx(of_rx, MTL_SESSION_RX);
    if (k.passes) {
      EXPECT_EQ(Receiver(rx, of_rx).Get(5).complete, 5);
      continue;
    }
    mtl_frame* f = nullptr;
    EXPECT_EQ(mtl_frame_acquire(rx.get(), &f, MTL_MS(300)), -ETIMEDOUT);
    if (f) {
      SESSION_OK(mtl_frame_release(f));
    }
    EXPECT_EQ(rx.Status().leg[0].pkts, 0u);
  }
}

void UpdateDestination(Stream s) {
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  const Stream old = s;
  Stream at = s; /* where RX listens now */
  Receiver receiver(rx, at);
  Sender sender(tx, s);
  ExpectFrames(&receiver, s, "before the update");

  Stream other = s;
  other.multicast = true;
  other.c.leg[0].udp_port = NextUdpPort();
  for (const Stream& to : {other, old}) {
    SCOPED_TRACE("to UDP port " + std::to_string(to.c.leg[0].udp_port));
    tx.Update(to.Config(MTL_SESSION_TX));
    receiver.ExpectQuiet();
    rx.Update(to.Config(MTL_SESSION_RX));
    at.c = to.c;
    ExpectFrames(&receiver, s, "after the update");
  }
}

void UpdateSource(const Stream& first, Stream second) {
  second.multicast = true;
  Session rx(first, MTL_SESSION_RX);
  Session tx0(first, MTL_SESSION_TX);
  Session tx1(second, MTL_SESSION_TX);
  Sender sender0(tx0, first);
  Sender sender1(tx1, second, kSecondSender);
  for (int i = 0; i < 3; i++) {
    const Stream& from = i % 2 ? second : first;
    SCOPED_TRACE("part " + std::to_string(i));
    if (i) {
      rx.Update(from.Config(MTL_SESSION_RX));
      /* the frames that the session had before the update */
      const uint32_t old = rx.Info().frame_count + 1;
      mtl_frame* f = nullptr;
      for (uint32_t k = 0; k < old; k++) {
        SESSION_OK(mtl_frame_acquire(rx.get(), &f, MTL_MS(8000)));
        if (f) {
          SESSION_OK(mtl_frame_release(f));
        }
      }
    }
    Receiver receiver(rx, from);
    const Received got = receiver.Get(30);
    EXPECT_EQ(got.complete, 30);
    CheckRate(got, from);
    EXPECT_EQ(got.first >= kSecondSender, i % 2 == 1) << "of the other sender";
    EXPECT_EQ(got.last >= kSecondSender, i % 2 == 1) << "of the other sender";
  }
}

void SlowSender(const Stream& s) {
  constexpr int kFrames = 12;
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  Receiver receiver(rx, s);
  int next = 0;
  {
    /* until the link is there */
    Sender sender(tx, s);
    receiver.Get(3);
    sender.Stop();
    next = sender.sent();
  }
  receiver.ExpectQuiet();
  std::thread slow([&] {
    for (int i = 0; i < kFrames; i++) {
      st_usleep(static_cast<unsigned int>(i % 6 * 1e6 / s.rate));
      if (!SendOne(tx, s, next + i)) break;
    }
  });
  const Received got = receiver.Get(kFrames);
  slow.join();
  EXPECT_EQ(got.complete, kFrames);
  EXPECT_EQ(got.missing, 0);
}

void WakeFd(Stream s) {
  s.tx_wake_fd = eventfd(0, EFD_NONBLOCK);
  s.rx_wake_fd = eventfd(0, EFD_NONBLOCK);
  ASSERT_GT(s.tx_wake_fd, 0);
  ASSERT_GT(s.rx_wake_fd, 0);
  Loop({s}, 60);
  close(s.tx_wake_fd);
  close(s.rx_wake_fd);
}

static const std::vector<int> kAllBeforeAFree = {0, 1, 2, 3, 4};

/* The start of a programme that soon begins, and the length of its frames in ns. */
static uint64_t SoonStart(const Stream& s) {
  const st_fps fps = s.c.media == MTL_SESSION_ANC ? s.c.anc.fps : s.c.video.fps;
  return st_common_start(fps, mtl_ptp_read_time(st_test_ctx()->handle) + MTL_MS(150));
}
static uint64_t FrameTime(const Stream& s) {
  return s.MediaTime(s.step);
}
/* The number of the frame or sample that starts at this time. */
static uint64_t IndexAt(const Stream& s, uint64_t time) {
  if (s.c.media == MTL_SESSION_AUDIO)
    return st_sample_index_at(st30_get_sample_rate(s.c.audio.sampling), time);
  return st_frame_index_at(s.c.media == MTL_SESSION_ANC ? s.c.anc.fps : s.c.video.fps,
                           time);
}

static uint64_t Now() {
  return mtl_ptp_read_time(st_test_ctx()->handle);
}

/* When the frames arrive, after the moments at which they are due. */
class Arrivals {
 public:
  explicit Arrivals(const Stream& s) : s_(s) {
  }
  void Add(uint64_t due, int64_t number) {
    const uint64_t now = Now();
    waits_.push_back(static_cast<int64_t>(now - due));
    /* the packets of a picture are spread over most of its frame time */
    const bool spread =
        s_.c.media == MTL_SESSION_VIDEO || s_.c.media == MTL_SESSION_COMPRESSED;
    if (s_.c.delay_ns != MTL_DELAY_ANY) {
      EXPECT_GE(waits_.back(), spread ? FrameTime(s_) / 2.0 : 0.0)
          << s_.c.name << ", frame " << number << " is too early";
    }
  }
  /* Most of them come in time. With MTL_DELAY_ANY it is only known that a frame is due
   * soon. */
  void Check() {
    ASSERT_FALSE(waits_.empty());
    const auto median = waits_.begin() + static_cast<ptrdiff_t>(waits_.size() / 2);
    std::nth_element(waits_.begin(), median, waits_.end());
    const int64_t wait = *median;
    double limit = 1.5;
    if (s_.c.media == MTL_SESSION_ANC) limit = 0.5; /* one packet */
    if (s_.can_swap) limit = 2;                     /* the codec takes its time too */
    if (s_.c.delay_ns == MTL_DELAY_ANY) limit = 5;
    info("%s: the median frame came %.2f ms after it was due\n", s_.c.name,
         static_cast<double>(wait) / NS_PER_MS);
    EXPECT_LT(wait, limit * FrameTime(s_)) << s_.c.name;
  }

 private:
  const Stream& s_;
  std::vector<int64_t> waits_;
};

/* The margin is not longer than MTL had the frame before it was due. The first packet of
 * a picture leaves up to 1.7 ms after the start of the frame. */
static void CheckMargin(const Result& r, uint64_t due) {
  EXPECT_LE(r.margin_ns, static_cast<int64_t>(due - r.submitted + MTL_MS(2)));
}

void MediaTimes(std::vector<Stream> streams, uint64_t delay_ns) {
  constexpr int kFrames = 25;
  /* in frames, but AUDIO in samples: half of one more is the next number */
  static const double kJitter[] = {0, 0.3, 0.1, -0.49, 0.37, -0.14, 0, 0.44};
  const bool any = delay_ns == MTL_DELAY_ANY;
  std::vector<Session> rx, tx;
  for (Stream& s : streams) {
    s.timed = true;
    s.c.delay_ns = delay_ns;
    s.c.frame_count = 8; /* so the sender is early enough, also on a busy computer */
    rx.emplace_back(s, MTL_SESSION_RX);
    tx.emplace_back(s, MTL_SESSION_TX);
    ASSERT_TRUE(rx.back() && tx.back());
  }
  const uint64_t start = SoonStart(streams[0]) - (any ? MTL_MS(3600000) : 0);
  const uint64_t begin = Now();

  std::vector<std::unique_ptr<Sender>> senders;
  std::vector<std::thread> receivers;
  std::vector<std::map<int64_t, uint32_t>> rtp(streams.size());
  for (size_t i = 0; i < streams.size(); i++) {
    const Stream& s = streams[i];
    const uint64_t first = IndexAt(s, start);
    senders.push_back(std::make_unique<Sender>(tx[i], s, 0, [&s, i, first](int n) {
      const double jitter = kJitter[(n + i) % 8];
      return s.MediaTime(first + uint64_t{s.step} * n) +
             static_cast<int64_t>(jitter * static_cast<double>(FrameTime(s)) / s.step);
    }));
    receivers.emplace_back([&, i, first] {
      const Stream& stream = streams[i];
      Arrivals arrivals(stream);
      Receiver r(rx[i], stream);
      r.on_frame = [&](const mtl_frame* f, int64_t n) {
        const uint64_t index = first + uint64_t{stream.step} * n;
        rtp[i][n] = f->rtp_timestamp;
        EXPECT_EQ(stream.MediaIndex(f), index) << stream.c.name << ", frame " << n;
        arrivals.Add(
            any ? begin + n * FrameTime(stream) : stream.MediaTime(index) + delay_ns, n);
      };
      EXPECT_EQ(r.Get(kFrames).complete, kFrames);
      arrivals.Check();
    });
  }
  for (auto& r : receivers) r.join();

  for (size_t i = 0; i < streams.size(); i++) {
    const Stream& s = streams[i];
    SCOPED_TRACE(s.c.name);
    const uint64_t first = IndexAt(s, start);
    const Results results = senders[i]->Finish();
    EXPECT_GE(results.size(), static_cast<size_t>(kFrames));
    for (const auto& [n, result] : results) {
      EXPECT_EQ(result.cause, MTL_CAUSE_NONE) << n;
      EXPECT_EQ(result.media_index, first + uint64_t{s.step} * n) << n;
      EXPECT_TRUE(any ? !result.margin_ns : result.margin_ns > 0) << result.margin_ns;
      if (!any) CheckMargin(result, s.MediaTime(result.media_index) + delay_ns);
    }
    EXPECT_EQ(tx[i].Status().frames_ok, results.size());
    /* captions and pictures of one moment have the same RTP time */
    for (const auto& [n, ticks] : rtp[i])
      if (s.c.media != MTL_SESSION_AUDIO && rtp[0].count(n)) {
        EXPECT_EQ(ticks, rtp[0][n]) << n;
      }
  }
}

void MediaTime(const Stream& s) {
  MediaTimes({s}, FrameTime(s));
  MediaTimes({s}, MTL_DELAY_ANY);

  Session tx(s, MTL_SESSION_TX);
  mtl_frame* f = nullptr;
  SESSION_OK(mtl_frame_acquire(tx.get(), &f, MTL_MS(1000)));
  ASSERT_NE(f, nullptr);
  EXPECT_EQ(mtl_frame_submit(tx.get(), f, Now() + MTL_MS(1100)), -ERANGE);
  /* the frame is still ours */
  SESSION_OK(mtl_frame_submit(tx.get(), f, 0));
  SESSION_OK(mtl_frame_release(f));
}

void LateFrames(Stream s) {
  s.timed = true;
  s.c.delay_ns = FrameTime(s);
  s.c.frame_count = 8;
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  const auto right = [](int64_t n) {
    return n % 10 == 4   ? MTL_CAUSE_LATE
           : n % 10 == 7 ? MTL_CAUSE_SAME_TIME
                         : MTL_CAUSE_NONE;
  };
  const uint64_t first = IndexAt(s, SoonStart(s));
  const auto index = [&](int64_t n) {
    const int back = right(n) == MTL_CAUSE_LATE ? 50 : right(n) == MTL_CAUSE_NONE ? 0 : 1;
    return first + uint64_t{s.step} * n - uint64_t{s.step} * back;
  };
  Sender sender(tx, s, 0, [&](int n) { return s.MediaTime(index(n)); });
  Receiver receiver(rx, s);
  Arrivals arrivals(s);
  receiver.on_frame = [&](const mtl_frame* f, int64_t n) {
    EXPECT_EQ(right(n), MTL_CAUSE_NONE) << "frame " << n << " was sent";
    EXPECT_EQ(s.MediaIndex(f), index(n)) << n;
    arrivals.Add(s.MediaTime(index(n)) + s.c.delay_ns, n);
  };
  EXPECT_EQ(receiver.Get(24).complete, 24);
  arrivals.Check();

  std::map<mtl_cause, uint64_t> causes;
  for (const auto& [n, result] : sender.Finish()) {
    EXPECT_EQ(result.cause, right(n)) << n;
    EXPECT_EQ(result.media_index, index(n)) << n;
    EXPECT_EQ(result.margin_ns < 0, right(n) == MTL_CAUSE_LATE) << result.margin_ns;
    CheckMargin(result, s.MediaTime(index(n)) + s.c.delay_ns);
    causes[result.cause]++;
  }
  const mtl_session_status status = tx.Status();
  EXPECT_GE(causes[MTL_CAUSE_LATE], 2u);
  EXPECT_EQ(status.frames_total, sender.sent());
  EXPECT_EQ(status.frames_lost[MTL_CAUSE_LATE], causes[MTL_CAUSE_LATE]);
  EXPECT_EQ(status.frames_lost[MTL_CAUSE_SAME_TIME], causes[MTL_CAUSE_SAME_TIME]);
}

/* The numbers of the frames that arrive, if the sender is freed after the last one. */
static std::vector<int> FramesAfterAFree(const Stream& s) {
  Stream rx_stream = s;
  /* one for each frame, as the test reads them only after the free */
  rx_stream.c.frame_count = 8;
  /* a new receiver each time: audio is cut into frames from its first packet on */
  Session rx(rx_stream, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  for (int n : kAllBeforeAFree)
    if (!SendOne(tx, s, n)) return {};
  tx.Free(2000);
  std::vector<int> got;
  mtl_frame* f = nullptr;
  while (!mtl_frame_acquire(rx.get(), &f, MTL_MS(400))) {
    got.push_back(s.content->Read(f));
    SESSION_OK(mtl_frame_release(f));
  }
  return got;
}

void FreeWaitsForTheFrames(const Stream& s) {
  /* It is there all the time, so the link of a network card stays up. */
  Stream other = s;
  other.c.leg[0].udp_port = NextUdpPort();
  Session rx(other, MTL_SESSION_RX);
  Session tx(other, MTL_SESSION_TX);
  Sender sender(tx, other);
  Receiver(rx, other).Get(3);
  sender.Stop();

  for (int round = 0; round < 5; round++) {
    SCOPED_TRACE("round " + std::to_string(round));
    EXPECT_EQ(FramesAfterAFree(s), kAllBeforeAFree);
  }
}

void TwoLegs(Stream s) {
  constexpr int kFrames = 60;
  const auto* ctx = st_test_ctx();
  if (!mtl_test::is_kernel_loopback(ctx) || !strcmp(ctx->para.port[0], ctx->para.port[1]))
    MTL_TEST_REQUIRE_PORTS(ctx, 4);
  s.two_legs = true;
  s.multicast = !mtl_test::is_kernel_loopback(ctx);
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  ASSERT_TRUE(rx && tx);
  Receiver receiver(rx, s);
  Sender sender(tx, s);
  receiver.Get(10); /* the links can start one after the other */
  auto packets = [&rx](int leg) { return rx.Status().leg[leg].pkts; };
  uint64_t before[] = {packets(0), packets(1)};
  const Received got = receiver.Get(kFrames);
  EXPECT_EQ(got.complete, kFrames);
  EXPECT_LE(got.missing, kFrames / 10);
  auto same = [](uint64_t a, uint64_t b) {
    EXPECT_GE(std::min(a, b), static_cast<uint64_t>(kFrames) * 8 / 10);
    EXPECT_GE(static_cast<double>(std::min(a, b)), 0.8 * std::max(a, b));
  };
  same(packets(0) - before[0], packets(1) - before[1]);
  for (const Session* side : {&tx, &rx}) {
    const mtl_session_status status = side->Status();
    same(status.leg[0].pkts, status.leg[1].pkts);
    same(status.leg[0].bytes, status.leg[1].bytes);
  }

  /* each leg alone carries all: the other one goes to a port where nobody listens */
  const uint16_t nowhere = NextUdpPort();
  for (int lost = 0; lost < 2; lost++) {
    mtl_session_config c = s.Config(MTL_SESSION_TX);
    c.leg[lost].udp_port = nowhere;
    tx.Update(c);
    receiver.Get(10); /* the frames from before the update */
    SCOPED_TRACE("without leg " + std::to_string(lost));
    before[lost] = packets(lost);
    const Received one = receiver.Get(20);
    EXPECT_EQ(one.complete, 20);
    EXPECT_LE(one.missing, 2);
    EXPECT_EQ(packets(lost), before[lost]);
  }
}

void SecondFieldAfterARelease(const Stream& s) {
  constexpr int kFrames = 30;
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  std::atomic<bool> stop{false};
  std::thread sender([&] {
    for (int n = 0; !stop && SendOne(tx, s, n); n++) {
      if (n % 3) continue;
      mtl_frame* f = nullptr;
      SESSION_OK(mtl_frame_acquire(tx.get(), &f, MTL_MS(1000)));
      if (!f) break;
      SESSION_OK(mtl_frame_release(f));
    }
  });
  const Received got = Receiver(rx, s).Get(kFrames);
  stop = true;
  sender.join();
  EXPECT_EQ(got.complete, kFrames);
}

/* The relay loses one packet of each fifth frame, never the first one, which names the
 * frame. The RTP time of audio changes with each packet, and a frame has 10 of them. */
void IncompleteFrames(const Stream& stream) {
  constexpr int kFrames = 50;
  const bool audio = stream.c.media == MTL_SESSION_AUDIO;
  for (uint32_t flags : {0u, MTL_SESSION_FLAG_INCOMPLETE}) {
    SCOPED_TRACE(flags ? "with INCOMPLETE" : "without INCOMPLETE");
    Stream s = stream;
    s.c.leg[0].udp_port = NextUdpPort();
    s.rx_flags = flags;
    Relay relay(&s, [audio](int frame, int pkt, uint8_t* /*rtp*/) {
      return audio ? frame % 50 != 25 : frame % 5 != 2 || pkt != 20;
    });
    Session rx(s, MTL_SESSION_RX);
    Session tx(s, MTL_SESSION_TX);
    Sender sender(tx, s);
    const Received got = Receiver(rx, s).Get(kFrames);
    EXPECT_GE(relay.lost(), 5);
    if (flags) {
      EXPECT_GE(got.incomplete, 9);
      EXPECT_LE(got.incomplete, 12);
      EXPECT_EQ(got.unknown_cause, 0);
      EXPECT_EQ(got.missing, 0);
      EXPECT_EQ(rx.Status().frames_damaged, got.incomplete);
      EXPECT_GE(rx.Status().pkts_unrecovered, got.incomplete);
      EXPECT_LE(rx.Status().pkts_unrecovered, relay.lost());
      EXPECT_LE(rx.Status().leg[0].pkts_missing, relay.lost());
    } else {
      EXPECT_EQ(got.complete, kFrames);
      EXPECT_GE(got.missing, 9);
      EXPECT_LE(got.missing, 15);
      EXPECT_GE(rx.Status().frames_lost[MTL_CAUSE_PACKET_LOSS], got.missing);
      EXPECT_LE(rx.Status().frames_lost[MTL_CAUSE_PACKET_LOSS], relay.lost());
    }
  }
}

void Retransmit(const Stream& stream) {
  constexpr int kFrames = 50;
  Stream s = stream;
  s.c.flags = MTL_SESSION_FLAG_RETRANSMIT;
  int count = 0;
  Relay relay(&s, [&count](int /*frame*/, int /*pkt*/, uint8_t* /*rtp*/) {
    return ++count % 50 != 0;
  });
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  Sender sender(tx, s);
  const Received got = Receiver(rx, s).Get(kFrames);
  info("%s, lost %d, asked %d times, sent %d again, %d frames missing\n", __func__,
       relay.lost(), relay.requests(), relay.sent_again(), got.missing);
  EXPECT_EQ(got.complete, kFrames);
  EXPECT_LE(got.missing, kFrames / 10);
  EXPECT_GE(relay.lost(), kFrames);
  EXPECT_GT(relay.requests(), 0);
  EXPECT_GE(relay.sent_again(), relay.lost() * 9 / 10);
}

}  // namespace session_test
