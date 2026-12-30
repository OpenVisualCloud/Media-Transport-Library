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
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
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

using ::testing::HasSubstr;

namespace {

mtl_handle g_mt;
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
  strcpy(s.c.leg[0].ip, "127.0.0.1");
  s.c.leg[0].udp_port = NextPort();
  return s;
}

Stream Video() {
  Stream s = Common(MTL_SESSION_VIDEO);
  s.c.video.width = 640;
  s.c.video.height = 360;
  s.c.video.fps = ST_FPS_P50;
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
  s.c.audio.fmt = ST30_FMT_PCM16;
  s.c.audio.channels = 2;
  return s;
}

/* Frame n has n % 4 packets of data. */
Stream Anc() {
  Stream s = Common(MTL_SESSION_ANC);
  s.c.anc.fps = ST_FPS_P50;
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
    if (!h) return;
    EXPECT_NE(mtl_session_free(h, MTL_MS(1000)), -EBUSY) << mtl_last_error();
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
  EXPECT_EQ(mtl_session_free(tx.h, MTL_MS(1000)), 0) << mtl_last_error();
  tx.h = nullptr;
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

TEST(Loopback, VideoWithGapsBetweenTheLines) {
  Stream s = Video();
  s.c.video.linesize = 640 * 5 / 2 + 64;
  /* the gap is not sent: set it to 0 on both sides */
  auto line = [](const mtl_frame* f, int y) {
    return static_cast<uint8_t*>(f->addr[0]) + y * f->linesize[0];
  };
  Session rx(With(s, MTL_SESSION_RX));
  Session tx(With(s, MTL_SESSION_TX));
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(tx.h, &f, 0), 0);
  EXPECT_EQ(f->linesize[0], 1664u);
  EXPECT_EQ(f->buffer_size, 1664u * 360);
  EXPECT_EQ(BufferSize(tx.h), 1664u * 360);
  for (int y = 0; y < 360; y++) Fill(line(f, y), 1600, y, 0xffff);
  ASSERT_EQ(mtl_frame_submit(tx.h, f, 0), 0) << mtl_last_error();
  ASSERT_EQ(mtl_frame_release(f), 0);
  ASSERT_EQ(mtl_frame_acquire(rx.h, &f, MTL_MS(2000)), 0) << mtl_last_error();
  EXPECT_EQ(f->linesize[0], 1664u);
  EXPECT_EQ(f->data_size, 1664u * 360);
  for (int y = 0; y < 360; y++) ASSERT_EQ(Number(line(f, y), 1600, 0xffff), y);
  EXPECT_EQ(mtl_frame_release(f), 0);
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
std::string OnePicture(const Format& format, uint32_t width, st20_packing packing,
                       size_t gap) {
  Stream s = Video();
  s.c.video.width = width;
  s.c.video.height = 90;
  s.c.video.frame_fmt = format.frame_fmt;
  s.c.video.wire_fmt = format.wire_fmt;
  if (gap) s.c.video.linesize = st_frame_least_linesize(format.frame_fmt, width, 0) + gap;
  mtl_session_config sender = With(s, MTL_SESSION_TX);
  sender.video.packing = packing;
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
    const size_t line = f->linesize[0];
    for (size_t k = 0; k < f->data_size && error.empty(); k++)
      if (p[k] != byte(k) && (!gap || k % line < line - gap))
        error = "wrong at byte " + std::to_string(k) + " of " +
                std::to_string(f->data_size) + ", cause " + std::to_string(f->cause);
    mtl_frame_release(f);
  }
  if (tx) mtl_session_free(tx, MTL_MS(1000));
  if (rx) mtl_session_free(rx, 0);
  return error;
}

