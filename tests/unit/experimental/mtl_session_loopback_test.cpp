/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * mtl_session.h with a real MTL on kernel:lo: no root and no network card, but huge
 * pages.
 *
 *   ./SessionLoopbackTest              MTL from mtl_open()
 *   ./SessionLoopbackTest --mtl_init   MTL from mtl_init()
 *
 * The environment variable MTL_PORTS names other ports. Two are needed for two legs.
 */

#include <arpa/inet.h>
#include <dlfcn.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <net/if.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "experimental/mtl_session.h"
#include "st30_pipeline_api.h"
#include "st40_pipeline_api.h"
#include "st_pipeline_api.h"

using ::testing::HasSubstr;

/* What a test can do to the kernel without root: MTL finds these before those of libc. */
std::atomic<const char*> g_link_down{nullptr}; /* an interface */
std::atomic<int> g_no_route{0};                /* a UDP port, or -1 for all of them */

template <typename F>
F Libc(const char* name) {
  return reinterpret_cast<F>(dlsym(RTLD_NEXT, name));
}

bool NoRoute(const void* to) {
  int port = g_no_route;
  if (!port || !to) return false;
  if (port > 0 && ntohs(static_cast<const sockaddr_in*>(to)->sin_port) != port)
    return false;
  errno = ENETUNREACH;
  return true;
}

extern "C" int ioctl(int fd, unsigned long request, ...) noexcept {
  static auto real = Libc<int (*)(int, unsigned long, void*)>("ioctl");
  va_list args;
  va_start(args, request);
  void* arg = va_arg(args, void*);
  va_end(args);
  int ret = real(fd, request, arg);
  const char* down = g_link_down;
  auto* ifr = static_cast<ifreq*>(arg);
  if (request == SIOCGIFFLAGS && down && !strcmp(down, ifr->ifr_name))
    ifr->ifr_flags &= ~(IFF_UP | IFF_RUNNING);
  return ret;
}

extern "C" ssize_t sendto(int fd, const void* data, size_t len, int flags,
                          const sockaddr* to, socklen_t to_len) {
  static auto real = Libc<decltype(&sendto)>("sendto");
  return NoRoute(to) ? -1 : real(fd, data, len, flags, to, to_len);
}

extern "C" ssize_t sendmsg(int fd, const msghdr* msg, int flags) {
  static auto real = Libc<decltype(&sendmsg)>("sendmsg");
  return NoRoute(msg->msg_name) ? -1 : real(fd, msg, flags);
}

