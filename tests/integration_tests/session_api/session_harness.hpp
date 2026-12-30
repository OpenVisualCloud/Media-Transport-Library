/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* One harness for the four media of mtl_session.h. A Stream says what both sides agree on
 * and what frame n contains, a Sender sends the frames 0, 1, 2..., and a Receiver checks
 * each byte of each frame and finds out its number. */

#pragma once

#include <mtl/experimental/mtl_session.h>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.hpp"

namespace session_test {

/* The content of a stream repeats after so many frames. */
constexpr int kNumbers = 1000;
/* A test that must tell two senders apart starts the second one at this number. */
constexpr int kSecondSender = 500;

/* A call that must succeed. The text of mtl_last_error() is the reason if it does not. */
#define SESSION_OK(call) EXPECT_EQ((call), 0) << mtl_last_error()

/* What frame n contains. */
class Content {
 public:
  virtual ~Content() = default;
  /* TX: write frame n, and set what the submit needs. */
  virtual void Write(mtl_frame* f, int n) const = 0;
  /* RX: the number of the frame, below numbers(), or -1 if its content is wrong. If the
   * frame is damaged, the bytes of one packet may be wrong, as a Relay loses only one. */
  virtual int Read(const mtl_frame* f, bool damaged = false) const = 0;
  virtual int numbers() const {
    return kNumbers;
  }
};

struct Stream {
  mtl_session_config c = {};
  std::shared_ptr<const Content> content;
  /* flags of RX only */
  uint32_t rx_flags = 0;
  /* frames each second */
  double rate = 0;
  /* The numbers of the frames since 1970, mtl_frame.media_index: of ANC too, but there
   * the test makes it from the time. AUDIO counts samples: `step` from frame to frame. */
  uint32_t step = 1;
  /* The test gives the frames their times. Else AUDIO starts at whole packet times. */
  bool timed = false;
  uint64_t MediaIndex(const mtl_frame* f) const;
  uint64_t MediaTime(uint64_t index) const;
  /* before the 32 bits of the packet */
  uint64_t RtpTime(uint64_t index) const;
  /* a codec plugin of st22p can swap two frames */
  bool can_swap = false;
  /* unicast, as most tests, or to the test group of the first port */
  bool multicast = false;
  /* ST 2022-7: TX on the first two ports, RX on the next two. Kernel sockets can do with
   * two ports of different names, as each port reaches itself. */
  bool two_legs = false;
  /* RX listens here, if it is not where TX sends to: a Relay is between them */
  uint16_t rx_udp_port = 0;
  /* eventfds: then the side waits with poll(), not in mtl_frame_acquire() */
  int tx_wake_fd = 0;
  int rx_wake_fd = 0;

  mtl_session_config Config(mtl_session_dir dir) const;
};

/* The streams of the tests, each with a UDP port of its own. */
Stream Video(st_frame_fmt frame_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10,
             st20_fmt wire_fmt = ST20_FMT_YUV_422_10BIT, uint32_t width = 640,
             uint32_t height = 360, st_fps fps = ST_FPS_P50, bool interlaced = false,
             size_t linesize = 0);
/* The size of a frame changes from frame to frame, up to codestream_size. */
Stream Compressed(size_t codestream_size = 100000, st22_codec codec = ST22_CODEC_JPEGXS,
                  uint32_t width = 1920, uint32_t height = 1080, st_fps fps = ST_FPS_P50,
                  bool interlaced = false);
/* The same with pixels in memory: only for a test that has a CodecPlugin. */
Stream CompressedPixels(size_t codestream_size, st22_codec codec = ST22_CODEC_JPEGXS,
                        st_frame_fmt fmt = ST_FRAME_FMT_YUV422PLANAR10LE,
                        uint32_t width = 1920, uint32_t height = 1080,
                        st_fps fps = ST_FPS_P50, bool interlaced = false);
/* `numbers`: after how many frames the content repeats. */
Stream Audio(st30_fmt fmt = ST30_FMT_PCM16, uint16_t channels = 2,
             st30_sampling sampling = ST30_SAMPLING_48K,
             st30_ptime ptime = ST30_PTIME_1MS, int numbers = kNumbers,
             int frame_ms = 10);
/* Frame n has 1 to 5 packets of data. */
Stream Anc(st_fps fps = ST_FPS_P59_94, bool interlaced = false);

/* Each session and Relay has its own, so no late packet of another test arrives. The
 * first one depends on the process, and ports in use are left out: two runs on one host
 * do not disturb each other. */
uint16_t NextUdpPort();
/* The bits each second of the streams, for MTL_TEST_REQUIRE_LINK_BPS(). */
uint64_t LinkBps(const std::vector<Stream>& streams);

/* A session that the test must be able to create, and to free without an error. */
class Session {
 public:
  explicit Session(const mtl_session_config& c);
  /* of a handle that mtl_session_create() gave for c */
  Session(mtl_session_handle h, const mtl_session_config& c);
  Session(const Stream& s, mtl_session_dir dir) : Session(s.Config(dir)) {
  }
  ~Session() {
    Free();
  }
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  Session(Session&& o) noexcept;