/* Also widths that are no multiple of what the CPU converts at once. */
TEST(Loopback, EachFormatWithUnusualWidths) {
  for (const Format& format : kFormats)
    for (uint32_t groups : {55, 107, 161}) {
      const uint32_t width = format.group * groups;
      /* BPM has no packets of this group */
      bool gpm = format.wire_fmt == ST20_FMT_V210;
      st20_packing packing = gpm ? ST20_PACKING_GPM : ST20_PACKING_BPM;
      EXPECT_EQ(OnePicture(format, width, packing, 0), "")
          << st_frame_fmt_name(format.frame_fmt) << " width " << width;
      size_t line = st_frame_least_linesize(format.frame_fmt, width, 0);
      if (format.mask == 0xffffffff && format.wire_fmt != ST20_FMT_YUV_422_PLANAR10LE &&
          line >= 1352) {
        EXPECT_EQ(OnePicture(format, width, packing, 64), "")
            << st_frame_fmt_name(format.frame_fmt) << " with a gap, width " << width;
      }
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
    /* without time stamps of a card some packets are not measured */
    EXPECT_LE(f->timing[0]->pkts_cnt, f->pkts_arrived);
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
  EXPECT_EQ(mtl_session_free(tx, 0), 0);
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
  for (int fmt = 0; fmt < ST30_FMT_MAX; fmt++)
    for (int sampling = 0; sampling < ST30_SAMPLING_MAX; sampling++)
      for (int ptime = 0; ptime < ST30_PTIME_MAX; ptime++) {
        Stream s = Audio();
        auto& a = s.c.audio;
        a.fmt = (st30_fmt)fmt;
        a.sampling = (st30_sampling)sampling;
        a.ptime = (st30_ptime)ptime;
        if ((sampling == ST31_SAMPLING_44K) != (ptime >= ST31_PTIME_1_09MS)) continue;
        int most = 1440 / st30_get_packet_size(a.fmt, a.ptime, a.sampling, 1);
        a.channels = std::min(most, 64);
        SCOPED_TRACE(::testing::Message()
                     << "fmt " << fmt << " sampling " << sampling << " ptime " << ptime
                     << " channels " << a.channels);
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
    EXPECT_EQ(f->second_field, st_frame_index_at(ST_FPS_P50, f->media_time) % 2);
  };
  Loop(s, 100);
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
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(tx.h, &f, 0), 0);
  EXPECT_EQ(mtl_session_free(tx.h, MTL_MS(100)), -EBUSY);
  /* the session goes on, with this frame too */
  Fill(f->addr[0], f->data_size, 0, s.mask);
  EXPECT_EQ(mtl_frame_submit(tx.h, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(mtl_frame_release(f), -EINVAL);
  std::thread sender([&] { Send(tx.h, s, 1, 19); });

  ASSERT_EQ(mtl_frame_acquire(rx.h, &f, MTL_MS(2000)), 0) << mtl_last_error();
  EXPECT_EQ(mtl_session_free(rx.h, 0), -EBUSY);
  Check(f, s);
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(mtl_frame_release(f), -EINVAL);
  EXPECT_ALMOST_ALL(Receive(rx.h, s).size() + 1, 20);
  sender.join();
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
  EXPECT_EQ(mtl_session_free(tx.h, MTL_MS(1000)), 0) << mtl_last_error();
  tx.h = nullptr;
}

/* Many sessions, one after the other, while frames are under way. */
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

TEST(Loopback, CreateAndFreeAgain) {
  Stream s = Video();
  for (int i = 0; i < 20; i++) {
    Session tx(With(s, MTL_SESSION_TX));
    Session rx(With(s, MTL_SESSION_RX));
    ASSERT_TRUE(rx.h && tx.h);
    Send(tx.h, s, 0, i % 3);
    int ret = mtl_session_free(tx.h, i % 2 ? 0 : MTL_MS(1000));
    EXPECT_TRUE(ret == 0 || (i % 2 && ret == -ETIMEDOUT)) << ret;
    tx.h = nullptr;
  }
}

TEST(Loopback, CloseNamesTheSession) {
  mtl_handle mt = nullptr;
  if (mtl_open(nullptr, &mt) < 0) GTEST_SKIP() << "MTL is from mtl_init()";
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
      got.emplace_back(f->cause, f->pkts_arrived);
      EXPECT_EQ(f->pkts_recv[0], f->pkts_arrived);
      EXPECT_EQ(f->pkts_recv[1], 0u);
      EXPECT_EQ(static_cast<uint8_t*>(f->addr[0])[99 * f->linesize[0]], 100);
      EXPECT_EQ(mtl_frame_release(f), 0);
    }
  }
  ASSERT_EQ(got.size(), 6u);
  int damaged = 0;
  for (auto& [cause, pkts] : got) {
    bool complete = pkts == 270;
    damaged += !complete;
    EXPECT_EQ(cause, complete ? MTL_CAUSE_NONE : MTL_CAUSE_PACKET_LOSS);
    if (!complete) {
      EXPECT_EQ(pkts, 268u);
    }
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
    std::vector<std::pair<mtl_cause, uint32_t>> got, right = {{MTL_CAUSE_NONE, 3},
                                                              {MTL_CAUSE_PACKET_LOSS, 2},
                                                              {MTL_CAUSE_NONE, 3},
                                                              {MTL_CAUSE_PACKET_LOSS, 2},
                                                              {MTL_CAUSE_NONE, 3}};
    if (!incomplete)
      right = {{MTL_CAUSE_NONE, 3}, {MTL_CAUSE_NONE, 3}, {MTL_CAUSE_NONE, 3}};
    for (int frame = 0; frame < 5; frame++) {
      for (int i = 0; i < 3; i++)
        if (!(frame == 1 && i == 1) && !(frame == 3 && i == 2))
          SendAnc(fd, s.c.leg[0].udp_port, frame * 3 + i, 90000 + frame * 1800, i == 2);
      mtl_frame* f;
      while (mtl_frame_acquire(rx.h, &f, MTL_MS(20)) == 0) {
        got.emplace_back(f->cause, f->pkts_arrived);
        EXPECT_EQ(f->pkts_recv[0], f->pkts_arrived);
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
    EXPECT_EQ(f->pkts_arrived, 270u);
    EXPECT_EQ(mtl_frame_release(f), 0);
  }
}

/* 0 takes any payload type and SSRC, a value only this one. */
TEST(Loopback, PayloadTypeAndSsrcOfTheReceiver) {
  struct {
    uint8_t payload_type;
    uint32_t ssrc;
    bool passes;
  } cases[] = {{0, 0, true}, {100, 7, true}, {101, 7, false}, {100, 8, false}};
  for (auto& k : cases) {
    mtl_session_config c = PacketConfig();
    c.payload_type = k.payload_type;
    c.ssrc = k.ssrc;
    Session rx(c);
    PacketSender sender(c.leg[0].udp_port, 100, 7);
    for (int i = 0; i < 2; i++) sender.Frame({});
    mtl_frame* f;
    int ret = mtl_frame_acquire(rx.h, &f, MTL_MS(100));
    EXPECT_EQ(ret, k.passes ? 0 : -ETIMEDOUT) << (int)k.payload_type << " " << k.ssrc;
    if (!ret) mtl_frame_release(f);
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
  o.port.ssrc = c.ssrc;
  o.width = c.video.width;
  o.height = c.video.height;
  o.fps = c.video.fps;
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
  o.port.ssrc = c.ssrc;
  o.width = c.video.width;
  o.height = c.video.height;
  o.fps = c.video.fps;
  o.output_fmt = c.video.frame_fmt;
  o.transport_fmt = c.video.wire_fmt;
  o.device = ST_PLUGIN_DEVICE_AUTO;
  o.framebuff_cnt = 3;
  o.flags = ST20P_RX_FLAG_BLOCK_GET;
  return o;
}

/* Payload type, port and SSRC are set on both sides, and the receiver checks them. */
Stream AllSet() {
  Stream s = Video();
  s.c.payload_type = 113;
  s.c.ssrc = 0x12345678;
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
  s.c.ssrc = 99;
  st30p_rx_ops o = {};
  o.port.num_port = 1;
  (void)snprintf(o.port.port[0], sizeof(o.port.port[0]), "%s", g_ports[0].c_str());
  inet_pton(AF_INET, "127.0.0.1", o.port.ip_addr[0]);
  o.port.udp_port[0] = s.c.leg[0].udp_port;
  o.port.payload_type = 111;
  o.port.ssrc = 99;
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
  t.port.ssrc = 99;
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
  uint32_t rtp;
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
        got[number] = {f->media_time, f->media_index, f->rtp_timestamp,
                       mtl_ptp_read_time(g_mt)};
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
    sent_in[f->index] = number;
    ASSERT_EQ(mtl_frame_submit(tx->h, f, time), 0) << mtl_last_error();
    ASSERT_EQ(mtl_frame_release(f), 0);
  }
  void Tell(const mtl_frame* f) {
    if (!sent_in.count(f->index)) return;
    results[sent_in[f->index]] = {f->cause, f->media_index, f->margin_ns};
    sent_in.erase(f->index);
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
  std::map<uint32_t, uint32_t> sent_in; /* the number of the frame in each buffer */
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
    EXPECT_EQ(a.rtp, static_cast<uint32_t>(k * 960));
  } else {
    EXPECT_EQ(a.media_index, t.stream.c.media == MTL_SESSION_ANC ? 0 : k);
    EXPECT_EQ(a.rtp, static_cast<uint32_t>(k * 1800));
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
    uint64_t start = st_common_start(ST_FPS_P50, mtl_ptp_read_time(g_mt) + MTL_MS(100));
    uint64_t k0 = st_frame_index_at(ST_FPS_P50, start);
    for (uint32_t i = 0; i < 50; i++)
      for (auto& t : p) t->Send(i, st_frame_media_time(ST_FPS_P50, k0 + i));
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
  EXPECT_EQ(mtl_session_free(tx, 0), 0);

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
  EXPECT_EQ(mtl_session_get_status(h, &t, sizeof(t)), 0) << mtl_last_error();
  uint64_t sum = t.frames_ok + t.frames_damaged + t.frames_under_way;
  for (uint64_t lost : t.frames_lost) sum += lost;
  EXPECT_EQ(sum, t.frames_total);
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
            EXPECT_GE(t.frames_damaged, before.frames_damaged);
            for (int i = 0; i < MTL_CAUSE_SLOTS; i++)
              EXPECT_GE(t.frames_lost[i], before.frames_lost[i]) << i;
            EXPECT_GE(t.leg[0].pkts, before.leg[0].pkts);
            EXPECT_GE(t.leg[0].bytes, before.leg[0].bytes);
            EXPECT_LE(t.frames_yours, 3u);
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
    EXPECT_EQ(t.frames_yours, 0u);
    EXPECT_EQ(t.frames_total, 100u);
    EXPECT_EQ(t.frames_ok, causes[MTL_CAUSE_NONE]);
    EXPECT_EQ(t.frames_ok, 80u);
    EXPECT_EQ(t.frames_lost[MTL_CAUSE_LATE], causes[MTL_CAUSE_LATE]);
    EXPECT_EQ(t.frames_lost[MTL_CAUSE_SAME_TIME], causes[MTL_CAUSE_SAME_TIME]);
    EXPECT_EQ(t.frames_under_way, 0u);
    EXPECT_EQ(t.pkts_unrecovered, MTL_NOT_COUNTED);
    EXPECT_EQ(t.leg[0].pkts_missing, MTL_NOT_COUNTED);

    mtl_session_status r = StatusOf(p[n]->rx->h);
    EXPECT_EQ(r.frames_ok, p[n]->got.size());
    EXPECT_EQ(r.frames_under_way, 0u);
    EXPECT_EQ(r.pkts_no_buffer == MTL_NOT_COUNTED, n < 2);
    if (r.frames_ok < 80) continue; /* the kernel dropped a packet */
    EXPECT_EQ(r.frames_total, 80u);
    EXPECT_EQ(r.leg[0].pkts, t.leg[0].pkts);
    EXPECT_EQ(r.leg[0].pkts_missing, 0u);
    EXPECT_EQ(r.pkts_unrecovered, 0u);
  }
}

/* A program that holds all frames: MTL counts each picture that it had no room for. For
 * audio and ANC it counts the packets. */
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
    EXPECT_EQ(StatusOf(rx.h).frames_yours, 3u);
    sender.join();
    Sleep(200);
    mtl_session_status t = StatusOf(rx.h);
    EXPECT_EQ(t.frames_ok, 3u);
    EXPECT_EQ(t.frames_under_way, 0u);
    if (s.c.media == MTL_SESSION_VIDEO || s.c.media == MTL_SESSION_COMPRESSED) {
      EXPECT_EQ(t.frames_total, 40u);
      EXPECT_EQ(t.frames_lost[MTL_CAUSE_NO_BUFFER], 37u);
    } else {
      EXPECT_EQ(t.frames_total, 3u);
      EXPECT_EQ(t.pkts_no_buffer, s.c.media == MTL_SESSION_ANC ? 37u : 370u);
    }
    for (auto& frame : f) EXPECT_EQ(mtl_frame_release(frame), 0);
    EXPECT_EQ(StatusOf(rx.h).frames_yours, 0u);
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
    EXPECT_EQ(t.frames_damaged, damaged);
    EXPECT_EQ(t.frames_lost[MTL_CAUSE_PACKET_LOSS], 2 - damaged);
    EXPECT_EQ(t.frames_total, 12u);
    EXPECT_EQ(t.leg[0].pkts, 12u * 270 - 4);
    EXPECT_EQ(t.leg[0].bytes, t.leg[0].pkts * (42 + 20 + 1200));
    EXPECT_EQ(t.leg[0].pkts_missing, 4u);
    EXPECT_EQ(t.pkts_unrecovered, 4u);
  }
}