namespace {

const mtl_rate kRate = {50, 1};

mtl_handle g_mt;
bool g_old; /* MTL is from mtl_init() */
std::vector<std::string> g_ports;

bool PortIsFree(uint16_t port) {
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  int ret = bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
  close(fd);
  return ret == 0;
}

/* Each session has its own port, so that no late packet of another one arrives, and not
 * one of another run of this program on the same host. */
uint16_t NextPort() {
  static uint16_t port = 41000 + getpid() % 50 * 200;
  do port += 10;
  while (!PortIsFree(port));
  return port;
}

void Sleep(int ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

/* ---- the content: the number of the frame, then values that depend on it ---- */

uint16_t Value(uint32_t number, size_t i) {
  return i ? size_t{number} * 31 + i * 7 : number;
}

void Fill(void* addr, size_t bytes, uint32_t number, uint16_t mask) {
  uint16_t* p = static_cast<uint16_t*>(addr);
  for (size_t i = 0; i < bytes / 2; i++) p[i] = Value(number, i) & mask;
}

/* The number of the frame, or -1 if another value is wrong. */
int Number(const void* addr, size_t bytes, uint16_t mask) {
  const uint16_t* p = static_cast<const uint16_t*>(addr);
  for (size_t i = 0; i < bytes / 2; i++)
    if (p[i] != (Value(p[0], i) & mask)) return -1;
  return p[0];
}

/* ---- one kind of stream ---- */

struct Stream {
  mtl_session_config c = {};
  uint16_t mask = 0xffff; /* of the values that the format can carry */
  /* RX: the number of the frame, if it is not that of Fill() */
  std::function<int(const mtl_frame*)> number;
  /* of what is not in addr[0]: called after Fill() and after Number() */
  std::function<void(mtl_frame*, uint32_t)> fill = [](mtl_frame*, uint32_t) {};
  std::function<void(const mtl_frame*, uint32_t)> check = [](const mtl_frame*, uint32_t) {
  };
};

mtl_session_config With(const Stream& stream, mtl_session_dir dir) {
  mtl_session_config c = stream.c;
  c.dir = dir;
  return c;
}

Stream Common(mtl_session_media media) {
  Stream s;
  s.c.size = sizeof(s.c);
  s.c.media = media;
  s.c.name = "loopback";
  s.c.leg[0].ip = "127.0.0.1";
  s.c.leg[0].udp_port = NextPort();
  return s;
}

Stream Video() {
  Stream s = Common(MTL_SESSION_VIDEO);
  s.c.video.width = 640;
  s.c.video.height = 360;
  s.c.video.fps = kRate;
  s.c.video.frame_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  s.c.video.wire_fmt = ST20_FMT_YUV_422_10BIT;
  return s;
}

/* Frame n has another size than the one before. */
Stream Compressed() {
  Stream s = Video();
  s.c.media = MTL_SESSION_COMPRESSED;
  s.c.video.frame_fmt = ST_FRAME_FMT_JPEGXS_CODESTREAM;
  s.c.codec.codestream_size = 100000;
  s.fill = [](mtl_frame* f, uint32_t n) {
    EXPECT_EQ(f->data_size, 100000u);
    f->data_size -= n % 10 * size_t{1000};
  };
  s.check = [](const mtl_frame* f, uint32_t n) {
    EXPECT_EQ(f->data_size, 100000 - n % 10 * 1000);
  };
  return s;
}

Stream Audio() {
  Stream s = Common(MTL_SESSION_AUDIO);
  s.c.audio.fmt = MTL_AUDIO_PCM16;
  s.c.audio.channels = 2;
  return s;
}

/* Frame n has n % 4 packets of data. */
Stream Anc() {
  Stream s = Common(MTL_SESSION_ANC);
  s.c.anc.fps = kRate;
  s.fill = [](mtl_frame* f, uint32_t n) {
    auto* p = static_cast<uint8_t*>(f->addr[0]);
    f->anc_meta_num = 1 + n % 4;
    f->data_size = 0;
    for (uint32_t i = 0; i < f->anc_meta_num; i++) {
      st40_meta m = {};
      m.line_number = 9 + i;
      m.did = 0x43;
      m.sdid = 2;
      m.udw_size = 200 + i;
      m.udw_offset = f->data_size;
      f->anc_meta[i] = m;
      for (uint32_t k = 0; k < m.udw_size; k++) p[f->data_size++] = n + i + k;
    }
  };
  s.number = [](const mtl_frame* f) {
    auto* p = static_cast<const uint8_t*>(f->addr[0]);
    int n = p[0];
    EXPECT_EQ(f->anc_meta_num, 1u + n % 4);
    uint32_t at = 0;
    for (uint32_t i = 0; i < f->anc_meta_num; i++) {
      const st40_meta& m = f->anc_meta[i];
      EXPECT_EQ(m.line_number, 9 + i);
      EXPECT_EQ(m.did, 0x43);
      EXPECT_EQ(m.sdid, 2);
      EXPECT_EQ(m.udw_size, 200 + i);
      for (uint32_t k = 0; k < m.udw_size; k++, at++)
        if (p[m.udw_offset + k] != (uint8_t)(n + i + k)) return -1;
    }
    EXPECT_EQ(f->data_size, at);
    return n;
  };
  return s;
}

size_t BufferSize(mtl_session_handle h) {
  mtl_session_info info = {};
  EXPECT_EQ(mtl_session_get_info(h, &info, sizeof(info)), 0) << mtl_last_error();
  return info.buffer_size;
}

/* Frames `first` to `first + count - 1`. The numbers must fit the mask. */
void Send(mtl_session_handle tx, const Stream& stream, uint32_t first, uint32_t count) {
  const size_t size = BufferSize(tx);
  for (uint32_t i = first; i < first + count; i++) {
    mtl_frame* f = nullptr;
    ASSERT_EQ(mtl_frame_acquire(tx, &f, MTL_MS(1000)), 0) << mtl_last_error();
    ASSERT_EQ(f->buffer_size, size);
    Fill(f->addr[0], f->data_size, i, stream.mask);
    stream.fill(f, i);
    ASSERT_EQ(mtl_frame_submit(tx, f, 0), 0) << mtl_last_error();
    ASSERT_EQ(mtl_frame_release(f), 0) << mtl_last_error();
  }
}

/* The number of the frame, with all of its content checked. */
int Check(const mtl_frame* f, const Stream& stream) {
  EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
  int number =
      stream.number ? stream.number(f) : Number(f->addr[0], f->data_size, stream.mask);
  EXPECT_GE(number, 0) << "the content is damaged";
  if (number >= 0) stream.check(f, number);
  return number;
}

/* All frames until 300 ms bring nothing: they must be complete and in order. */
std::vector<int> Receive(mtl_session_handle rx, const Stream& stream) {
  std::vector<int> numbers;
  uint64_t timeout = MTL_MS(2000);
  const size_t size = BufferSize(rx);
  mtl_frame* f;
  while (mtl_frame_acquire(rx, &f, timeout) == 0) {
    EXPECT_EQ(f->buffer_size, size);
    int number = Check(f, stream);
    if (!numbers.empty()) {
      EXPECT_GT(number, numbers.back());
    }
    numbers.push_back(number);
    EXPECT_EQ(mtl_frame_release(f), 0) << mtl_last_error();
    timeout = MTL_MS(300);
  }
  return numbers;
}

/* The kernel can drop a packet if the computer is busy. */
void ExpectAlmostAll(size_t got, size_t sent) {
  EXPECT_LE(got, sent);
  EXPECT_GE(got, sent * 9 / 10);
  printf("%zu of %zu frames\n", got, sent);
}
#define EXPECT_ALMOST_ALL(got, sent) ExpectAlmostAll(got, sent)

struct Session {
  explicit Session(const mtl_session_config& c) {
    EXPECT_EQ(mtl_session_create(g_mt, &c, &h), 0) << mtl_last_error();
  }
  ~Session() {
    EXPECT_EQ(mtl_session_free(h), 0) << mtl_last_error();
  }
  mtl_session_handle h = nullptr;
};

void Loop(const Stream& stream, uint32_t count) {
  Session rx(With(stream, MTL_SESSION_RX));
  Session tx(With(stream, MTL_SESSION_TX));
  ASSERT_TRUE(rx.h && tx.h);
  std::thread sender([&] { Send(tx.h, stream, 0, count); });
  std::vector<int> got = Receive(rx.h, stream);
  sender.join();
  EXPECT_ALMOST_ALL(got.size(), count);
  EXPECT_EQ(std::set<int>(got.begin(), got.end()).size(), got.size()) << "one came twice";
  EXPECT_EQ(mtl_session_drain(tx.h, MTL_MS(1500)), 0) << mtl_last_error();
}

/* The lines at the top of mtl_session.h, which check-doc-excerpts.py compares. */
TEST(Loopback, TheExampleOfTheHeader) {
  int drawn = 0;
#define draw(to, size)                      \
  do {                                      \
    memset(to, 0, size);                    \
    if (++drawn == 5) mtl_session_stop(tx); \
  } while (0)

  mtl_handle mt;
  mtl_session_handle tx;
  struct mtl_frame* frame;
  struct mtl_session_config config =
      mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_VIDEO);
  config.leg[0].ip = "239.168.85.20";
  config.video.width = 1920;
  config.video.height = 1080;
  config.video.fps = mtl_rate_of(50, 1);
  mtl_open("kernel:lo", &mt);
  mtl_session_create(mt, &config, &tx);
  while (mtl_frame_acquire(tx, &frame, MTL_FOREVER) == 0) {
    draw(frame->addr[0], frame->data_size);
    mtl_frame_submit(tx, frame, 0);
    mtl_frame_release(frame);
  }
  mtl_session_drain(tx, MTL_MS(1500));
  mtl_session_free(tx);
  mtl_close(mt);
#undef draw

  EXPECT_EQ(drawn, 5);
  /* each call behind the loop returned 0: it did not change the text */
  EXPECT_THAT(mtl_last_error(), ::testing::HasSubstr("stop"));
  EXPECT_EQ(mtl_session_free(tx), -EINVAL);
}

/* ---- video ---- */

TEST(Loopback, Video) {
  Loop(Video(), 100);
}

/* Frames in memory that differ from the network: MTL converts twice, without loss. */
TEST(Loopback, VideoConverted) {
  Stream s = Video();
  s.c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  s.mask = 0x3ff;
  Loop(s, 100);
}

struct Format {
  st_frame_fmt frame_fmt;
  st20_fmt wire_fmt;
  uint32_t group; /* of pixels: the least width */
  uint32_t mask;  /* of the bits that arrive */
};

/* All that MTL can send and receive. */
const Format kFormats[] = {
    {ST_FRAME_FMT_YUV422PLANAR10LE, ST20_FMT_YUV_422_10BIT, 2, 0x03ff03ff},
    {ST_FRAME_FMT_V210, ST20_FMT_YUV_422_10BIT, 6, 0x3fffffff},
    {ST_FRAME_FMT_Y210, ST20_FMT_YUV_422_10BIT, 2, 0xffc0ffc0},
    {ST_FRAME_FMT_YUV422PLANAR16LE, ST20_FMT_YUV_422_10BIT, 2, 0xffc0ffc0},
    {ST_FRAME_FMT_YUV422PLANAR12LE, ST20_FMT_YUV_422_12BIT, 2, 0x0fff0fff},
    {ST_FRAME_FMT_YUV444PLANAR10LE, ST20_FMT_YUV_444_10BIT, 4, 0x03ff03ff},
    {ST_FRAME_FMT_YUV444PLANAR12LE, ST20_FMT_YUV_444_12BIT, 2, 0x0fff0fff},
    {ST_FRAME_FMT_GBRPLANAR10LE, ST20_FMT_RGB_10BIT, 4, 0x03ff03ff},
    {ST_FRAME_FMT_GBRPLANAR12LE, ST20_FMT_RGB_12BIT, 2, 0x0fff0fff},
    {ST_FRAME_FMT_YUV422RFC4175PG2BE10, ST20_FMT_YUV_422_10BIT, 2, 0xffffffff},
    {ST_FRAME_FMT_YUV422RFC4175PG2BE12, ST20_FMT_YUV_422_12BIT, 2, 0xffffffff},
    {ST_FRAME_FMT_YUV444RFC4175PG4BE10, ST20_FMT_YUV_444_10BIT, 4, 0xffffffff},
    {ST_FRAME_FMT_YUV444RFC4175PG2BE12, ST20_FMT_YUV_444_12BIT, 2, 0xffffffff},
    {ST_FRAME_FMT_RGBRFC4175PG4BE10, ST20_FMT_RGB_10BIT, 4, 0xffffffff},
    {ST_FRAME_FMT_RGBRFC4175PG2BE12, ST20_FMT_RGB_12BIT, 2, 0xffffffff},
    {ST_FRAME_FMT_UYVY, ST20_FMT_YUV_422_8BIT, 2, 0xffffffff},
    {ST_FRAME_FMT_YUV422CUSTOM8, ST20_FMT_YUV_422_8BIT, 2, 0xffffffff},
    {ST_FRAME_FMT_YUV420CUSTOM8, ST20_FMT_YUV_420_8BIT, 4, 0xffffffff},
    {ST_FRAME_FMT_RGB8, ST20_FMT_RGB_8BIT, 1, 0xffffffff},
    {ST_FRAME_FMT_YUV422PLANAR10LE, ST20_FMT_YUV_422_PLANAR10LE, 2, 0xffffffff},
    {ST_FRAME_FMT_V210, ST20_FMT_V210, 6, 0xffffffff},
};

/* The planes follow each other, and data_size has all of them. */
bool PlanesAreTogether(const mtl_frame* f, uint32_t height) {
  const char* end = static_cast<const char*>(f->addr[0]);
  for (int i = 0; i < ST_MAX_PLANES && f->addr[i]; i++) {
    if (f->addr[i] != end) return false;
    end += f->linesize[i] * height;
  }
  return end == static_cast<const char*>(f->addr[0]) + f->data_size;
}

/* One picture of this width through the network. Returns what is wrong. */
std::string OnePicture(const Format& format, uint32_t width) {
  Stream s = Video();
  s.c.video.width = width;
  s.c.video.height = 90;
  s.c.video.frame_fmt = format.frame_fmt;
  s.c.video.wire_fmt = format.wire_fmt;
  mtl_session_config sender = With(s, MTL_SESSION_TX);
  mtl_session_handle rx = nullptr;
  mtl_session_handle tx = nullptr;
  std::string error;
  auto byte = [&](size_t i) {
    return uint8_t((i * 37 + i / 251) & (format.mask >> (i % 4 * 8)));
  };
  mtl_session_config receiver = With(s, MTL_SESSION_RX);
  if (mtl_session_create(g_mt, &receiver, &rx) < 0 ||
      mtl_session_create(g_mt, &sender, &tx) < 0)
    error = mtl_last_error();
  mtl_frame* f = nullptr;
  for (int i = 0; i < 3 && error.empty(); i++) {
    if (mtl_frame_acquire(tx, &f, MTL_MS(1000)) < 0) error = "no frame to fill";
    if (!error.empty()) break;
    if (!PlanesAreTogether(f, 90)) error = "TX: a gap between the planes";
    auto* p = static_cast<uint8_t*>(f->addr[0]);
    for (size_t k = 0; k < f->data_size; k++) p[k] = byte(k);
    if (mtl_frame_submit(tx, f, 0) < 0) error = mtl_last_error();
    mtl_frame_release(f);
  }
  if (error.empty() && mtl_frame_acquire(rx, &f, MTL_MS(1000)) < 0)
    error = "nothing arrived";
  if (error.empty()) {
    if (!PlanesAreTogether(f, 90)) error = "RX: a gap between the planes";
    const auto* p = static_cast<const uint8_t*>(f->addr[0]);
    for (size_t k = 0; k < f->data_size && error.empty(); k++)
      if (p[k] != byte(k))
        error = "wrong at byte " + std::to_string(k) + " of " +
                std::to_string(f->data_size) + ", cause " + std::to_string(f->cause);
    mtl_frame_release(f);
  }
  mtl_session_free(tx);
  mtl_session_free(rx);
  return error;
}

/* Also widths that are no multiple of what the CPU converts at once. */
TEST(Loopback, EachFormatWithUnusualWidths) {
  for (const Format& format : kFormats)
    for (uint32_t groups : {55, 107, 161}) {
      const uint32_t width = format.group * groups;
      EXPECT_EQ(OnePicture(format, width), "")
          << st_frame_fmt_name(format.frame_fmt) << " width " << width;
    }
}

TEST(Loopback, VideoInterlaced) {
  Stream s = Video();
  s.c.video.interlaced = true;
  s.fill = [](mtl_frame* f, uint32_t n) { EXPECT_EQ(f->second_field, n % 2); };
  s.check = [](const mtl_frame* f, uint32_t n) { EXPECT_EQ(f->second_field, n % 2); };
  Loop(s, 100);
}

TEST(Loopback, VideoTimingParser) {
  Stream s = Video();
  s.c.video.height = 480;
  mtl_session_config rx_config = With(s, MTL_SESSION_RX);
  rx_config.flags = MTL_SESSION_FLAG_TIMING_PARSER;
  Session rx(rx_config);
  Session tx(With(s, MTL_SESSION_TX));
  int timings = 0;
  s.check = [&](const mtl_frame* f, uint32_t) {
    EXPECT_EQ(f->timing[1], nullptr);
    if (!f->timing[0]) return;
    timings++;
    EXPECT_GT(f->timing[0]->pkts_cnt, 0u);
  };
  std::thread sender([&] { Send(tx.h, s, 0, 20); });
  std::vector<int> got = Receive(rx.h, s);
  sender.join();
  EXPECT_GE(got.size(), 15u); /* the first ones are for the detection of the format */
  EXPECT_EQ(timings, (int)got.size());
}

/* The receiver moves first, then the sender. */
TEST(Loopback, UpdateOfThePort) {
  Stream s = Video();
  Session rx(With(s, MTL_SESSION_RX));
  Session tx(With(s, MTL_SESSION_TX));
  std::thread sender([&] { Send(tx.h, s, 0, 20); });
  EXPECT_ALMOST_ALL(Receive(rx.h, s).size(), 20);
  sender.join();

  s.c.leg[0].udp_port = NextPort();
  mtl_session_config c = With(s, MTL_SESSION_RX);
  ASSERT_EQ(mtl_session_update(rx.h, &c), 0) << mtl_last_error();
  Send(tx.h, s, 100, 5);
  EXPECT_EQ(Receive(rx.h, s).size(), 0u); /* they still go to the old port */
  c = With(s, MTL_SESSION_TX);
  ASSERT_EQ(mtl_session_update(tx.h, &c), 0) << mtl_last_error();
  sender = std::thread([&] { Send(tx.h, s, 200, 20); });
  std::vector<int> got = Receive(rx.h, s);
  sender.join();
  EXPECT_ALMOST_ALL(got.size(), 20);
  EXPECT_GE(got.empty() ? 0 : got.front(), 200);
}

/* ---- compressed video ---- */

TEST(Loopback, Compressed) {
  Loop(Compressed(), 100);
}

TEST(Loopback, CompressedInterlacedWithoutBoxes) {
  Stream s = Compressed();
  s.c.codec.no_boxes = true;
  s.c.video.interlaced = true;
  s.check = [](const mtl_frame* f, uint32_t n) { EXPECT_EQ(f->second_field, n % 2); };
  Loop(s, 100);
}

/* The sample plugin only copies: codestream_size bytes, in 10 ms. */
TEST(Loopback, CompressedByAPlugin) {
  Stream s = Compressed();
  s.c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  mtl_session_handle tx = nullptr;
  mtl_session_config c = With(s, MTL_SESSION_TX);
  if (mtl_session_create(g_mt, &c, &tx) < 0)
    GTEST_SKIP() << "no st22 sample plugin: " << mtl_last_error();
  EXPECT_EQ(mtl_session_free(tx), 0);
  s.fill = [](mtl_frame*, uint32_t) {};
  s.number = [](const mtl_frame* f) { return Number(f->addr[0], 100000, 0xffff); };
  s.check = [](const mtl_frame* f, uint32_t) { EXPECT_EQ(f->data_size, 640u * 360 * 4); };
  Loop(s, 100);
}

/* ---- audio ---- */

/* A receiver starts at any packet, so the frames of the sender are cut at other places:
 * the samples are counted, each value one more than the one before. */
void LoopAudio(const Stream& stream, uint32_t frames) {
  Session rx(With(stream, MTL_SESSION_RX));
  Session tx(With(stream, MTL_SESSION_TX));
  ASSERT_TRUE(rx.h && tx.h);
  std::thread sender([&] {
    uint16_t next = 1;
    for (uint32_t i = 0; i < frames; i++) {
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(tx.h, &f, MTL_MS(1000)), 0) << mtl_last_error();
      auto* p = static_cast<uint16_t*>(f->addr[0]);
      for (size_t k = 0; k < f->data_size / 2; k++) p[k] = next++;
      ASSERT_EQ(mtl_frame_submit(tx.h, f, 0), 0) << mtl_last_error();
      ASSERT_EQ(mtl_frame_release(f), 0);
    }
  });
  uint32_t got = 0, breaks = 0;
  uint16_t next = 1;
  uint64_t timeout = MTL_MS(2000);
  mtl_frame* f;
  while (mtl_frame_acquire(rx.h, &f, timeout) == 0) {
    auto* p = static_cast<uint16_t*>(f->addr[0]);
    EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
    for (size_t k = 0; k < f->data_size / 2; k++) {
      if (p[k] != next) breaks++;
      next = p[k] + 1;
    }
    got++;
    EXPECT_EQ(mtl_frame_release(f), 0);
    timeout = MTL_MS(300);
  }
  sender.join();
  EXPECT_ALMOST_ALL(got, frames);
  EXPECT_LE(breaks, frames - got);
}

TEST(Loopback, Audio) {
  LoopAudio(Audio(), 200);
}

/* Each format, packet time and sampling rate, with the most channels of a packet. */
TEST(Loopback, AudioAllFormats) {
  int good = 0;
  const std::pair<uint32_t, std::vector<uint32_t>> rates[] = {
      {48000, {4, 6, 12, 16, 48, 192}},
      {96000, {8, 12, 24, 32, 96, 384}},
      {44100, {4, 6, 48}}};
  for (int fmt = MTL_AUDIO_PCM24; fmt <= MTL_AUDIO_PCM8; fmt++)
    for (const auto& [rate, packets] : rates)
      for (uint32_t samples : packets) {
        const uint32_t bytes[] = {0, 3, 2, 4, 1};
        Stream s = Audio();
        auto& a = s.c.audio;
        a.fmt = (mtl_audio_fmt)fmt;
        a.sample_rate = rate;
        a.packet_samples = samples;
        a.channels = std::min(1440 / (samples * bytes[fmt]), 64u);
        SCOPED_TRACE(::testing::Message() << "fmt " << fmt << " rate " << rate << " by "
                                          << samples << " channels " << a.channels);
        if (!a.channels) continue;
        LoopAudio(s, 10);
        good++;
      }
  printf("%d combinations\n", good);
}

/* ---- ancillary data ---- */

TEST(Loopback, Anc) {
  Loop(Anc(), 100);
}