  mtl_session_handle get() const {
    return h_;
  }
  explicit operator bool() const {
    return h_ != nullptr;
  }
  /* TX: all frames must come back in time. Only a network card may keep the last one of
   * VIDEO and COMPRESSED, as mtl_session_free() says. So there the free does not wait
   * long, and the last frames of a test can be lost. */
  void Free();
  void Free(int timeout_ms);
  void Update(const mtl_session_config& c);
  mtl_session_info Info() const;
  /* Fails if the numbers of the frames do not add up. */
  mtl_session_status Status() const;

 private:
  mtl_session_handle h_ = nullptr;
  bool may_keep_a_frame_ = false;
};

/* What became of a sent frame. */
struct Result {
  uint64_t submitted; /* when, as TAI */
  bool told;          /* MTL has said the rest */
  mtl_cause cause;
  uint64_t media_index;
  int64_t margin_ns;
};
using Results = std::map<int, Result>;

/* Acquire, write, submit and release frame n. False, and a failure, if a call fails. The
 * result is that of the frame that was in the same memory before. */
bool SendOne(const Session& tx, const Stream& s, int n, uint64_t media_time = 0,
             Results* results = nullptr);

/* A thread that sends without a pause until it is stopped. */
class Sender {
 public:
  using Times = std::function<uint64_t(int n)>;
  Sender(const Session& tx, const Stream& s, int first = 0, const Times& time = nullptr);
  ~Sender() {
    Stop();
  }
  Sender(const Sender&) = delete;
  Sender& operator=(const Sender&) = delete;
  void Stop();
  int sent() const {
    return sent_.load();
  }
  /* Stops, and waits for the results of all frames, which MTL tells only once. A network
   * card keeps the last one of VIDEO and COMPRESSED, so it can be missing. */
  Results Finish();

 private:
  const Session& tx_;
  Results results_;
  std::atomic<bool> stop_{false};
  std::atomic<int> sent_{0};
  std::thread thread_;
};

/* What a receiver got. */
struct Received {
  int complete = 0;   /* with the right content */
  int incomplete = 0; /* with a cause, and only wrong where packets are missing */
  int wrong = 0;      /* with the wrong content, or a field of mtl_frame is wrong */
  int missing = 0;    /* between the first and the last one */
  int first = -1, last = -1;
  int unknown_cause = 0; /* of the incomplete ones */
  int in_step = 0;       /* frames that are one frame time after the one before, in RTP */
  uint64_t drops = 0; /* packets that the kernel dropped, as MTL did not read in time */
  double rate = 0;    /* frames each second */
  uint64_t longest_wait_ns = 0; /* from one frame to the next */
};

class Receiver {
 public:
  Receiver(const Session& rx, const Stream& s);
  /* The next `count` frames. Fails if one of them takes longer than 8 s. */
  Received Get(int count);
  /* No frame comes any more. Those that were under way may, for at most 1 s. */
  void ExpectQuiet();
  /* called with each complete frame and its number, for the checks of one test */
  using OnFrame = std::function<void(const mtl_frame*, int64_t number)>;
  OnFrame on_frame;

 private:
  bool Acquire(mtl_frame** f, int timeout_ms);
  void Check(const mtl_frame* f, Received* r);

  const Session& rx_;
  const Stream& s_;
  int64_t last_ = -1; /* the number of the last frame, counted on after kNumbers */
  std::set<int64_t> seen_;
  size_t buffer_size_ = 0;
  uint64_t last_index_ = 0; /* mtl_frame.media_index */
};

/* At least the part `least` of the frames must have arrived, two of them one frame time
 * apart in RTP, with no long pause, and at this part of the rate. Other load on the CPUs
 * makes kernel:lo slow and lets the kernel drop packets. So on kernel:lo a tenth of the
 * rate is enough, and after a drop a tenth of the frames, with any step and pause. */
void CheckRate(const Received& r, const Stream& s, double least = 0.9);

/* `count` frames of each stream at the same time: the content of each frame, CheckRate(),
 * and that mtl_session_get_status() of both sides says the same. */
void Loop(const std::vector<Stream>& streams, int count, double least = 0.9,
          const Receiver::OnFrame& on_frame = nullptr,
          std::vector<Received>* received = nullptr);

/* A wire that damages packets on purpose, between TX and RX of a stream on kernel:lo. It
 * also takes the requests of the receiver back to the sender. mtl_session.h has no way to
 * simulate a loss, so this is only for kernel sockets. */
class Relay {
 public:
  /* Called for each new packet with the number of its frame, from 0, and its number in
   * the frame. It can change the packet. False: the packet is lost. A packet that comes
   * again after a request always passes. */
  using Wire = std::function<bool(int frame, int pkt, uint8_t* rtp)>;
  Relay(Stream* s, Wire wire);
  ~Relay();
  Relay(const Relay&) = delete;
  Relay& operator=(const Relay&) = delete;
  int lost() const {
    return lost_.load();
  }
  int requests() const {
    return requests_.load();
  }
  int sent_again() const {
    return again_.load();
  }