/* Above 40 Gb/s a second core takes packets. The session does not count these for the
 * leg. */
TEST(LoopbackStatus, ASecondPacketCore) {
  mtl_session_config c = PacketConfig();
  c.video.width = 7680;
  c.video.height = 4320;
  c.video.fps = ST_FPS_P59_94;
  c.video.wire_fmt = ST20_FMT_YUV_444_10BIT;
  c.video.frame_fmt = ST_FRAME_FMT_YUV444RFC4175PG4BE10;
  c.frame_count = 2;
  Session rx(c);
  PacketSender sender(c.leg[0].udp_port, 96, 1);
  sender.Frame({});
  Sleep(50);
  mtl_session_status t = {};
  ASSERT_EQ(mtl_session_get_status(rx.h, &t, sizeof(t)), 0);
  EXPECT_EQ(t.leg[0].pkts, MTL_NOT_COUNTED) << "of 270";
  EXPECT_EQ(t.leg[0].bytes, MTL_NOT_COUNTED);
  EXPECT_EQ(t.frames_total, MTL_NOT_COUNTED);
  EXPECT_EQ(t.frames_ok, 0u);
  EXPECT_EQ(t.frames_under_way, 0u);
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
    EXPECT_EQ(t.frames_damaged, incomplete ? 1u : 0u);
    EXPECT_EQ(t.frames_lost[MTL_CAUSE_PACKET_LOSS], incomplete ? 0u : 1u);
    EXPECT_EQ(t.leg[0].pkts, 14u);
    EXPECT_EQ(t.leg[0].pkts_missing, 1u);
    EXPECT_EQ(t.pkts_unrecovered, 1u);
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
    EXPECT_EQ(f->cause, fits ? MTL_CAUSE_NONE : MTL_CAUSE_UNKNOWN);
    EXPECT_EQ(mtl_frame_release(f), 0);
  }
  sender.join();
  EXPECT_EQ(got, 8);
  EXPECT_EQ(StatusOf(rx.h).frames_damaged, 6u);
}