TEST(Loopback, AncInterlaced) {
  Stream s = Anc();
  s.c.anc.interlaced = true;
  /* the first frame is a first field */
  s.check = [](const mtl_frame* f, uint32_t number) {
    EXPECT_EQ(f->second_field, number % 2);
    EXPECT_EQ(f->second_field, f->media_index % 2);
  };
  Loop(s, 100);
}

/* The program says which field it is, also if it begins with a second one or leaves one
 * out. With a media time a wrong one is refused. */
TEST(Loopback, AncOfTheFieldThatTheProgramSays) {
  Stream s = Anc();
  s.c.anc.interlaced = true;
  const bool fields[] = {true, true, false, false, true, false};
  s.fill = [&, fill = s.fill](mtl_frame* f, uint32_t n) {
    fill(f, n);
    f->second_field = fields[n];
  };
  s.check = [&](const mtl_frame* f, uint32_t n) {
    EXPECT_EQ(f->second_field, fields[n]) << n;
    EXPECT_EQ(f->second_field, f->media_index % 2) << n;
  };
  Loop(s, std::size(fields));

  Session rx(With(s, MTL_SESSION_RX));
  Session tx(With(s, MTL_SESSION_TX));
  uint64_t index = mtl_index_at(kRate, mtl_ptp_read_time(g_mt) + MTL_MS(100));
  for (uint32_t n = 0; n < 4; n++, index++) {
    mtl_frame* f = nullptr;
    ASSERT_EQ(mtl_frame_acquire(tx.h, &f, MTL_MS(1000)), 0) << mtl_last_error();
    s.fill(f, 0);
    f->second_field = index % 2 == 0;
    EXPECT_EQ(mtl_frame_submit(tx.h, f, mtl_media_time(kRate, index)), -EINVAL);
    f->second_field = index % 2;
    EXPECT_EQ(mtl_frame_submit(tx.h, f, mtl_media_time(kRate, index)), 0)
        << mtl_last_error();
    EXPECT_EQ(mtl_frame_release(f), 0);
    ASSERT_EQ(mtl_frame_acquire(rx.h, &f, MTL_MS(1000)), 0) << mtl_last_error();
    EXPECT_EQ(f->media_index, index);
    EXPECT_EQ(f->second_field, index % 2);
    EXPECT_EQ(mtl_frame_release(f), 0);
  }
}

/* A frame without ANC is sent too, as an empty packet. */
TEST(Loopback, AncWithoutData) {
  Stream s = Anc();
  Session rx(With(s, MTL_SESSION_RX));
  Session tx(With(s, MTL_SESSION_TX));
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(tx.h, &f, 0), 0);
  ASSERT_EQ(mtl_frame_submit(tx.h, f, 0), 0) << mtl_last_error();
  ASSERT_EQ(mtl_frame_release(f), 0);
  ASSERT_EQ(mtl_frame_acquire(rx.h, &f, MTL_MS(1000)), 0) << mtl_last_error();
  EXPECT_EQ(f->anc_meta_num, 0u);
  EXPECT_EQ(f->data_size, 0u);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

/* ---- the calls in a wrong order, with a real pipeline ---- */