 private:
  void Run(const Wire& wire);

  int data_ = -1, back_ = -1;
  uint16_t tx_port_ = 0, rx_port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<int> lost_{0}, requests_{0}, again_{0};
  std::thread thread_;
};

/* Skips on a network card: only a Relay can lose packets. No feature of a card, so it is
 * no MTL_TEST_NA(). The kernel_lo setup of --nic runs these cases. */
#define SESSION_REQUIRE_RELAY()                                             \
  do {                                                                      \
    if (!mtl_test::is_kernel_loopback(st_test_ctx()))                       \
      GTEST_SKIP() << "needs kernel:lo: the test loses packets on the way"; \
  } while (0)

/* The faults of a plugin below. */
struct PluginFaults {
  int fail_interval = 0;    /* each n-th frame fails, and its output is rubbish */
  int timeout_interval = 0; /* each n-th frame takes timeout_ms longer */
  int timeout_ms = 0;
  bool change_size = false; /* the encoder makes each frame shorter by another size */
  bool block_get = false;   /* the plugin waits in the library, not for a callback */
};

/* A codec that keeps the first bytes of the picture, for CompressedPixels(). */
class CodecPlugin {
 public:
  /* The bytes that the codestream of this received frame had. */
  static size_t CodestreamSize(const mtl_frame* f);
  explicit CodecPlugin(const PluginFaults& faults = {});
  ~CodecPlugin();
  CodecPlugin(const CodecPlugin&) = delete;
  CodecPlugin& operator=(const CodecPlugin&) = delete;

 private:
  mtl_test::ScopedPluginFaults faults_;
  st22_encoder_dev_handle encoder_ = nullptr;
  st22_decoder_dev_handle decoder_ = nullptr;
};

/* A converter between planar 4:2:2 and the network that calls that of the library. */
class ConverterPlugin {
 public:
  explicit ConverterPlugin(const PluginFaults& faults = {});
  ~ConverterPlugin();
  ConverterPlugin(const ConverterPlugin&) = delete;
  ConverterPlugin& operator=(const ConverterPlugin&) = delete;
  /* frames that it converted */
  static int frames();

 private:
  mtl_test::ScopedPluginFaults faults_;
  st20_converter_dev_handle converter_ = nullptr;
};

/* The sessions of mtl_session.h take the first plugin that fits. So the ones of the old
 * tests, which copy only a digest, and those of kahawai.json are away meanwhile. */
class SessionTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite();
  static void TearDownTestSuite();
  void SetUp() override;
  /* No session is left. */
  void TearDown() override;
};

/* ---- the cases that each media has ---- */

/* A mistake in a configuration: create returns `error` and names `field`. */
struct Mistake {
  const char* field;
  int error;
  std::function<void(mtl_session_config&)> make;
};

void CreateAndFree(const Stream& s);
void MostSessions(const Stream& s);
void WrongSettings(const Stream& s, const std::vector<Mistake>& of_media);
void FramesAndInfo(Stream s, size_t buffer_size);
void ReleaseWithoutSubmit(const Stream& s);
void PayloadTypeAndSsrc(const Stream& s);
void UpdateDestination(Stream s);
void UpdateSource(const Stream& first, Stream second);
void SlowSender(const Stream& s);
void WakeFd(Stream s);
/* One programme: frame n of each stream gets the media time of its number, counted from a
 * common start, and as a camera a bit too early or too late. It must arrive with exactly
 * this number, not before its time plus delay_ns, and at least one soon after it. */
void MediaTimes(std::vector<Stream> streams, uint64_t delay_ns);
/* One stream: with a delay, then with MTL_DELAY_ANY and times of an hour ago. */
void MediaTime(const Stream& s);
void LateFrames(Stream s);
void FreeWaitsForTheFrames(const Stream& s);
void TwoLegs(Stream s);
/* Of an interlaced stream. MTL guesses the next field, wrong after a frame that was not
 * sent, so the one of the submit must count. */
void SecondFieldAfterARelease(const Stream& s);
/* Only for kernel:lo, see SESSION_REQUIRE_RELAY(). */
void IncompleteFrames(const Stream& s);
void Retransmit(const Stream& s);

#define SESSION_CASE(suite, name, api, feature, checks, summary, call)                \
  MTL_MARK(suite, name, "mtl_session," api, "SESSION_API," feature, checks, summary); \
  TEST_F(suite, name) {                                                               \
    call;                                                                             \
  }