/* ---- two legs ---- */

TEST(Loopback, TwoLegs) {
  if (g_ports.size() < 2) GTEST_SKIP() << "MTL_PORTS has only one port";
  Stream s = Video();
  for (int i = 0; i < 2; i++) {
    uint8_t ip[MTL_IP_ADDR_LEN], mask[MTL_IP_ADDR_LEN], gateway[MTL_IP_ADDR_LEN];
    ASSERT_EQ(mtl_port_ip_info(g_mt, (mtl_port)i, ip, mask, gateway), 0);
    inet_ntop(AF_INET, ip, s.c.leg[i].ip, sizeof(s.c.leg[i].ip));
    s.c.leg[i].udp_port = NextPort();
  }
  uint32_t pkts[2] = {};
  s.check = [&](const mtl_frame* f, uint32_t) {
    for (int i = 0; i < 2; i++) pkts[i] += f->pkts_recv[i];
  };
  Loop(s, 50);
  printf("packets on leg 0: %u, on leg 1: %u\n", pkts[0], pkts[1]);
  EXPECT_GT(pkts[0], 0u);
  EXPECT_GT(pkts[1], 0u);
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
  bool old = argc > 1 && !strcmp(argv[1], "--mtl_init");
  setenv("MTL_PORTS", "kernel:lo", 0);
  std::stringstream ports(getenv("MTL_PORTS"));
  for (std::string port; std::getline(ports, port, ',');) g_ports.push_back(port);
  if (old)
    g_mt = OldInit();
  else if (mtl_open(nullptr, &g_mt) < 0)
    (void)fprintf(stderr, "%s\n", mtl_last_error());
  if (!g_mt) return 1;
  int ret = RUN_ALL_TESTS();
  if (old)
    mtl_uninit(g_mt);
  else if (mtl_close(g_mt) < 0)
    ret = 1;
  return ret;
}