TEST(Loopback, FreeWithAFrameOfYours) {
  Stream s = Video();
  Session rx(With(s, MTL_SESSION_RX));
  Session tx(With(s, MTL_SESSION_TX));
  mtl_frame *f = nullptr, *g = nullptr;
  ASSERT_EQ(mtl_frame_acquire(tx.h, &f, 0), 0);
  EXPECT_EQ(mtl_session_free(tx.h), -EBUSY);
  /* it is stopped, but this frame can still be sent */
  EXPECT_EQ(mtl_frame_acquire(tx.h, &g, MTL_FOREVER), -ECANCELED);
  Fill(f->addr[0], f->data_size, 0, s.mask);
  EXPECT_EQ(mtl_frame_submit(tx.h, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(mtl_frame_release(f), -EINVAL);
  EXPECT_EQ(mtl_session_resume(tx.h), 0);
  std::thread sender([&] { Send(tx.h, s, 1, 19); });

  ASSERT_EQ(mtl_frame_acquire(rx.h, &f, MTL_MS(2000)), 0) << mtl_last_error();
  EXPECT_EQ(mtl_session_free(rx.h), -EBUSY);
  EXPECT_EQ(mtl_session_resume(rx.h), 0);
  Check(f, s);
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(mtl_frame_release(f), -EINVAL);
  EXPECT_ALMOST_ALL(Receive(rx.h, s).size() + 1, 20);
  sender.join();
}

double Seconds(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
}

/* Frames for the next 0.8 s wait in MTL: a free drops them, and a drain sends them. */
TEST(Loopback, FreeDropsAndDrainSends) {
  for (const Stream& s : {Video(), Compressed(), Audio(), Anc()}) {
    for (bool drain : {false, true}) {
      SCOPED_TRACE(std::to_string(s.c.media) + " drain " + std::to_string(drain));
      Session rx(With(s, MTL_SESSION_RX));
      Session tx(With(s, MTL_SESSION_TX));
      uint64_t k = mtl_index_at(kRate, mtl_ptp_read_time(g_mt) + MTL_MS(200));
      for (uint32_t i = 0; i < 3; i++) {
        mtl_frame* f = nullptr;
        ASSERT_EQ(mtl_frame_acquire(tx.h, &f, 0), 0);
        Fill(f->addr[0], f->data_size, i, s.mask);
        s.fill(f, i);
        ASSERT_EQ(mtl_frame_submit(tx.h, f, mtl_media_time(kRate, k + uint64_t{10} * i)),
                  0);
        ASSERT_EQ(mtl_frame_release(f), 0);
      }
      EXPECT_EQ(mtl_session_drain(tx.h, 0), -ETIMEDOUT);
      EXPECT_THAT(mtl_last_error(), HasSubstr("still under way"));
      if (drain) {
        EXPECT_EQ(mtl_session_drain(tx.h, MTL_MS(1500)), 0) << mtl_last_error();
      }
      auto start = std::chrono::steady_clock::now();
      EXPECT_EQ(mtl_session_free(tx.h), 0);
      tx.h = nullptr;
      EXPECT_LT(Seconds(start), drain ? 0.15 : 0.35);
      Sleep(50);
      mtl_frame* f = nullptr;
      int got = 0;
      while (!mtl_frame_acquire(rx.h, &f, 0)) {
        got++;
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
      if (drain)
        EXPECT_GE(got, s.c.media == MTL_SESSION_AUDIO ? 2 : 3);
      else
        EXPECT_LE(got, 1);
    }
  }
}

/* The free itself ends the waits, and says it to them. */
TEST(Loopback, FreeWakesTheThreadsThatWait) {
  for (const Stream& s : {Video(), Compressed(), Audio(), Anc()}) {
    SCOPED_TRACE(s.c.media);
    Session rx(With(s, MTL_SESSION_RX));
    std::vector<std::thread> threads;
    std::atomic<int> waiting{0};
    for (int i = 0; i < 4; i++)
      threads.emplace_back([&] {
        mtl_frame* f = nullptr;
        waiting++;
        EXPECT_EQ(mtl_frame_acquire(rx.h, &f, MTL_FOREVER), -ECANCELED);
      });
    while (waiting < 4) Sleep(1);
    Sleep(20);
    auto start = std::chrono::steady_clock::now();
    mtl_session_handle gone = rx.h;
    EXPECT_EQ(mtl_session_free(gone), 0) << mtl_last_error();
    EXPECT_LT(Seconds(start), 0.3);
    for (auto& t : threads) t.join();
    rx.h = nullptr;
    EXPECT_EQ(mtl_session_stop(gone), -EINVAL);
  }
}

/* A program that gives no time and comes late: each of its frames is sent. */
TEST(Loopback, SlowSenderLosesNothing) {
  Stream s = Video();
  Session rx(With(s, MTL_SESSION_RX));
  Session tx(With(s, MTL_SESSION_TX));
  std::thread sender([&] {
    for (int i = 0; i < 10; i++) {
      Send(tx.h, s, i, 1);
      Sleep(i % 2 ? 90 : 5); /* 50 fps is one each 20 ms */
    }
  });
  EXPECT_EQ(Receive(rx.h, s).size(), 10u);
  sender.join();
  EXPECT_EQ(mtl_session_drain(tx.h, MTL_MS(1500)), 0) << mtl_last_error();
}

/* A frame that comes back without a submit ends the wait of another thread, at once. */
TEST(Loopback, AReleaseWithoutASubmitEndsTheWait) {
  for (const Stream& s : {Video(), Compressed(), Audio(), Anc()}) {
    SCOPED_TRACE(s.c.media);
    Session tx(With(s, MTL_SESSION_TX));
    ASSERT_NE(tx.h, nullptr);
    std::vector<mtl_frame*> held;
    mtl_frame* f = nullptr;
    while (!mtl_frame_acquire(tx.h, &f, 0)) held.push_back(f);
    ASSERT_FALSE(held.empty());
    std::thread release([&] {
      Sleep(50);
      EXPECT_EQ(mtl_frame_release(held[0]), 0);
    });
    auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(mtl_frame_acquire(tx.h, &f, MTL_MS(5000)), 0);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
    release.join();
    held[0] = f;
    for (mtl_frame* each : held) EXPECT_EQ(mtl_frame_release(each), 0);
  }
}

/* Many sessions, one after the other, while frames are under way. */
TEST(Loopback, CreateAndFreeAgain) {
  Stream s = Video();
  for (int i = 0; i < 20; i++) {
    Session tx(With(s, MTL_SESSION_TX));
    Session rx(With(s, MTL_SESSION_RX));
    ASSERT_TRUE(rx.h && tx.h);
    Send(tx.h, s, 0, i % 3);
    if (i % 2) {
      EXPECT_EQ(mtl_session_drain(tx.h, MTL_MS(1000)), 0) << mtl_last_error();
    }
  }
}

TEST(Loopback, CloseNamesTheSession) {
  mtl_handle mt = nullptr;
  if (g_old) GTEST_SKIP() << "MTL is from mtl_init()";
  ASSERT_EQ(mtl_open(nullptr, &mt), 0) << "it joins";
  EXPECT_EQ(mt, g_mt);
  EXPECT_EQ(mtl_close(mt), 0);
  Stream s = Video();
  s.c.name = "camera 7";
  Session rx(With(s, MTL_SESSION_RX));
  EXPECT_EQ(mtl_close(g_mt), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("\"camera 7\""));
  EXPECT_EQ(mtl_uninit(g_mt), -EBUSY); /* or everybody would have a dead handle */
}

/* ---- one thread for many sessions ---- */

/* One descriptor for two receivers and two senders, and only one thread that reads it.
 * poll() has no timeout that would hide a lost wake: it fails after 2 s. */
void SharedWakeFd(Stream a, Stream b, uint32_t count) {
  int fd = eventfd(0, EFD_NONBLOCK);
  ASSERT_GE(fd, 0);
  a.c.wake_fd = b.c.wake_fd = fd;
  {
    const Stream* stream[2] = {&a, &b};
    Session rx0(With(a, MTL_SESSION_RX)), rx1(With(b, MTL_SESSION_RX));
    Session tx0(With(a, MTL_SESSION_TX)), tx1(With(b, MTL_SESSION_TX));
    mtl_session_handle rx[2] = {rx0.h, rx1.h}, tx[2] = {tx0.h, tx1.h};
    ASSERT_TRUE(rx[0] && rx[1] && tx[0] && tx[1]);
    uint32_t sent[2] = {0, 0};
    int last[2] = {-1, -1}, got[2] = {0, 0};
    int polls = 0, lost_wakes = 0;

    while (last[0] < (int)count - 1 || last[1] < (int)count - 1) {
      pollfd p = {fd, POLLIN, 0};
      if (poll(&p, 1, 2000) == 0) break; /* checked below */
      polls++;
      uint64_t news;
      ASSERT_EQ(read(fd, &news, sizeof(news)), (ssize_t)sizeof(news));
      for (int i = 0; i < 2; i++) {
        mtl_frame* f;
        while (mtl_frame_acquire(rx[i], &f, 0) == 0) {
          last[i] = Check(f, *stream[i]);
          got[i]++;
          EXPECT_EQ(mtl_frame_release(f), 0);
        }
        while (sent[i] < count && mtl_frame_acquire(tx[i], &f, 0) == 0) {
          Fill(f->addr[0], f->data_size, sent[i], stream[i]->mask);
          stream[i]->fill(f, sent[i]);
          EXPECT_EQ(mtl_frame_submit(tx[i], f, 0), 0) << mtl_last_error();
          EXPECT_EQ(mtl_frame_release(f), 0);
          sent[i]++;
        }
      }
    }
    /* what is still there now came without a wake */
    for (int i = 0; i < 2; i++) {
      mtl_frame* f;
      while (mtl_frame_acquire(rx[i], &f, 0) == 0) {
        lost_wakes++;
        mtl_frame_release(f);
      }
      EXPECT_EQ(sent[i], count);
      EXPECT_ALMOST_ALL(got[i], count);
    }
    EXPECT_EQ(lost_wakes, 0);
    printf("%d wakes\n", polls);
  }
  close(fd);
}

TEST(Loopback, SharedWakeFdVideo) {
  SharedWakeFd(Video(), Video(), 200);
}

TEST(Loopback, SharedWakeFdVideoAndAudio) {
  SharedWakeFd(Video(), Audio(), 100);
}

TEST(Loopback, SharedWakeFdCompressedAndAudio) {
  SharedWakeFd(Compressed(), Audio(), 100);
}

TEST(Loopback, SharedWakeFdVideoAndAnc) {
  SharedWakeFd(Video(), Anc(), 100);
}

/* ---- packets by hand: what the receiver says about a damaged frame ---- */

/* 480 x 270, one line for each packet. */
class PacketSender {
 public:
  static constexpr int kLines = 270, kBytes = 480 * 5 / 2;
  PacketSender(uint16_t port, uint8_t payload_type, uint32_t ssrc)
      : payload_type_(payload_type), ssrc_(ssrc) {
    fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    to_.sin_family = AF_INET;
    to_.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &to_.sin_addr);
  }
  ~PacketSender() {
    close(fd_);
  }
  void Frame(const std::set<int>& missing) {
    for (int line = 0; line < kLines; line++, seq_++)
      if (!missing.count(line)) {
        Line(line, seq_, rtp_);
        if (line % 16 == 0) Sleep(1);
      }
    rtp_ += 90000 / 50;
  }
  void Line(int line, uint32_t seq, uint32_t rtp) {
    uint8_t p[20 + kBytes] = {};
    auto put16 = [&](int at, uint16_t v) { p[at] = v >> 8, p[at + 1] = v & 0xff; };
    auto put32 = [&](int at, uint32_t v) { put16(at, v >> 16), put16(at + 2, v); };
    p[0] = 0x80;
    p[1] = payload_type_ | (line == kLines - 1 ? 0x80 : 0);
    put16(2, seq);
    put32(4, rtp);
    put32(8, ssrc_);
    put16(12, seq >> 16);
    put16(14, kBytes);
    put16(16, line);
    memset(p + 20, line + 1, kBytes);
    sendto(fd_, p, sizeof(p), 0, reinterpret_cast<sockaddr*>(&to_), sizeof(to_));
  }
  uint32_t seq_ = 1000, rtp_ = 90000;

 private:
  int fd_;
  uint8_t payload_type_;
  uint32_t ssrc_;
  sockaddr_in to_ = {};
};

mtl_session_config PacketConfig() {
  Stream s = Video();
  s.c.dir = MTL_SESSION_RX;
  s.c.video.width = 480;
  s.c.video.height = 270;
  return s.c;
}

TEST(Loopback, IncompleteFrameSaysSo) {
  mtl_session_config c = PacketConfig();
  c.flags = MTL_SESSION_FLAG_INCOMPLETE;
  Session rx(c);
  PacketSender sender(c.leg[0].udp_port, 96, 1);
  std::vector<std::pair<mtl_cause, uint32_t>> got;

  for (int i = 0; i < 6; i++) {
    sender.Frame(i == 2 ? std::set<int>{5, 100} : std::set<int>{});
    mtl_frame* f;
    while (mtl_frame_acquire(rx.h, &f, MTL_MS(20)) == 0) {
      got.emplace_back(f->cause, f->pkts_missing);
      EXPECT_EQ(f->missing_before, 0u);
      EXPECT_EQ(f->new_start, got.size() == 1);
      EXPECT_EQ(static_cast<uint8_t*>(f->addr[0])[99 * f->linesize[0]], 100);
      EXPECT_EQ(mtl_frame_release(f), 0);
    }
  }
  ASSERT_EQ(got.size(), 6u);
  int damaged = 0;
  for (auto& [cause, pkts] : got) {
    damaged += cause != MTL_CAUSE_NONE;
    EXPECT_EQ(cause, pkts ? MTL_CAUSE_PACKET_LOSS : MTL_CAUSE_NONE);
    EXPECT_EQ(pkts, cause ? 2u : 0u);
  }
  EXPECT_EQ(damaged, 1);
}

TEST(Loopback, WithoutTheFlagADamagedFrameIsDropped) {
  mtl_session_config c = PacketConfig();
  Session rx(c);
  PacketSender sender(c.leg[0].udp_port, 96, 1);
  int got = 0;
  for (int i = 0; i < 6; i++) {
    sender.Frame(i == 2 ? std::set<int>{5} : std::set<int>{});
    mtl_frame* f;
    while (mtl_frame_acquire(rx.h, &f, MTL_MS(20)) == 0) {
      EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
      EXPECT_EQ(f->missing_before, got == 2 ? 1u : 0u);
      got++;
      EXPECT_EQ(mtl_frame_release(f), 0);
    }
  }
  EXPECT_EQ(got, 5);
}

/* An ANC packet without data: only its number, its frame and the mark of the last one. */
void SendAnc(int fd, uint16_t port, uint16_t seq, uint32_t rtp, bool last) {
  uint8_t p[20] = {0x80,
                   (uint8_t)(last ? 0x80 | 96 : 96),
                   (uint8_t)(seq >> 8),
                   (uint8_t)seq,
                   (uint8_t)(rtp >> 24),
                   (uint8_t)(rtp >> 16),
                   (uint8_t)(rtp >> 8),
                   (uint8_t)rtp,
                   0,
                   0,
                   0,
                   1};
  sockaddr_in to = {};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
  sendto(fd, p, sizeof(p), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
}

/* Frames: complete, one packet lost, complete, the last packet lost, complete. */
TEST(Loopback, IncompleteAnc) {
  for (bool incomplete : {false, true}) {
    Stream s = Anc();
    s.c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
    Session rx(With(s, MTL_SESSION_RX));
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    /* the cause, and the frames that are missing before it */
    std::vector<std::pair<mtl_cause, uint64_t>> got, right = {{MTL_CAUSE_NONE, 0},
                                                              {MTL_CAUSE_PACKET_LOSS, 0},
                                                              {MTL_CAUSE_NONE, 0},
                                                              {MTL_CAUSE_PACKET_LOSS, 0},
                                                              {MTL_CAUSE_NONE, 0}};
    if (!incomplete)
      right = {{MTL_CAUSE_NONE, 0}, {MTL_CAUSE_NONE, 1}, {MTL_CAUSE_NONE, 1}};
    for (int frame = 0; frame < 5; frame++) {
      for (int i = 0; i < 3; i++)
        if (!(frame == 1 && i == 1) && !(frame == 3 && i == 2))
          SendAnc(fd, s.c.leg[0].udp_port, frame * 3 + i, 90000 + frame * 1800, i == 2);
      mtl_frame* f;
      while (mtl_frame_acquire(rx.h, &f, MTL_MS(20)) == 0) {
        got.emplace_back(f->cause, f->missing_before);
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
    }
    close(fd);
    EXPECT_EQ(got, right) << "INCOMPLETE " << incomplete;
  }
}

/* The receiver asks for the packets that are missing, at the port after that of the
 * video. */
TEST(Loopback, RetransmitOfTheReceiver) {
  mtl_session_config c = PacketConfig();
  c.flags = MTL_SESSION_FLAG_RETRANSMIT;
  Session rx(c);
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  sockaddr_in at = {};
  at.sin_family = AF_INET;
  at.sin_port = htons(c.leg[0].udp_port + 1);
  inet_pton(AF_INET, "127.0.0.1", &at.sin_addr);
  ASSERT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&at), sizeof(at)), 0);
  PacketSender sender(c.leg[0].udp_port, 96, 1);
  sender.Frame({});
  uint32_t seq = sender.seq_ + 100, rtp = sender.rtp_;
  sender.Frame({100});
  pollfd p = {fd, POLLIN, 0};
  EXPECT_EQ(poll(&p, 1, 1000), 1) << "no request for the packet";
  uint8_t nack[64] = {};
  ssize_t len = recv(fd, nack, sizeof(nack), 0);
  close(fd);
  ASSERT_GE(len, 16);
  EXPECT_EQ(memcmp(nack + 8, "IMTL", 4), 0);
  EXPECT_EQ(nack[12] << 8 | nack[13], (int)(seq & 0xffff));
  sender.Line(100, seq, rtp);
  for (int i = 0; i < 2; i++) {
    mtl_frame* f;
    ASSERT_EQ(mtl_frame_acquire(rx.h, &f, MTL_MS(1000)), 0) << mtl_last_error();
    EXPECT_EQ(f->pkts_missing, 0u);
    EXPECT_EQ(mtl_frame_release(f), 0);
  }
}

/* 0 takes any payload type, a value only this one. The status tells of the others. */
TEST(Loopback, PayloadTypeOfTheReceiver) {
  for (uint32_t payload_type : {0, 100, 101}) {
    SCOPED_TRACE(payload_type);
    mtl_session_config c = PacketConfig();
    c.payload_type = payload_type;
    Session rx(c);
    PacketSender sender(c.leg[0].udp_port, 100, 7);
    for (int i = 0; i < 2; i++) sender.Frame({});
    mtl_frame* f;
    int ret = mtl_frame_acquire(rx.h, &f, MTL_MS(100));
    EXPECT_EQ(ret, payload_type == 101 ? -ETIMEDOUT : 0);
    if (!ret) mtl_frame_release(f);
    mtl_session_status t = {};
    EXPECT_GE(mtl_session_check(rx.h, &t, sizeof(t)), 0);
    EXPECT_EQ(t.leg[0].pkts_refused, payload_type == 101 ? 540u : 0u);
  }
}

/* A receiver that starts while the sender runs: nothing of it is a problem. */
TEST(Loopback, StartInTheMiddle) {
  for (Stream s : {Video(), Compressed(), Audio(), Anc()}) {
    SCOPED_TRACE(s.c.media);
    /* no room for a wrong place in the frame */
    if (s.c.media == MTL_SESSION_COMPRESSED)
      s.fill = [](mtl_frame* f, uint32_t) { f->data_size = f->buffer_size; };
    Session tx(With(s, MTL_SESSION_TX));
    std::atomic<bool> stop{false};
    std::thread sender([&] {
      for (uint32_t i = 0; !stop && !HasFailure(); i++) Send(tx.h, s, i % 100, 1);
    });
    for (int i = 0; i < 10; i++) {
      Session rx(With(s, MTL_SESSION_RX));
      Sleep(37);
      mtl_session_status t = {};
      /* LATE: this program takes no frame */
      EXPECT_EQ(mtl_session_check(rx.h, &t, sizeof(t)) & ~MTL_PROBLEM_LATE, 0) << t.text;
      EXPECT_EQ(t.leg[0].pkts_refused, 0u);
    }
    stop = true;
    sender.join();
  }
}

/* RTCP on the port of the media, which some senders do, and any payload type. */
TEST(Loopback, RtcpBetweenThePackets) {
  for (const Stream& s : {Video(), Compressed(), Audio(), Anc()}) {
    SCOPED_TRACE(s.c.media);
    Session rx(With(s, MTL_SESSION_RX));
    Session tx(With(s, MTL_SESSION_TX));
    std::atomic<bool> stop{false};
    std::thread rtcp([&] {
      int fd = socket(AF_INET, SOCK_DGRAM, 0);
      sockaddr_in to = {};
      to.sin_family = AF_INET;
      to.sin_port = htons(s.c.leg[0].udp_port);
      inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
      uint8_t report[64] = {0x80, 200, 0, 6, 1, 2, 3, 4, 0xe8, 5, 6, 7};
      for (; !stop; Sleep(5))
        (void)sendto(fd, report, sizeof(report), 0, reinterpret_cast<sockaddr*>(&to),
                     sizeof(to));
      close(fd);
    });
    std::thread sender([&] { Send(tx.h, s, 0, 60); });
    std::vector<int> got = Receive(rx.h, s);
    sender.join();
    stop = true;
    rtcp.join();
    EXPECT_ALMOST_ALL(got.size(), 60);
    mtl_session_status t = {};
    EXPECT_EQ(mtl_session_check(rx.h, &t, sizeof(t)), MTL_PROBLEM_REFUSED) << t.text;
    EXPECT_THAT(t.text, HasSubstr("If they are of another stream, set payload_type"));
  }
}

/* ---- an old program on the other side ---- */

st20p_tx_ops OldSender(const mtl_session_config& c) {
  st20p_tx_ops o = {};
  o.name = "old_tx";
  o.port.num_port = 1;
  (void)snprintf(o.port.port[0], sizeof(o.port.port[0]), "%s", g_ports[0].c_str());
  inet_pton(AF_INET, c.leg[0].ip, o.port.dip_addr[0]);
  o.port.udp_port[0] = c.leg[0].udp_port;
  o.port.payload_type = c.payload_type;
  o.width = c.video.width;
  o.height = c.video.height;
  o.fps = ST_FPS_P50;
  o.input_fmt = c.video.frame_fmt;
  o.transport_fmt = c.video.wire_fmt;
  o.device = ST_PLUGIN_DEVICE_AUTO;
  o.framebuff_cnt = 3;
  o.flags = ST20P_TX_FLAG_BLOCK_GET;
  return o;
}

st20p_rx_ops OldReceiver(const mtl_session_config& c) {
  st20p_rx_ops o = {};
  o.name = "old_rx";
  o.port.num_port = 1;
  (void)snprintf(o.port.port[0], sizeof(o.port.port[0]), "%s", g_ports[0].c_str());
  inet_pton(AF_INET, c.leg[0].ip, o.port.ip_addr[0]);
  o.port.udp_port[0] = c.leg[0].udp_port;
  o.port.payload_type = c.payload_type;
  o.width = c.video.width;
  o.height = c.video.height;
  o.fps = ST_FPS_P50;
  o.output_fmt = c.video.frame_fmt;
  o.transport_fmt = c.video.wire_fmt;
  o.device = ST_PLUGIN_DEVICE_AUTO;
  o.framebuff_cnt = 3;
  o.flags = ST20P_RX_FLAG_BLOCK_GET;
  return o;
}

/* Payload type and port are set on both sides, and the receiver checks them. */
Stream AllSet() {
  Stream s = Video();
  s.c.payload_type = 113;
  return s;
}

TEST(Loopback, OldSenderToNewReceiver) {
  Stream s = AllSet();
  Session rx(With(s, MTL_SESSION_RX));
  st20p_tx_ops o = OldSender(s.c);
  st20p_tx_handle tx = st20p_tx_create(g_mt, &o);
  ASSERT_NE(tx, nullptr);
  std::thread sender([&] {
    for (int i = 0; i < 100; i++) {
      st_frame* f = st20p_tx_get_frame(tx);
      ASSERT_NE(f, nullptr);
      Fill(f->addr[0], f->data_size, i, s.mask);
      st20p_tx_put_frame(tx, f);
    }
  });
  std::vector<int> got = Receive(rx.h, s);
  sender.join();
  EXPECT_ALMOST_ALL(got.size(), 100);
  st20p_tx_free(tx);
}

int OldReceive(const Stream& s, st20p_rx_handle rx) {
  int got = 0, last = -1;
  st20p_rx_set_block_timeout(rx, MTL_MS(1000));
  while (st_frame* f = st20p_rx_get_frame(rx)) {
    int number = Number(f->addr[0], f->data_size, s.mask);
    EXPECT_GT(number, last);
    last = number;
    got++;
    st20p_rx_put_frame(rx, f);
  }
  return got;
}

TEST(Loopback, NewSenderToOldReceiver) {
  Stream s = AllSet();
  st20p_rx_ops o = OldReceiver(s.c);
  st20p_rx_handle rx = st20p_rx_create(g_mt, &o);
  ASSERT_NE(rx, nullptr);
  Session tx(With(s, MTL_SESSION_TX));
  std::thread sender([&] { Send(tx.h, s, 0, 100); });
  int got = OldReceive(s, rx);
  sender.join();
  EXPECT_ALMOST_ALL(got, 100);
  st20p_rx_free(rx);
}

/* The old receiver throws packets away and asks for them again. */
TEST(Loopback, RetransmitOfTheSender) {
  Stream s = AllSet();
  s.c.flags = MTL_SESSION_FLAG_RETRANSMIT;
  st20p_rx_ops o = OldReceiver(s.c);
  o.flags |= ST20P_RX_FLAG_ENABLE_RTCP | ST20P_RX_FLAG_SIMULATE_PKT_LOSS;
  o.rtcp.burst_loss_max = 2;
  o.rtcp.sim_loss_rate = 0.001;
  st20p_rx_handle rx = st20p_rx_create(g_mt, &o);
  ASSERT_NE(rx, nullptr);
  Session tx(With(s, MTL_SESSION_TX));
  std::thread sender([&] { Send(tx.h, s, 0, 100); });
  int got = OldReceive(s, rx);
  sender.join();
  /* 458 packets each: without a retransmit half of the frames would be damaged */
  EXPECT_ALMOST_ALL(got, 100);
  st20p_rx_free(rx);
}

TEST(Loopback, AudioWithAnOldProgram) {
  Stream s = Audio();
  s.c.payload_type = 111;
  st30p_rx_ops o = {};
  o.port.num_port = 1;
  (void)snprintf(o.port.port[0], sizeof(o.port.port[0]), "%s", g_ports[0].c_str());
  inet_pton(AF_INET, "127.0.0.1", o.port.ip_addr[0]);
  o.port.udp_port[0] = s.c.leg[0].udp_port;
  o.port.payload_type = 111;
  o.fmt = ST30_FMT_PCM16;
  o.channel = 2;
  o.framebuff_cnt = 3;
  o.framebuff_size = 480 * 2 * 2;
  o.flags = ST30P_RX_FLAG_BLOCK_GET;
  st30p_rx_handle rx = st30p_rx_create(g_mt, &o);
  ASSERT_NE(rx, nullptr);
  Session tx(With(s, MTL_SESSION_TX));
  std::thread sender([&] { Send(tx.h, s, 0, 100); });
  int got = 0;
  while (st30_frame* f = st30p_rx_get_frame(rx)) {
    EXPECT_GE(Number(f->addr, f->data_size, s.mask), 0);
    got++;
    st30p_rx_put_frame(rx, f);
  }
  sender.join();
  EXPECT_ALMOST_ALL(got, 100);
  st30p_rx_free(rx);

  st30p_tx_ops t = {};
  t.port.num_port = 1;
  (void)snprintf(t.port.port[0], sizeof(t.port.port[0]), "%s", g_ports[0].c_str());
  inet_pton(AF_INET, "127.0.0.1", t.port.dip_addr[0]);
  t.port.udp_port[0] = s.c.leg[0].udp_port;
  t.port.payload_type = 111;
  t.fmt = ST30_FMT_PCM16;
  t.channel = 2;
  t.framebuff_cnt = 3;
  t.framebuff_size = 480 * 2 * 2;
  t.flags = ST30P_TX_FLAG_BLOCK_GET;
  Session new_rx(With(s, MTL_SESSION_RX));
  st30p_tx_handle old_tx = st30p_tx_create(g_mt, &t);
  ASSERT_NE(old_tx, nullptr);
  sender = std::thread([&] {
    for (int i = 0; i < 100; i++) {
      st30_frame* f = st30p_tx_get_frame(old_tx);
      ASSERT_NE(f, nullptr);
      Fill(f->addr, f->data_size, i, s.mask);
      st30p_tx_put_frame(old_tx, f);
    }
  });
  EXPECT_ALMOST_ALL(Receive(new_rx.h, s).size(), 100);
  sender.join();
  st30p_tx_free(old_tx);
}

/* An old receiver that knows only the documented defaults of the new sender. */
TEST(Loopback, DefaultsOfTheSender) {
  if (!PortIsFree(20000)) GTEST_SKIP() << "another program has the default port";
  Stream s = Video();
  s.c.leg[0].udp_port = 0;
  mtl_session_config known = s.c;
  known.leg[0].udp_port = 20000;
  known.payload_type = 96;
  st20p_rx_ops o = OldReceiver(known);
  st20p_rx_handle rx = st20p_rx_create(g_mt, &o);
  ASSERT_NE(rx, nullptr);
  Session tx(With(s, MTL_SESSION_TX));
  std::thread sender([&] { Send(tx.h, s, 0, 20); });
  int got = OldReceive(s, rx);
  sender.join();
  EXPECT_ALMOST_ALL(got, 20);
  st20p_rx_free(rx);
}

/* ---- the media time ---- */

constexpr uint64_t kFrame = MTL_MS(20); /* 50 fps, and 960 samples */

struct Result {
  mtl_cause cause;
  uint64_t media_index;
  int64_t margin_ns;
};
struct Arrival {
  uint64_t media_time;
  uint64_t media_index;
  uint64_t when; /* the time of the acquire */
};

/* One stream of the programme, with its content numbered from 0. */
struct Timed {
  explicit Timed(Stream kind, uint64_t delay) : stream(std::move(kind)) {
    if (stream.c.media == MTL_SESSION_AUDIO) stream.c.audio.frame_samples = 960;
    rx = std::make_unique<Session>(With(stream, MTL_SESSION_RX));
    mtl_session_config c = With(stream, MTL_SESSION_TX);
    c.delay_ns = delay;
    tx = std::make_unique<Session>(c);
    receiver = std::thread([this] {
      mtl_frame* f;
      for (;;) {
        bool last = stop;
        if (mtl_frame_acquire(rx->h, &f, last ? 0 : MTL_MS(50)) < 0) {
          if (last) break;
          continue;
        }
        int number = stream.c.media == MTL_SESSION_AUDIO
                         ? static_cast<uint16_t*>(f->addr[0])[0]
                         : Check(f, stream);
        got[number] = {f->media_time, f->media_index, mtl_ptp_read_time(g_mt)};
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
    });
  }
  ~Timed() {
    if (receiver.joinable()) Finish();
  }

  void Send(uint32_t number, uint64_t time) {
    mtl_frame* f = nullptr;
    ASSERT_EQ(mtl_frame_acquire(tx->h, &f, MTL_MS(1500)), 0) << mtl_last_error();
    Tell(f);
    if (stream.c.media == MTL_SESSION_AUDIO) {
      auto* p = static_cast<uint16_t*>(f->addr[0]);
      for (size_t i = 0; i < f->data_size / 2; i++) p[i] = number;
    } else {
      Fill(f->addr[0], f->data_size, number, stream.mask);
      stream.fill(f, number);
    }
    sent_in[f->addr[0]] = number;
    ASSERT_EQ(mtl_frame_submit(tx->h, f, time), 0) << mtl_last_error();
    ASSERT_EQ(mtl_frame_release(f), 0);
  }
  void Tell(const mtl_frame* f) {
    if (!sent_in.count(f->addr[0])) return;
    results[sent_in[f->addr[0]]] = {f->cause, f->media_index, f->margin_ns};
    sent_in.erase(f->addr[0]);
  }
  /* Waits for the last results and the last frames. */
  void Finish() {
    std::vector<mtl_frame*> all;
    mtl_frame* f;
    while (!sent_in.empty() && mtl_frame_acquire(tx->h, &f, MTL_MS(1500)) == 0) {
      Tell(f);
      all.push_back(f);
    }
    for (mtl_frame* frame : all) EXPECT_EQ(mtl_frame_release(frame), 0);
    EXPECT_TRUE(sent_in.empty()) << "a result is missing";
    Sleep(200);
    stop = true;
    receiver.join();
  }

  Stream stream;
  std::unique_ptr<Session> rx, tx;
  std::map<void*, uint32_t> sent_in; /* the number of the frame in each buffer */
  std::map<uint32_t, Result> results;
  std::map<uint32_t, Arrival> got;
  std::atomic<bool> stop{false};
  std::thread receiver;
};

typedef std::vector<std::unique_ptr<Timed>> Programme;
Programme OpenProgramme(uint64_t delay) {
  Programme p;
  p.emplace_back(new Timed(Video(), delay));
  p.emplace_back(new Timed(Compressed(), delay));
  p.emplace_back(new Timed(Anc(), delay));
  p.emplace_back(new Timed(Audio(), delay));
  return p;
}
const char* const kNames[] = {"video", "compressed", "anc", "audio"};

/* Frame `number` of content came with the time of frame k, and not before it was due. */
void ExpectArrival(const Timed& t, uint32_t number, uint64_t k, uint64_t delay) {
  auto it = t.got.find(number);
  if (it == t.got.end()) return; /* the kernel can drop packets: the caller counts */
  const Arrival& a = it->second;
  const uint64_t start = k * kFrame;
  EXPECT_EQ(a.media_time, start);
  if (t.stream.c.media == MTL_SESSION_AUDIO) {
    EXPECT_EQ(a.media_index, k * 960);
  } else {
    EXPECT_EQ(a.media_index, k);
  }
  EXPECT_GE(a.when, start + delay);
  EXPECT_LT(a.when, start + delay + MTL_MS(100)) << "much too late";
}

/* A receiver drops all that is older than the last frame. So one frame that is far too
 * early must not leave. */
TEST(LoopbackTime, AFrameThatIsTooEarlyIsRefusedAndTheRestArrives) {
  Programme p = OpenProgramme(0);
  for (size_t n = 0; n < p.size(); n++) {
    SCOPED_TRACE(kNames[n]);
    Timed& t = *p[n];
    uint64_t k0 = mtl_ptp_read_time(g_mt) / kFrame + 5;
    for (uint32_t i = 0; i < 50; i++) {
      if (i == 5) {
        mtl_frame* f = nullptr;
        ASSERT_EQ(mtl_frame_acquire(t.tx->h, &f, MTL_MS(1500)), 0);
        t.Tell(f);
        EXPECT_EQ(mtl_frame_submit(t.tx->h, f, (k0 + i) * kFrame + MTL_MS(3600000)),
                  -ERANGE);
        ASSERT_EQ(mtl_frame_release(f), 0);
      }
      t.Send(i, (k0 + i) * kFrame);
    }
    t.Finish();
    EXPECT_ALMOST_ALL(t.got.size(), 50);
    EXPECT_EQ(t.got.count(49), 1u);
  }
}

/* One start time for all: each frame has the same media time and, on the clock of 90 kHz,
 * the same RTP timestamp. */
TEST(LoopbackTime, OneStartForAllMedia) {
  for (uint64_t delay : {uint64_t{0}, kFrame, 2 * kFrame}) {
    SCOPED_TRACE(delay);
    Programme p = OpenProgramme(delay);
    uint64_t start = mtl_common_start(kRate, mtl_ptp_read_time(g_mt) + MTL_MS(100));
    uint64_t k0 = mtl_index_at(kRate, start);
    for (uint32_t i = 0; i < 50; i++)
      for (auto& t : p) t->Send(i, mtl_media_time(kRate, k0 + i));
    for (size_t n = 0; n < p.size(); n++) {
      SCOPED_TRACE(kNames[n]);
      p[n]->Finish();
      EXPECT_ALMOST_ALL(p[n]->got.size(), 50);
      EXPECT_EQ(p[n]->results.size(), 50u);
      for (uint32_t i = 0; i < 50; i++) {
        ExpectArrival(*p[n], i, k0 + i, delay);
        EXPECT_EQ(p[n]->results[i].cause, MTL_CAUSE_NONE) << i;
        EXPECT_GT(p[n]->results[i].margin_ns, 0) << i;
        EXPECT_EQ(p[n]->results[i].media_index, (k0 + i) * (n == 3 ? 960 : 1));
      }
    }
  }
}

/* Frames whose moment has passed, that are second for their moment, or go back are
 * missing at the receiver. The next one is on time. */
TEST(LoopbackTime, LateFramesAreMissingAndTheNextIsOnTime) {
  Programme p = OpenProgramme(kFrame);
  uint64_t k0 = mtl_ptp_read_time(g_mt) / kFrame + 5;
  auto offset = [](uint32_t i) { /* in frames */
                                 if (i % 10 == 4) return -50;
                                 if (i % 10 == 6)
                                   return -1; /* the moment of the frame before */
                                 if (i % 10 == 8) return -3;
                                 return 0;
  };
  for (uint32_t i = 0; i < 50; i++)
    for (auto& t : p) t->Send(i, (k0 + i + offset(i)) * kFrame);
  for (size_t n = 0; n < p.size(); n++) {
    SCOPED_TRACE(kNames[n]);
    p[n]->Finish();
    size_t good = 0;
    for (uint32_t i = 0; i < 50; i++) {
      const Result& r = p[n]->results[i];
      if (offset(i)) {
        EXPECT_EQ(r.cause, offset(i) == -1 ? MTL_CAUSE_SAME_TIME : MTL_CAUSE_LATE) << i;
        EXPECT_FALSE(p[n]->got.count(i)) << i;
        if (offset(i) != -1) {
          EXPECT_LT(r.margin_ns, 0) << i;
        }
      } else {
        good++;
        EXPECT_EQ(r.cause, MTL_CAUSE_NONE) << i;
        ExpectArrival(*p[n], i, k0 + i, kFrame);
      }
    }
    EXPECT_ALMOST_ALL(p[n]->got.size(), good);
  }
}

/* A jump ahead of half a second is waited for. */
TEST(LoopbackTime, AJumpAheadIsWaitedFor) {
  Programme p = OpenProgramme(0);
  uint64_t k0 = mtl_ptp_read_time(g_mt) / kFrame + 5;
  for (uint32_t i = 0; i < 20; i++)
    for (auto& t : p) t->Send(i, (k0 + i + (i >= 10 ? 25 : 0)) * kFrame);
  for (size_t n = 0; n < p.size(); n++) {
    SCOPED_TRACE(kNames[n]);
    p[n]->Finish();
    EXPECT_ALMOST_ALL(p[n]->got.size(), 20);
    for (uint32_t i = 0; i < 20; i++) {
      EXPECT_EQ(p[n]->results[i].cause, MTL_CAUSE_NONE) << i;
      ExpectArrival(*p[n], i, k0 + i + (i >= 10 ? 25 : 0), 0);
    }
  }
}

/* With MTL_DELAY_ANY a time of an hour ago, or in an hour, is only the RTP timestamp. */
TEST(LoopbackTime, AnyDelaySendsAtOnce) {
  Programme p = OpenProgramme(MTL_DELAY_ANY);
  uint64_t now = mtl_ptp_read_time(g_mt);
  uint64_t k0 = now / kFrame;
  /* in frames. A receiver drops a frame that is before the last one. */
  auto hour = [](uint32_t i) { return i < 10 ? -180000 : 180000; };
  for (uint32_t i = 0; i < 20; i++)
    for (auto& t : p) t->Send(i, (k0 + i + hour(i)) * kFrame);
  for (size_t n = 0; n < p.size(); n++) {
    SCOPED_TRACE(kNames[n]);
    p[n]->Finish();
    EXPECT_ALMOST_ALL(p[n]->got.size(), 20);
    for (uint32_t i = 0; i < 20; i++) {
      EXPECT_EQ(p[n]->results[i].cause, MTL_CAUSE_NONE) << i;
      EXPECT_EQ(p[n]->results[i].margin_ns, 0) << i;
      if (!p[n]->got.count(i)) continue;
      const Arrival& a = p[n]->got[i];
      EXPECT_EQ(a.media_time, (k0 + i + hour(i)) * kFrame);
      EXPECT_LT(a.when, now + (i + 10) * kFrame);
    }
  }
}

/* The margin is what the codec leaves: 10 ms of the 20 ms, and the start of the picture
 * in its frame time. */
TEST(LoopbackTime, TheMarginIsAfterTheCodec) {
  Stream s = Compressed();
  s.c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  s.fill = [](mtl_frame*, uint32_t) {};
  s.number = [](const mtl_frame* f) { return Number(f->addr[0], 100000, 0xffff); };
  s.check = [](const mtl_frame*, uint32_t) {};
  mtl_session_config c = With(s, MTL_SESSION_TX);
  mtl_session_handle tx = nullptr;
  if (mtl_session_create(g_mt, &c, &tx) < 0)
    GTEST_SKIP() << "no st22 sample plugin: " << mtl_last_error();
  EXPECT_EQ(mtl_session_free(tx), 0);

  Timed t(s, kFrame);
  uint64_t k0 = mtl_ptp_read_time(g_mt) / kFrame + 5;
  for (uint32_t i = 0; i < 30; i++) {
    while (mtl_ptp_read_time(g_mt) < (k0 + i) * kFrame) usleep(100);
    t.Send(i, (k0 + i - (i == 20)) * kFrame); /* the picture was made just now */
  }
  t.Finish();
  EXPECT_ALMOST_ALL(t.got.size(), 29);
  for (uint32_t i = 0; i < 30; i++) {
    if (i == 20) continue;
    EXPECT_EQ(t.results[i].cause, MTL_CAUSE_NONE) << i;
    EXPECT_GT(t.results[i].margin_ns, 0) << i;
    EXPECT_LT(t.results[i].margin_ns, MTL_MS(11)) << i;
    ExpectArrival(t, i, k0 + i, kFrame);
  }
  EXPECT_EQ(t.results[20].cause, MTL_CAUSE_SAME_TIME);
}

/* ---- the status ---- */

mtl_session_status StatusOf(mtl_session_handle h) {
  mtl_session_status t = {};
  EXPECT_GE(mtl_session_check(h, &t, sizeof(t)), 0) << mtl_last_error();
  uint64_t bad = 0;
  for (uint64_t n : t.frames_by_cause) bad += n;
  EXPECT_EQ(bad, t.frames_bad);
  EXPECT_EQ(t.frames_ok + bad + t.frames_under_way, t.frames_total);
  return t;
}

/* Reads the status all the time. No number goes back, and not more frames are under way
 * than there are, but for those that go on while it reads. */
struct Monitor {
  explicit Monitor(mtl_session_handle h)
      : thread([this, h] {
          mtl_session_status before = StatusOf(h);
          while (!stop) {
            mtl_session_status t = StatusOf(h);
            EXPECT_GE(t.frames_total, before.frames_total);
            EXPECT_GE(t.frames_ok, before.frames_ok);
            EXPECT_GE(t.frames_bad, before.frames_bad);
            for (int i = 0; i < MTL_CAUSE_SLOTS; i++)
              EXPECT_GE(t.frames_by_cause[i], before.frames_by_cause[i]) << i;
            EXPECT_GE(t.leg[0].pkts, before.leg[0].pkts);
            EXPECT_GE(t.leg[0].bytes, before.leg[0].bytes);
            EXPECT_LE(t.frames_under_way, 3 + (t.frames_total - before.frames_total));
            before = t;
            reads++;
            usleep(100); /* MTL needs the CPU too */
          }
        }) {
  }
  ~Monitor() {
    stop = true;
    thread.join();
    EXPECT_GT(reads, 100u);
  }
  std::atomic<bool> stop{false};
  uint64_t reads = 0;
  std::thread thread;
};

/* All media, with late frames: the status, the results of the frames, and what arrived
 * say the same. */
TEST(LoopbackStatus, AddsUpWhileFramesFlow) {
  Programme p = OpenProgramme(kFrame);
  std::vector<std::unique_ptr<Monitor>> monitors;
  for (auto& t : p) {
    monitors.emplace_back(new Monitor(t->tx->h));
    monitors.emplace_back(new Monitor(t->rx->h));
  }
  uint64_t k0 = mtl_ptp_read_time(g_mt) / kFrame + 5;
  for (uint32_t i = 0; i < 100; i++)
    for (auto& t : p) t->Send(i, (k0 + i - (i % 10 == 4 ? 50 : i % 10 == 7)) * kFrame);
  for (auto& t : p) t->Finish();
  monitors.clear();
  for (size_t n = 0; n < p.size(); n++) {
    SCOPED_TRACE(kNames[n]);
    std::map<int, uint64_t> causes;
    for (auto& [i, result] : p[n]->results) {
      causes[result.cause]++;
      if (i % 10 != 4 && i % 10 != 7) {
        EXPECT_EQ(result.cause, MTL_CAUSE_NONE) << i << " margin " << result.margin_ns;
      }
    }
    mtl_session_status t = StatusOf(p[n]->tx->h);
    EXPECT_EQ(t.frames_total, 100u);
    EXPECT_EQ(t.frames_ok, causes[MTL_CAUSE_NONE]);
    EXPECT_EQ(t.frames_ok, 80u);
    EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_LATE], causes[MTL_CAUSE_LATE]);
    EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_SAME_TIME], causes[MTL_CAUSE_SAME_TIME]);
    EXPECT_EQ(t.frames_under_way, 0u);

    mtl_session_status r = StatusOf(p[n]->rx->h);
    EXPECT_EQ(r.frames_ok, p[n]->got.size());
    EXPECT_EQ(r.frames_under_way, 0u);
    if (r.frames_ok < 80) continue; /* the kernel dropped a packet */
    /* those that were not sent are no loss here: the numbers of the packets go on */
    EXPECT_EQ(r.frames_total, 80u);
    EXPECT_EQ(r.frames_bad, 0u);
    EXPECT_EQ(r.leg[0].pkts, t.leg[0].pkts);
    EXPECT_EQ(r.leg[0].pkts_missing, 0u);
    EXPECT_EQ(r.pkts_lost, 0u);
  }
}