/* `make` gives a new Stream each time. The mistakes and the size of a frame differ. */
#define SESSION_COMMON_CASES(suite, api, make, buffer_size, mistakes)                    \
  SESSION_CASE(suite, create_and_free, api, "BASE", "lifecycle,api_contract",            \
               "Create and free TX and RX sessions in batches of 2 and 3 and check the " \
               "session and scheduler counts, and that a held frame blocks the free.",   \
               session_test::CreateAndFree(make))                                        \
  SESSION_CASE(suite, most_sessions, api, "BASE", "lifecycle,api_contract",              \
               "Create up to 16 TX and 16 RX sessions, free all, and create one more.",  \
               session_test::MostSessions(make))                                         \
  SESSION_CASE(suite, wrong_settings, api, "BASE", "negative,api_contract",              \
               "Reject each wrong field with its error code and its name in "            \
               "mtl_last_error(), and leave no session behind.",                         \
               session_test::WrongSettings(make, mistakes))                              \
  SESSION_CASE(suite, frames_and_info, api, "BASE", "api_contract",                      \
               "Hold all 5 frames of a TX session: each has its own memory and index, "  \
               "and mtl_session_get_info() tells their size.",                           \
               session_test::FramesAndInfo(make, buffer_size))                           \
  SESSION_CASE(suite, release_without_submit, api, "BASE",                               \
               "negative,lifecycle,integrity",                                           \
               "Release more TX and RX frames than a session has, refuse a second "      \
               "release, and check that no TX frame without a submit is sent.",          \
               session_test::ReleaseWithoutSubmit(make))                                 \
  SESSION_CASE(suite, payload_type_and_ssrc, api, "BASE", "api_contract,integrity",      \
               "Receive with the right or any payload type and SSRC, and nothing with "  \
               "a wrong one.",                                                           \
               session_test::PayloadTypeAndSsrc(make))                                   \
  SESSION_CASE(suite, update_destination, api, "UPDATE_DESTINATION,UPDATE_SOURCE",       \
               "integrity,api_contract",                                                 \
               "Move TX from unicast to multicast, check that RX gets nothing, move RX " \
               "too, check each frame and the rate, and move both back.",                \
               session_test::UpdateDestination(make))                                    \
  SESSION_CASE(                                                                          \
      suite, update_source, api, "UPDATE_SOURCE", "integrity,api_contract",              \
      "Move RX between a unicast and a multicast sender and check the rate and "         \
      "that the frames are those of the right one.",                                     \
      session_test::UpdateSource(make, make))                                            \
  SESSION_CASE(suite, wake_fd, api, "WAKE_FD", "integrity,fps,api_contract",             \
               "Send and receive with poll() on a wake_fd and acquire without a "        \
               "timeout, and check each frame and the rate.",                            \
               session_test::WakeFd(make))                                               \
  SESSION_CASE(suite, media_time, api, "USER_PACING,USER_TIMESTAMP",                     \
               "integrity,pacing,timing,stats",                                          \
               "Give each frame a media time with jitter: it arrives with the exact "    \
               "number and RTP time, not before its delay. Then the same with "          \
               "MTL_DELAY_ANY and old times. Refuse a time too far ahead.",              \
               session_test::MediaTime(make))                                            \
  SESSION_CASE(suite, late_frames, api, "USER_PACING,DROP_WHEN_LATE",                    \
               "integrity,timing,stats",                                                 \
               "Send frames that are late, or have the time of the last one: they do "   \
               "not arrive, their cause and the status say why, and the next is on "     \
               "time.",                                                                  \
               session_test::LateFrames(make))                                           \
  SESSION_CASE(suite, free_waits_for_the_frames, api, "BASE", "integrity,lifecycle",     \
               "Send 5 frames, free the sender at once, and check that each of them "    \
               "arrives. Repeat it 5 times.",                                            \
               session_test::FreeWaitsForTheFrames(make))                                \
  MTL_NEEDS(suite, two_legs, "cross_pf_quad");                                           \
  SESSION_CASE(suite, two_legs, api, "REDUNDANT", "integrity,wire_counters",             \
               "Send on two ports, receive on two others, and check each frame and "     \
               "the packets of each leg, then with only one leg and only the other.",    \
               session_test::TwoLegs(make))

/* Not for audio: its receiver cuts the samples into frames at a fixed grid of RTP times,
 * so a pause of the sender is a gap in a frame. */
#define SESSION_SLOW_SENDER_CASE(suite, api, make)                                    \
  SESSION_CASE(suite, slow_sender, api, "BASE", "integrity,timing",                   \
               "Submit frames with pauses of up to 5 frame times: each one arrives.", \
               session_test::SlowSender(make))

}  // namespace session_test