/* A program that holds all frames: MTL counts each one that it had no room for. For audio
 * and ANC it knows them only when the next ones come. */
TEST(LoopbackStatus, SlowReceiver) {
  for (const Stream& s : {Video(), Compressed(), Audio(), Anc()}) {
    SCOPED_TRACE(s.c.media);
    Session rx(With(s, MTL_SESSION_RX));
    Session tx(With(s, MTL_SESSION_TX));
    Monitor monitor(rx.h);
    std::thread sender([&] { Send(tx.h, s, 0, 40); });
    mtl_frame* f[3];
    for (auto& frame : f)
      ASSERT_EQ(mtl_frame_acquire(rx.h, &frame, MTL_MS(1000)), 0) << mtl_last_error();
    sender.join();
    Sleep(200);
    mtl_session_status t = StatusOf(rx.h);
    EXPECT_EQ(t.frames_ok, 3u);
    EXPECT_EQ(t.frames_under_way, 0u);
    for (auto& frame : f) EXPECT_EQ(mtl_frame_release(frame), 0);
    sender = std::thread([&] { Send(tx.h, s, 40, 6); });
    ASSERT_EQ(mtl_frame_acquire(rx.h, &f[0], MTL_MS(1000)), 0);
    uint64_t missing = f[0]->missing_before;
    EXPECT_FALSE(f[0]->new_start);
    do EXPECT_EQ(mtl_frame_release(f[0]), 0);
    while (!mtl_frame_acquire(rx.h, &f[0], MTL_MS(300)));
    sender.join();
    t = StatusOf(rx.h);
    /* and the slots between both senders, in which nothing was sent */
    EXPECT_GE(t.frames_by_cause[MTL_CAUSE_NO_BUFFER], 36u);
    EXPECT_GE(missing, (s.c.media == MTL_SESSION_AUDIO ? 480u : 1u) * 36);
  }
}

/* Of 12 frames two have a gap. */
TEST(LoopbackStatus, LossOfPackets) {
  for (bool incomplete : {false, true}) {
    SCOPED_TRACE(incomplete);
    mtl_session_config c = PacketConfig();
    c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
    Session rx(c);
    PacketSender sender(c.leg[0].udp_port, 96, 1);
    uint64_t good = 0, damaged = 0;
    {
      Monitor monitor(rx.h);
      for (int i = 0; i < 12; i++) {
        sender.Frame(i % 5 == 2 && i < 10 ? std::set<int>{5, 100} : std::set<int>{});
        mtl_frame* f;
        while (mtl_frame_acquire(rx.h, &f, MTL_MS(10)) == 0) {
          (f->cause ? damaged : good)++;
          EXPECT_EQ(mtl_frame_release(f), 0);
        }
      }
    }
    mtl_session_status t = StatusOf(rx.h);
    EXPECT_EQ(good, 10u);
    EXPECT_EQ(damaged, incomplete ? 2u : 0u);
    EXPECT_EQ(t.frames_ok, good);
    EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_PACKET_LOSS], 2u);
    EXPECT_EQ(t.frames_total, 12u);
    EXPECT_EQ(t.leg[0].pkts, 12u * 270 - 4);
    EXPECT_EQ(t.leg[0].bytes, t.leg[0].pkts * (42 + 20 + 1200));
    EXPECT_EQ(t.leg[0].pkts_missing, 4u);
    EXPECT_EQ(t.pkts_lost, 4u);
  }
}

/* A sender that pauses, or ends and begins again, loses nothing. */
TEST(LoopbackStatus, PauseAndRestart) {
  for (const Stream& s : {Video(), Compressed(), Audio(), Anc()}) {
    SCOPED_TRACE(s.c.media);
    Session rx(With(s, MTL_SESSION_RX));
    std::vector<int> got;
    uint64_t missing = 0, starts = 0, index = 0;
    const uint64_t step = s.c.media == MTL_SESSION_AUDIO ? 480 : 1;
    auto run = [&](mtl_session_handle tx, uint32_t first) {
      std::thread sender([&] { Send(tx, s, first, 12); });
      mtl_frame* f;
      while (mtl_frame_acquire(rx.h, &f, MTL_MS(300)) == 0) {
        EXPECT_EQ(f->cause, 0);
        got.push_back(0);
        /* the time goes on without a step */
        if (!f->new_start) missing += f->media_index - index - step - f->missing_before;
        index = f->media_index;
        starts += f->new_start;
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
      sender.join();
    };
    mtl_session_status t;
    {
      Session tx(With(s, MTL_SESSION_TX));
      run(tx.h, 0);
      Sleep(1200);
      run(tx.h, 12);
      EXPECT_EQ(mtl_session_drain(tx.h, MTL_MS(1500)), 0);
      t = StatusOf(rx.h);
      EXPECT_EQ(t.restarts, 0u);
      EXPECT_EQ(t.frames_bad, 0u) << t.text;
      EXPECT_EQ(t.pkts_lost, 0u);
      EXPECT_EQ(starts, 1u);
    }
    Session tx(With(s, MTL_SESSION_TX));
    run(tx.h, 24);
    t = StatusOf(rx.h);
    EXPECT_EQ(t.restarts, 1u);
    EXPECT_EQ(starts, 1u) << "its clock is the same";
    EXPECT_EQ(t.frames_bad, 0u) << t.text;
    EXPECT_EQ(t.pkts_lost, 0u);
    EXPECT_EQ(missing, 0u);
    EXPECT_GE(got.size(), 34u);
    EXPECT_LE(got.size(), 38u); /* AUDIO: the last one of each part ends with silence */
  }
}

/* From one sender to another and back, while both send: the first frame from the other
 * one is a new start, and nothing is wrong with a sender. */
TEST(LoopbackStatus, AnUpdateIsNoRestart) {
  for (const Stream& kind : {Video(), Compressed(), Audio(), Anc()})
    for (bool incomplete : {false, true}) {
      if (incomplete && kind.c.media == MTL_SESSION_COMPRESSED) continue;
      SCOPED_TRACE(testing::Message()
                   << kind.c.media << (incomplete ? " incomplete" : ""));
      Stream from[2] = {kind, kind};
      from[1].c.leg[0].udp_port = NextPort();
      Session tx0(With(from[0], MTL_SESSION_TX)), tx1(With(from[1], MTL_SESSION_TX));
      mtl_session_config c = With(from[0], MTL_SESSION_RX);
      c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
      Session rx(c);
      std::atomic<bool> stop{false};
      /* the first byte tells the sender. Not at the same moment of a frame */
      auto send = [&](mtl_session_handle tx, uint8_t who) {
        Sleep(who * 7);
        while (!stop) {
          mtl_frame* f = nullptr;
          ASSERT_EQ(mtl_frame_acquire(tx, &f, MTL_MS(1000)), 0) << mtl_last_error();
          if (kind.c.media == MTL_SESSION_ANC) kind.fill(f, 0);
          memset(f->addr[0], who + 1, f->data_size);
          EXPECT_EQ(mtl_frame_submit(tx, f, 0), 0) << mtl_last_error();
          EXPECT_EQ(mtl_frame_release(f), 0);
        }
      };
      std::thread sender0(send, tx0.h, 0), sender1(send, tx1.h, 1);
      int last = -1;
      for (int part = 0; part < 4; part++) {
        SCOPED_TRACE(part);
        c.leg[0].udp_port = from[part % 2].c.leg[0].udp_port;
        ASSERT_EQ(mtl_session_update(rx.h, &c), 0) << mtl_last_error();
        int starts = 0;
        bool started = false;
        for (int i = 0; i < 15; i++) {
          mtl_frame* f = nullptr;
          ASSERT_EQ(mtl_frame_acquire(rx.h, &f, MTL_MS(1000)), 0) << mtl_last_error();
          auto* p = static_cast<const uint8_t*>(f->addr[0]);
          int who = p[f->data_size - 1];
          if (!f->cause) {
            EXPECT_TRUE(p[0] == who || !p[0] || !who) << "of both senders";
          }
          starts += f->new_start;
          if (f->new_start) {
            EXPECT_EQ(f->missing_before, 0u);
          }
          started |= f->new_start; /* also a damaged one, or silence */
          if (who && !f->cause) {
            if (last > 0) {
              EXPECT_EQ(who != last, started) << "frame " << i;
            }
            last = who;
            started = false;
          }
          EXPECT_EQ(mtl_frame_release(f), 0);
        }
        EXPECT_EQ(starts, 1);
        mtl_session_status t = {};
        EXPECT_EQ(mtl_session_check(rx.h, &t, sizeof(t)) &
                      (MTL_PROBLEM_RESTARTED | MTL_PROBLEM_REFUSED),
                  0)
            << t.text;
        EXPECT_EQ(t.restarts, 0u);
      }
      stop = true;
      sender0.join();
      sender1.join();
    }
}

/* 1 ms of stereo PCM16, each byte the same. */
void SendAudio(int fd, uint16_t port, uint16_t seq, uint32_t rtp, uint8_t value) {
  std::vector<uint8_t> p(12 + 48 * 4, value);
  const uint8_t header[] = {0x80,
                            97,
                            (uint8_t)(seq >> 8),
                            (uint8_t)seq,
                            (uint8_t)(rtp >> 24),
                            (uint8_t)(rtp >> 16),
                            (uint8_t)(rtp >> 8),
                            (uint8_t)rtp,
                            0,
                            0,
                            0,
                            1};
  memcpy(p.data(), header, sizeof(header));
  sockaddr_in to = {};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
  sendto(fd, p.data(), p.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
}

/* A sender that changes its address begins with number 0 again, in the middle of a frame.
 * The part that the receiver has is no good frame. It was one with silence, but only in
 * each second half of the numbers of the RTP timestamp, 12 hours. */
TEST(LoopbackStatus, AnUpdateInTheMiddleOfAnAudioFrame) {
  for (uint32_t rtp : {0x10000000u, 0x90000000u})
    for (bool incomplete : {false, true}) {
      SCOPED_TRACE(testing::Message() << rtp << (incomplete ? " incomplete" : ""));
      Stream s = Audio();
      mtl_session_config c = With(s, MTL_SESSION_RX);
      c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
      c.frame_count = 8;
      Session rx(c);
      int fd = socket(AF_INET, SOCK_DGRAM, 0);
      for (int i = 0; i < 13; i++)
        SendAudio(fd, c.leg[0].udp_port, 500 + i, rtp + i * 48, 1);
      Sleep(20);
      c.leg[0].udp_port = NextPort();
      ASSERT_EQ(mtl_session_update(rx.h, &c), 0) << mtl_last_error();
      for (int i = 0; i < 20; i++)
        SendAudio(fd, c.leg[0].udp_port, i, rtp + (i + 40) * 48, 2);
      close(fd);
      std::vector<std::string> got;
      mtl_frame* f;
      while (mtl_frame_acquire(rx.h, &f, MTL_MS(200)) == 0) {
        auto* p = static_cast<const uint8_t*>(f->addr[0]);
        std::ostringstream text;
        text << int{p[0]} << int{p[f->data_size - 1]} << (f->cause ? " lost" : "")
             << (f->new_start ? " new" : "");
        got.push_back(text.str());
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
      std::vector<std::string> right = {"11 new", "22 new", "22"};
      if (incomplete) right.insert(right.begin() + 1, "10 lost");
      EXPECT_EQ(got, right);
      mtl_session_status t = StatusOf(rx.h);
      EXPECT_EQ(t.frames_ok, 3u);
      EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_PACKET_LOSS], 1u);
      EXPECT_EQ(t.restarts, 0u);
    }
}

/* A sender that begins again with a clock that is 37 s behind, TAI against UTC. */
TEST(LoopbackStatus, TheSenderGoesBack) {
  mtl_session_config c = PacketConfig();
  Session rx(c);
  PacketSender sender(c.leg[0].udp_port, 96, 1);
  auto send = [&](int count) {
    int got = 0;
    for (int i = 0; i < count; i++) {
      sender.Frame({});
      mtl_frame* f;
      while (mtl_frame_acquire(rx.h, &f, MTL_MS(15)) == 0) {
        got++;
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
    }
    return got;
  };
  EXPECT_EQ(send(5), 5);
  sender.rtp_ -= 37 * 90000;
  sender.seq_ = 7;
  EXPECT_GE(send(20), 17);
  mtl_session_status t = {};
  EXPECT_EQ(mtl_session_check(rx.h, &t, sizeof(t)) & MTL_PROBLEM_RESTARTED,
            MTL_PROBLEM_RESTARTED)
      << t.text;
  EXPECT_EQ(t.restarts, 1u);
}

/* The numbers of the packets tell what of the pause is a loss. */
TEST(LoopbackStatus, ALossInAPause) {
  mtl_session_config c = PacketConfig();
  Session rx(c);
  PacketSender sender(c.leg[0].udp_port, 96, 1);
  uint64_t missing = 0;
  auto send = [&] {
    for (int i = 0; i < 4; i++) {
      sender.Frame({});
      mtl_frame* f;
      while (mtl_frame_acquire(rx.h, &f, MTL_MS(15)) == 0) {
        missing += f->missing_before;
        EXPECT_FALSE(f->new_start && f->missing_before);
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
    }
  };
  send();
  Sleep(1200);
  sender.rtp_ += 90000 / 50 * 60; /* of these 60 frames two were sent */
  sender.seq_ += 2 * PacketSender::kLines;
  send();
  mtl_session_status t = StatusOf(rx.h);
  EXPECT_EQ(missing, 60u);
  EXPECT_EQ(t.frames_ok, 8u);
  EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_PACKET_LOSS], 2u);
  EXPECT_EQ(t.pkts_lost, 2u * PacketSender::kLines);
  EXPECT_EQ(t.leg[0].pkts_missing, 2u * PacketSender::kLines);
  EXPECT_EQ(t.restarts, 0u);
}

/* Above 40 Gb/s a second core takes packets. The session does not count these for the
 * leg. */
TEST(LoopbackStatus, ASecondPacketCore) {
  mtl_session_config c = PacketConfig();
  c.video.width = 7680;
  c.video.height = 4320;
  c.video.fps = {60000, 1001};
  c.video.wire_fmt = ST20_FMT_YUV_444_10BIT;
  c.video.frame_fmt = ST_FRAME_FMT_YUV444RFC4175PG4BE10;
  c.frame_count = 2;
  Session rx(c);
  PacketSender sender(c.leg[0].udp_port, 96, 1);
  sender.Frame({});
  Sleep(50);
  mtl_session_status t = {};
  ASSERT_GE(mtl_session_check(rx.h, &t, sizeof(t)), 0);
  EXPECT_TRUE(t.uncounted);
  EXPECT_EQ(t.leg[0].pkts, 0u) << "of 270";
  EXPECT_EQ(t.frames_total, 0u);
}

/* The layer itself drops the damaged ANC frames. */
TEST(LoopbackStatus, LossOfAncPackets) {
  for (bool incomplete : {false, true}) {
    SCOPED_TRACE(incomplete);
    Stream s = Anc();
    s.c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
    Session rx(With(s, MTL_SESSION_RX));
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    for (int frame = 0; frame < 5; frame++) {
      for (int i = 0; i < 3; i++)
        if (frame != 1 || i != 1)
          SendAnc(fd, s.c.leg[0].udp_port, frame * 3 + i, 90000 + frame * 1800, i == 2);
      mtl_frame* f;
      while (mtl_frame_acquire(rx.h, &f, MTL_MS(20)) == 0)
        EXPECT_EQ(mtl_frame_release(f), 0);
    }
    close(fd);
    mtl_session_status t = StatusOf(rx.h);
    EXPECT_EQ(t.frames_total, 5u);
    EXPECT_EQ(t.frames_ok, 4u);
    EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_PACKET_LOSS], 1u);
    EXPECT_EQ(t.leg[0].pkts, 14u);
    EXPECT_EQ(t.leg[0].pkts_missing, 1u);
    EXPECT_EQ(t.pkts_lost, 1u);
  }
}

/* The memory of the receiver has room for one ANC packet. Each fourth frame has only one.
 */
TEST(LoopbackStatus, AncWithoutRoom) {
  Stream s = Anc();
  mtl_session_config c = With(s, MTL_SESSION_RX);
  c.anc.max_size = 210;
  c.flags = MTL_SESSION_FLAG_INCOMPLETE;
  Session rx(c);
  Session tx(With(s, MTL_SESSION_TX));
  std::thread sender([&] { Send(tx.h, s, 0, 8); });
  int got = 0;
  mtl_frame* f;
  while (mtl_frame_acquire(rx.h, &f, MTL_MS(300)) == 0) {
    got++;
    EXPECT_EQ(f->anc_meta_num, 1u);
    bool fits = static_cast<uint8_t*>(f->addr[0])[0] % 4 == 0;
    EXPECT_EQ(f->cause, fits ? MTL_CAUSE_NONE : MTL_CAUSE_BAD_DATA);
    EXPECT_EQ(mtl_frame_release(f), 0);
  }
  sender.join();
  EXPECT_EQ(got, 8);
  EXPECT_EQ(StatusOf(rx.h).frames_by_cause[MTL_CAUSE_BAD_DATA], 6u);
}

/* What a program sees that has a wrong address, or a sender with another format. */
TEST(LoopbackStatus, ProblemsComeAndGo) {
  Stream s = Video();
  mtl_session_config c = With(s, MTL_SESSION_RX);
  c.payload_type = 100;
  c.wake_fd = eventfd(0, EFD_NONBLOCK);
  Session rx(c);
  mtl_session_status t = {};
  EXPECT_EQ(mtl_session_check(rx.h, &t, sizeof(t)), 0) << t.text << ": it is new";
  auto wait_for = [&](int bits) {
    int now = -1;
    for (int i = 0; i < 40 && now != bits; i++) {
      pollfd p = {c.wake_fd, POLLIN, 0};
      poll(&p, 1, 100);
      uint64_t n;
      if (read(c.wake_fd, &n, sizeof(n)) < 0) continue; /* look only if it says so */
      mtl_frame* f = nullptr;
      while (!mtl_frame_acquire(rx.h, &f, 0)) EXPECT_EQ(mtl_frame_release(f), 0);
      now = mtl_session_check(rx.h, &t, sizeof(t));
    }
    EXPECT_EQ(now, bits) << t.text;
  };
  wait_for(MTL_PROBLEM_NO_PACKETS);
  EXPECT_THAT(t.text, HasSubstr("NO_PACKETS: nothing from 127.0.0.1:"));
  mtl_frame* f = nullptr;
  EXPECT_EQ(mtl_frame_acquire(rx.h, &f, 0), -ETIMEDOUT);
  EXPECT_THAT(mtl_last_error(), HasSubstr("NO_PACKETS: nothing from"));
  Session tx(With(s, MTL_SESSION_TX)); /* payload type 96 */
  Send(tx.h, s, 0, 3);
  wait_for(MTL_PROBLEM_NO_PACKETS | MTL_PROBLEM_REFUSED);
  EXPECT_THAT(t.text, HasSubstr("packets come to 127.0.0.1:"));
  wait_for(MTL_PROBLEM_NO_PACKETS);
  s.c.payload_type = 100;
  Session right(With(s, MTL_SESSION_TX));
  std::thread sender([&] { Send(right.h, s, 0, 30); });
  wait_for(0);
  EXPECT_THAT(t.text, HasSubstr("ok: "));
  sender.join();
  EXPECT_EQ(mtl_session_check(right.h, &t, sizeof(t)), 0) << t.text;
  close(c.wake_fd);
}

/* The sender goes on by itself after each outage of its only port, and tells of it. */
TEST(LoopbackStatus, ThePortGoesAndComes) {
  for (const Stream& s : {Video(), Compressed(), Audio(), Anc()}) {
    SCOPED_TRACE(s.c.media);
    Session tx(With(s, MTL_SESSION_TX));
    std::atomic<bool> stop{false};
    std::thread sender([&] {
      while (!stop) {
        mtl_frame* f = nullptr;
        int ret = mtl_frame_acquire(tx.h, &f, MTL_MS(100));
        if (ret == -ETIMEDOUT) continue; /* for 1 s MTL waits for the port */
        ASSERT_EQ(ret, 0) << mtl_last_error();
        Fill(f->addr[0], f->data_size, 1, s.mask);
        s.fill(f, 1);
        EXPECT_EQ(mtl_frame_submit(tx.h, f, 0), 0) << mtl_last_error();
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
    });
    mtl_session_status t = {};
    auto wait_for = [&](int bits, const char* text) {
      int now = 0;
      for (int i = 0; i < 40 && (now & bits) != bits; i++) {
        Sleep(100);
        now = mtl_session_check(tx.h, &t, sizeof(t));
      }
      EXPECT_EQ(now & bits, bits) << t.text;
      EXPECT_THAT(t.text, HasSubstr(text));
      EXPECT_FALSE(now & (MTL_PROBLEM_FAILED | MTL_PROBLEM_RESTARTED)) << t.text;
    };
    auto wait_for_ok = [&] {
      int now = -1;
      for (int i = 0; i < 40 && now; i++) {
        Sleep(100);
        now = mtl_session_check(tx.h, &t, sizeof(t));
      }
      EXPECT_EQ(now, 0) << t.text;
      uint64_t ok = t.frames_ok;
      Sleep(500);
      EXPECT_GT(StatusOf(tx.h).frames_ok, ok + 10);
    };
    wait_for_ok();
    g_link_down = "lo";
    wait_for(MTL_PROBLEM_LINK | MTL_PROBLEM_LOST, "LINK: port kernel:lo of leg 0");
    Sleep(1500);
    g_link_down = nullptr;
    wait_for_ok();
    g_no_route = s.c.leg[0].udp_port;
    wait_for(MTL_PROBLEM_LOST, "not sent by the port");
    Sleep(1500);
    wait_for(MTL_PROBLEM_LOST, "takes no packets for 127.0.0.1, maybe it has no route");
    g_no_route = 0;
    wait_for_ok();
    stop = true;
    sender.join();
  }
}

/* ---- two legs ---- */

/* From each port to itself. */
class TwoLegs : public ::testing::Test {
 protected:
  void SetUp() override {
    if (g_ports.size() < 2) GTEST_SKIP() << "MTL_PORTS has only one port";
  }
  void SetLegs(Stream* s) {
    for (int i = 0; i < 2; i++) {
      uint8_t ip[MTL_IP_ADDR_LEN], mask[MTL_IP_ADDR_LEN], gateway[MTL_IP_ADDR_LEN];
      ASSERT_EQ(mtl_port_ip_info(g_mt, (mtl_port)i, ip, mask, gateway), 0);
      s->c.leg[i].ip = inet_ntop(AF_INET, ip, text_[i], sizeof(text_[i]));
      s->c.leg[i].udp_port = NextPort();
    }
  }

 private:
  char text_[2][INET_ADDRSTRLEN];
};

TEST_F(TwoLegs, BothWork) {
  Stream s = Video();
  SetLegs(&s);
  Session rx(With(s, MTL_SESSION_RX));
  Session tx(With(s, MTL_SESSION_TX));
  std::thread sender([&] { Send(tx.h, s, 0, 50); });
  EXPECT_ALMOST_ALL(Receive(rx.h, s).size(), 50);
  sender.join();
  mtl_session_status status = StatusOf(rx.h);
  for (const auto& leg : status.leg) EXPECT_GT(leg.pkts, 50u);
}

/* The frames go on, but for one or two at the moment of the change, and the sender tells
 * of the dead leg until it works again. AUDIO and ANC try a new queue first, for 1 s. */
TEST_F(TwoLegs, OneIsDead) {
  const std::string interface = g_ports[1].substr(g_ports[1].find(':') + 1);
  for (Stream s : {Video(), Compressed(), Audio(), Anc()}) {
    for (bool link : {false, true}) {
      SCOPED_TRACE(testing::Message() << s.c.media << (link ? " no link" : " no route"));
      SetLegs(&s);
      Session rx(With(s, MTL_SESSION_RX));
      Session tx(With(s, MTL_SESSION_TX));
      Send(tx.h, s, 0, 10);
      (void)Receive(rx.h, s);
      if (link)
        g_link_down = interface.c_str();
      else
        g_no_route = s.c.leg[1].udp_port;
      const int count = s.c.media == MTL_SESSION_AUDIO ? 260 : 150;
      std::thread sender([&] { Send(tx.h, s, 10, count); });
      std::vector<int> got = Receive(rx.h, s);
      sender.join();
      mtl_session_status t = {};
      EXPECT_EQ(mtl_session_check(tx.h, &t, sizeof(t)) & ~MTL_PROBLEM_LOST,
                link ? MTL_PROBLEM_LINK : MTL_PROBLEM_ONE_LEG)
          << t.text;
      EXPECT_THAT(t.text, HasSubstr(link ? "of leg 1 has no link"
                                         : "of leg 1 takes no packets for "));
      EXPECT_LE(t.frames_bad, 2u);
      EXPECT_ALMOST_ALL(got.size(), count);
      uint64_t pkts = t.leg[1].pkts;
      g_link_down = nullptr;
      g_no_route = 0;
      Sleep(200);
      Send(tx.h, s, 0, 20);
      Sleep(1200);
      (void)mtl_session_check(tx.h, &t, sizeof(t));
      EXPECT_EQ(mtl_session_check(tx.h, &t, sizeof(t)), 0) << t.text;
      EXPECT_GT(t.leg[1].pkts, pkts);
    }
  }
}

mtl_handle OldInit() {
  mtl_init_params p = {};
  for (auto& port : g_ports) {
    int i = p.num_ports++;
    (void)snprintf(p.port[i], sizeof(p.port[i]), "%s", port.c_str());
    p.pmd[i] = mtl_pmd_by_port_name(p.port[i]);
    p.tx_queues_cnt[i] = p.rx_queues_cnt[i] = 8;
  }
  p.flags = MTL_FLAG_DEV_AUTO_START_STOP | MTL_FLAG_NOT_BIND_NUMA |
            MTL_FLAG_NOT_BIND_PROCESS_NUMA;
  mtl_handle mt = mtl_init(&p);
  /* the log of such a program is as before */
  EXPECT_TRUE(!mt || mtl_get_log_level(mt) == MTL_LOG_LEVEL_DEBUG);
  return mt;
}

}  // namespace

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  if (::testing::GTEST_FLAG(list_tests)) return RUN_ALL_TESTS();
  g_old = argc > 1 && !strcmp(argv[1], "--mtl_init");
  setenv("MTL_PORTS", "kernel:lo", 0);
  std::stringstream ports(getenv("MTL_PORTS"));
  for (std::string port; std::getline(ports, port, ',');) g_ports.push_back(port);
  if (g_old)
    g_mt = OldInit();
  else if (mtl_open(nullptr, &g_mt) < 0)
    (void)fprintf(stderr, "%s\n", mtl_last_error());
  if (!g_mt) return 1;
  int ret = RUN_ALL_TESTS();
  if (g_old)
    mtl_uninit(g_mt);
  else if (mtl_close(g_mt) < 0)
    ret = 1;
  return ret;
}
