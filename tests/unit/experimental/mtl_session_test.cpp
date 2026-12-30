/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * mtl_session.h: the error and the sentence for each wrong setting, the settings that
 * reach the pipeline, and the calls in a wrong order.
 */

#include <fcntl.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "experimental/mtl_session_harness.h"

using ::testing::ElementsAreArray;
using ::testing::HasSubstr;

namespace {

mtl_session_config VideoConfig(mtl_session_dir dir) {
  mtl_session_config c = {};
  c.size = sizeof(c);
  c.dir = dir;
  c.media = MTL_SESSION_VIDEO;
  c.name = "camera 1";
  (void)snprintf(c.leg[0].ip, sizeof(c.leg[0].ip), "239.168.85.20");
  c.video.width = 1920;
  c.video.height = 1080;
  c.video.fps = ST_FPS_P50;
  c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  c.video.wire_fmt = ST20_FMT_YUV_422_10BIT;
  return c;
}

/* Without gaps in the picture: no conversion. */
mtl_session_config WireConfig(mtl_session_dir dir) {
  mtl_session_config c = VideoConfig(dir);
  c.video.frame_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  return c;
}

void SetText(char* field, const char* text) {
  strcpy(field, text);
}

class MtlSessionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ut_session_set_clock(1798502437 * ST_NS_PER_S); /* all times of the tests are past */
    ut_pipe_reset();
    mt = ut_session_mt(2);
  }
  void TearDown() override {
    if (s) {
      EXPECT_EQ(mtl_session_free(s, 0), 0) << mtl_last_error();
    }
  }
  int Create(const mtl_session_config& c) {
    return mtl_session_create(mt, &c, &s);
  }
  void CreateGood(const mtl_session_config& c) {
    ASSERT_EQ(Create(c), 0) << mtl_last_error();
    ASSERT_NE(s, nullptr);
  }
  /* the frames of a failed sender do not come back */
  void FreeFailed() {
    EXPECT_EQ(mtl_session_free(s, 0), -ETIMEDOUT);
    s = nullptr;
  }
  void ExpectRefused(const mtl_session_config& c, int ret, const char* words) {
    EXPECT_EQ(Create(c), ret);
    EXPECT_EQ(s, nullptr);
    EXPECT_THAT(mtl_last_error(), HasSubstr(words));
    EXPECT_EQ(ut_pipe_calls()->create, 0);
  }

  mtl_handle mt = nullptr;
  mtl_session_handle s = nullptr;
};

/* ---- wrong settings ---- */

struct BadConfig {
  const char* name;
  mtl_session_dir dir;
  std::function<void(mtl_session_config&)> change;
  int ret;
  const char* words;
};

class MtlSessionBadVideoTest : public MtlSessionTest,
                               public ::testing::WithParamInterface<BadConfig> {};

TEST_P(MtlSessionBadVideoTest, NamesTheField) {
  mtl_session_config c = VideoConfig(GetParam().dir);
  GetParam().change(c);
  ExpectRefused(c, GetParam().ret, GetParam().words);
}

#define BAD(name, dir, ret, words, ...)                                              \
  BadConfig {                                                                        \
    name, MTL_SESSION_##dir, [](mtl_session_config& c) { __VA_ARGS__; }, -ret, words \
  }

INSTANTIATE_TEST_SUITE_P(
    , MtlSessionBadVideoTest,
    ::testing::Values(
        BAD("NoSize", TX, EINVAL, "size is 0", c.size = 0),
        BAD("SmallSize", TX, EINVAL, "size is", c.size--),
        BAD("NoDir", TX, EINVAL, "dir is 0", c.dir = (mtl_session_dir)0),
        BAD("Dir", TX, EINVAL, "dir is 3", c.dir = (mtl_session_dir)3),
        BAD("NoMedia", TX, EINVAL, "media is 0", c.media = (mtl_session_media)0),
        BAD("Media", TX, EINVAL, "media is 99", c.media = (mtl_session_media)99),
        BAD("UnknownFlag", RX, ENOTSUP, "flags has 0x80000000", c.flags = 1u << 31 | 1),
        BAD("FlagOfRx", TX, EINVAL, "flags has 0x1, which is for a receiver",
            c.flags = MTL_SESSION_FLAG_INCOMPLETE),
        BAD("TimingOnTx", TX, EINVAL, "flags has 0x2, which is for a receiver",
            c.flags = MTL_SESSION_FLAG_TIMING_PARSER),
        BAD("Delay", TX, EINVAL, "delay_ns is 500000001", c.delay_ns = 500000001),
        BAD("DelayOnRx", RX, EINVAL, "delay_ns", c.delay_ns = 1),
        BAD("NoAddress", TX, EINVAL, "leg[0].ip is empty", c.leg[0].ip[0] = 0),
        BAD("OnlySecondLeg", RX, EINVAL, "leg[0].ip is empty",
            std::swap(c.leg[0], c.leg[1])),
        BAD("Address", TX, EINVAL, "leg[0].ip is \"239.1.2\"",
            SetText(c.leg[0].ip, "239.1.2")),
        BAD("ZeroAddress", TX, EINVAL, "leg[0].ip is \"0.0.0.0\"",
            SetText(c.leg[0].ip, "0.0.0.0")),
        BAD("AddressWithoutEnd", TX, EINVAL, "leg[0].ip has no 0",
            memset(c.leg[0].ip, '1', sizeof(c.leg[0].ip))),
        BAD("SecondAddress", TX, EINVAL, "leg[1].ip is \"x\"", SetText(c.leg[1].ip, "x")),
        BAD("SourceOnTx", TX, EINVAL, "leg[0].source_ip is for a receiver",
            SetText(c.leg[0].source_ip, "192.168.85.1")),
        BAD("Source", RX, EINVAL, "leg[0].source_ip is \"y\"",
            SetText(c.leg[0].source_ip, "y")),
        BAD("Port", TX, EINVAL, "leg[0].port is \"eth7\": MTL has 0000:af:01.0, 0000",
            SetText(c.leg[0].port, "eth7")),
        BAD("PortWithoutEnd", TX, EINVAL, "leg[0].port has no 0",
            memset(c.leg[0].port, '1', sizeof(c.leg[0].port))),
        BAD("SamePortTwice", TX, EINVAL, "leg[1].port is \"0000:af:01.0\"",
            SetText(c.leg[1].ip, "239.168.85.21");
            SetText(c.leg[1].port, "0000:af:01.0")),
        BAD("SameAddressTwice", TX, EINVAL, "leg[1].ip is \"239.168.85.20\"",
            SetText(c.leg[1].ip, "239.168.85.20")),
        BAD("PayloadType", TX, EINVAL, "payload_type is 128", c.payload_type = 128),
        BAD("OneFrame", TX, EINVAL, "frame_count is 1: video has 2 to 8",
            c.frame_count = 1),
        BAD("ManyFrames", RX, EINVAL, "frame_count is 9", c.frame_count = 9),
        BAD("Width", TX, EINVAL, "video.width is 0", c.video.width = 0),
        BAD("Height", TX, EINVAL, "video.height is 0", c.video.height = 0),
        BAD("OddFields", TX, EINVAL, "video.height is 1079", c.video.height = 1079;
            c.video.interlaced = true),
        BAD("Wide", TX, EINVAL, "video.width is 32768", c.video.width = 32768),
        BAD("High", RX, EINVAL, "video.height is 4294967294",
            c.video.height = 4294967294u),
        BAD("HugePicture", TX, EINVAL, "a frame of 32766x32766 is too large",
            c.video.width = c.video.height = 32766),
        BAD("HugePictureOnTheWire", TX, EINVAL, "a frame of 32000x32000 is too large",
            c.video.width = c.video.height = 32000;
            c.video.frame_fmt = ST_FRAME_FMT_UYVY),
        BAD("OddWidth", TX, EINVAL, "video.width is 1919: with these formats it is a m",
            c.video.width = 1919),
        BAD("WidthOfV210", RX, EINVAL, "video.width is 1280: with these formats it is a",
            c.video.width = 1280;
            c.video.frame_fmt = ST_FRAME_FMT_V210),
        BAD("WidthOfTheWire", TX, EINVAL, "it is a multiple of 4", c.video.width = 1922;
            c.video.frame_fmt = ST_FRAME_FMT_YUV444PLANAR10LE;
            c.video.wire_fmt = ST20_FMT_YUV_444_10BIT),
        BAD("OddHeightOf420", RX, EINVAL, "video.height is 1078: with 4:2:0 it is a mul",
            c.video.height = 1078;
            c.video.interlaced = true; c.video.frame_fmt = ST_FRAME_FMT_YUV420PLANAR8),
        BAD("Custom420OnAnotherWire", TX, EINVAL,
            "video.wire_fmt is ST20_FMT_YUV_422_10BIT, but video.frame_fmt YUV420CUSTOM8 "
            "needs ST20_FMT_YUV_420_8BIT",
            c.video.frame_fmt = ST_FRAME_FMT_YUV420CUSTOM8),
        BAD("Custom422OnAnotherWire", RX, EINVAL, "needs ST20_FMT_YUV_422_8BIT",
            c.video.frame_fmt = ST_FRAME_FMT_YUV422CUSTOM8;
            c.video.wire_fmt = ST20_FMT_YUV_420_8BIT),
        BAD("PortWithoutIp", RX, EINVAL, "leg[1].port is set, but leg[1].ip is empty",
            SetText(c.leg[1].port, "0000:af:01.1")),
        BAD("UdpPortWithoutIp", TX, EINVAL, "leg[1].udp_port is set, but leg[1].ip is",
            c.leg[1].udp_port = 20000),
        BAD("SourceWithoutIp", RX, EINVAL, "leg[1].source_ip is set, but leg[1].ip is",
            SetText(c.leg[1].source_ip, "10.0.0.1")),
        BAD("Fps", TX, EINVAL, "video.fps is 99", c.video.fps = (st_fps)99),
        BAD("FrameFmt", TX, EINVAL, "video.frame_fmt is 999",
            c.video.frame_fmt = (st_frame_fmt)999),
        BAD("FrameFmtInAGap", TX, EINVAL, "video.frame_fmt is 31",
            c.video.frame_fmt = (st_frame_fmt)31),
        BAD("CodestreamAsPixels", TX, EINVAL, "that is for COMPRESSED",
            c.video.frame_fmt = ST_FRAME_FMT_JPEGXS_CODESTREAM),
        BAD("WireFmt", TX, EINVAL, "video.wire_fmt is 99",
            c.video.wire_fmt = (st20_fmt)99),
        BAD("LinesizeWithConversion", TX, ENOTSUP, "video.linesize is 8192",
            c.video.linesize = 8192),
        BAD("LinesizeWithPlanes", TX, ENOTSUP, "or if the frame has planes",
            c.video.wire_fmt = ST20_FMT_YUV_422_PLANAR10LE;
            c.video.linesize = 8192),
        BAD("SmallLinesize", TX, EINVAL, "video.linesize is 4799: a line has 4800",
            c.video.frame_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
            c.video.linesize = 4799),
        BAD("GapBehindAShortLine", RX, ENOTSUP,
            "video.linesize is 1344: a gap needs lines of at least 1352 bytes, and these "
            "have 1280",
            c.video.width = 640;
            c.video.frame_fmt = ST_FRAME_FMT_UYVY;
            c.video.wire_fmt = ST20_FMT_YUV_422_8BIT; c.video.linesize = 1344),
        BAD("LinesizeOf33Bits", TX, EINVAL, "video.linesize is 4294967296",
            c.video.frame_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
            c.video.linesize = 0x100000000),
        BAD("LinesizeForAHugeFrame", RX, EINVAL, "video.linesize is 2000000",
            c.video.frame_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
            c.video.linesize = 2000000),
        BAD("LinearPacing", TX, ENOTSUP, "video.pacing is linear",
            c.video.pacing = ST21_PACING_LINEAR),
        BAD("Pacing", TX, EINVAL, "video.pacing is 9", c.video.pacing = (st21_pacing)9),
        BAD("Packing", TX, EINVAL, "video.packing is 9",
            c.video.packing = (st20_packing)9),
        BAD("PacingOnRx", RX, EINVAL, "video.pacing is set, but a video receiver does",
            c.video.pacing = ST21_PACING_WIDE),
        BAD("PackingOnRx", RX, EINVAL, "video.packing is set, but a video receiver does",
            c.video.packing = ST20_PACKING_GPM),
        BAD("Codestream", TX, EINVAL, "codec.codestream_size is set, but a video sender",
            c.codec.codestream_size = 5),
        BAD("Channels", RX, EINVAL, "audio.channels is set, but a video receiver",
            c.audio.channels = 9),
        BAD("AncInterlaced", TX, EINVAL, "anc.interlaced is set, but a video sender",
            c.anc.interlaced = true),
        BAD("TimingOfAnOddSize", RX, ENOTSUP, "video is 1920x1088: TIMING_PARSER",
            c.flags = MTL_SESSION_FLAG_TIMING_PARSER;
            c.video.height = 1088),
        BAD("WakeFdClosed", RX, EINVAL, "wake_fd is 12345, which is not open",
            c.wake_fd = 12345),
        BAD("WakeFdNegative", RX, EINVAL, "wake_fd is -1", c.wake_fd = -1)),
    [](const auto& info) { return info.param.name; });

/* ---- each width ---- */

uint32_t Bits(const void* memory, size_t at, int count) {
  const auto* p = static_cast<const uint8_t*>(memory);
  uint32_t value = 0;
  for (int i = 0; i < count; i++, at++)
    value = value << 1 | (p[at / 8] >> (7 - at % 8) & 1);
  return value;
}

/* The brightness, or green, of a pixel, and the first color of its group, in the bits of
 * the format. Each line starts where the frame says it. */
struct Pixel {
  uint32_t y;
  uint32_t color;
  int bits;
};

Pixel At(const st_frame* f, size_t x, size_t y) {
  const auto* line = static_cast<const uint8_t*>(f->addr[0]) + y * f->linesize[0];
  auto plane = [&](int i, size_t px, size_t py) {
    const auto* p = static_cast<const uint8_t*>(f->addr[i]) + py * f->linesize[i];
    bool bytes =
        f->fmt == ST_FRAME_FMT_YUV422PLANAR8 || f->fmt == ST_FRAME_FMT_YUV420PLANAR8;
    if (bytes) return uint32_t{p[px]};
    return uint32_t{reinterpret_cast<const uint16_t*>(p)[px]};
  };
  auto v210 = [&](size_t i) {
    return reinterpret_cast<const uint32_t*>(line)[i / 3] >> (i % 3 * 10) & 0x3ff;
  };
  auto packed = [&](int bits) {
    size_t group = x / 2 * 4 * bits;
    return Pixel{Bits(line, group + (x % 2 * 2 + 1) * bits, bits),
                 Bits(line, group, bits), bits};
  };
  switch (f->fmt) {
    case ST_FRAME_FMT_UYVY:
      return packed(8);
    case ST_FRAME_FMT_YUV422RFC4175PG2BE10:
      return packed(10);
    case ST_FRAME_FMT_YUV422RFC4175PG2BE12:
      return packed(12);
    case ST_FRAME_FMT_YUV444RFC4175PG4BE10: /* blue, brightness, red */
      return {Bits(line, x * 30 + 10, 10), Bits(line, x * 30, 10), 10};
    case ST_FRAME_FMT_YUV444RFC4175PG2BE12:
      return {Bits(line, x * 36 + 12, 12), Bits(line, x * 36, 12), 12};
    case ST_FRAME_FMT_RGBRFC4175PG4BE10: /* red, green, blue */
      return {Bits(line, x * 30 + 10, 10), Bits(line, x * 30 + 20, 10), 10};
    case ST_FRAME_FMT_RGBRFC4175PG2BE12:
      return {Bits(line, x * 36 + 12, 12), Bits(line, x * 36 + 24, 12), 12};
    case ST_FRAME_FMT_V210:
      return {v210(x * 2 + 1), v210(x / 2 * 4), 10};
    case ST_FRAME_FMT_Y210: {
      const auto* p = reinterpret_cast<const uint16_t*>(line);
      return {uint32_t{p[x * 2]} >> 6, uint32_t{p[x / 2 * 4 + 1]} >> 6, 10};
    }
    case ST_FRAME_FMT_YUV422PLANAR16LE:
      return {plane(0, x, y) >> 6, plane(1, x / 2, y) >> 6, 10};
    case ST_FRAME_FMT_YUV422PLANAR10LE:
      return {plane(0, x, y), plane(1, x / 2, y), 10};
    case ST_FRAME_FMT_YUV422PLANAR12LE:
      return {plane(0, x, y), plane(1, x / 2, y), 12};
    case ST_FRAME_FMT_YUV422PLANAR8:
      return {plane(0, x, y), plane(1, x / 2, y), 8};
    case ST_FRAME_FMT_YUV420PLANAR8: /* its linesize[1] is half of a line of colors */
      return {plane(0, x, y), plane(1, x / 2, y / 2 * 2), 8};
    case ST_FRAME_FMT_YUV444PLANAR10LE:
    case ST_FRAME_FMT_GBRPLANAR10LE:
      return {plane(0, x, y), plane(1, x, y), 10};
    default: /* YUV444PLANAR12LE, GBRPLANAR12LE */
      return {plane(0, x, y), plane(1, x, y), 12};
  }
}

/* The first wrong pixel, as text. 4:2:0 has the color of the first of two lines. */
std::string Compare(const st_frame* wire, const st_frame* f) {
  for (uint32_t y = 0; y < f->height; y++)
    for (uint32_t x = 0; x < f->width; x++) {
      Pixel a = At(wire, x, y);
      Pixel b = At(f, x, y);
      int lost = a.bits - b.bits;
      bool color = f->fmt != ST_FRAME_FMT_YUV420PLANAR8 || y % 2 == 0;
      if (a.y >> lost != b.y || (color && a.color >> lost != b.color))
        return "wrong at " + std::to_string(x) + "," + std::to_string(y);
    }
  return "";
}

using Frame = std::unique_ptr<st_frame, decltype(&st_frame_free)>;

/* What MTL accepts, it must convert without a wrong pixel, in both directions. */
TEST_F(MtlSessionTest, EachWidthThatIsAcceptedIsRight) {
  std::map<std::pair<int, int>, uint32_t> least;
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  for (int fmt = 0; fmt < ST_FRAME_FMT_CODESTREAM_START; fmt++)
    for (int wire = 0; wire < ST20_FMT_MAX; wire++) {
      auto frame_fmt = (st_frame_fmt)fmt;
      auto wire_fmt = (st20_fmt)wire;
      if (!ut_session_converts(frame_fmt, wire_fmt)) continue;
      st_frame_fmt raw = ut_session_wire_frame_fmt(wire_fmt);
      int wrong = 0;
      for (uint32_t height = 1; height <= 6; height++)
        for (uint32_t width = 1; width <= 100; width++) {
          c.video.width = width;
          c.video.height = height;
          c.video.frame_fmt = frame_fmt;
          c.video.wire_fmt = wire_fmt;
          if (Create(c) < 0) continue;
          EXPECT_EQ(mtl_session_free(s, 0), 0);
          s = nullptr;
          least.insert({{fmt, wire}, width});
          Frame a(st_frame_create_by_malloc(raw, width, height, false), st_frame_free);
          Frame b(st_frame_create_by_malloc(frame_fmt, width, height, false),
                  st_frame_free);
          if (!a || !b) {
            wrong++;
            continue;
          }
          auto* p = static_cast<uint8_t*>(a->addr[0]);
          for (size_t i = 0; i < a->data_size; i++) p[i] = i * 37 + i / 251;
          if (raw == ST_FRAME_FMT_YUV422PLANAR10LE) /* these two have bits without use */
            for (size_t i = 1; i < a->data_size; i += 2) p[i] &= 3;
          if (raw == ST_FRAME_FMT_V210)
            for (size_t i = 3; i < a->data_size; i += 4) p[i] &= 0x3f;
          std::string error = "no conversion";
          if (st_frame_convert(a.get(), b.get()) == 0) error = Compare(a.get(), b.get());
          if (error.empty() && ut_session_converts_back(frame_fmt, wire_fmt)) {
            Frame again(st_frame_create_by_malloc(raw, width, height, false),
                        st_frame_free);
            if (st_frame_convert(b.get(), again.get()) < 0 ||
                memcmp(a->addr[0], again->addr[0], a->data_size) != 0)
              error = "wrong on the way back";
          }
          if (!error.empty() && ++wrong <= 3)
            ADD_FAILURE() << st_frame_fmt_name(frame_fmt) << " "
                          << st20_fmt_name(wire_fmt) << " " << width << "x" << height
                          << ": " << error;
        }
      EXPECT_EQ(wrong, 0) << st_frame_fmt_name(frame_fmt) << " "
                          << st20_fmt_name(wire_fmt);
    }
  /* and no width without a reason */
  EXPECT_EQ(least.size(), 14u);
  EXPECT_EQ((least[{ST_FRAME_FMT_V210, ST20_FMT_YUV_422_10BIT}]), 6u);
  EXPECT_EQ((least[{ST_FRAME_FMT_YUV422PLANAR10LE, ST20_FMT_YUV_422_10BIT}]), 2u);
  EXPECT_EQ((least[{ST_FRAME_FMT_YUV420PLANAR8, ST20_FMT_YUV_422_10BIT}]), 4u);
  EXPECT_EQ((least[{ST_FRAME_FMT_YUV444PLANAR10LE, ST20_FMT_YUV_444_10BIT}]), 4u);
  EXPECT_EQ((least[{ST_FRAME_FMT_GBRPLANAR12LE, ST20_FMT_RGB_12BIT}]), 2u);
}

/* A packet of GPM_SL has only one line, and without a gap it does not matter. */
TEST_F(MtlSessionTest, ShortLines) {
  mtl_session_config c = WireConfig(MTL_SESSION_TX);
  c.video.width = 320;
  c.video.linesize = 800;
  CreateGood(c);
  EXPECT_EQ(mtl_session_free(s, 0), 0);
  c.video.linesize = 896;
  c.video.packing = ST20_PACKING_GPM_SL;
  CreateGood(c);
}

/* Custom formats with their own wire format, and the size that the network has. */
TEST_F(MtlSessionTest, CustomFormats) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  mtl_session_info info = {};
  c.video.width = 640;
  c.video.height = 720;
  c.video.frame_fmt = ST_FRAME_FMT_YUV420CUSTOM8;
  c.video.wire_fmt = ST20_FMT_YUV_420_8BIT;
  CreateGood(c);
  EXPECT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
  EXPECT_EQ(info.buffer_size, 691200u);
  EXPECT_EQ(mtl_session_free(s, 0), 0);
  c.video.frame_fmt = ST_FRAME_FMT_YUV422CUSTOM8;
  c.video.wire_fmt = ST20_FMT_YUV_422_8BIT;
  CreateGood(c);
  EXPECT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
  EXPECT_EQ(info.buffer_size, 921600u);
}

/* The program has the codec. */
mtl_session_config CompressedConfig(mtl_session_dir dir) {
  mtl_session_config c = VideoConfig(dir);
  c.media = MTL_SESSION_COMPRESSED;
  c.video.frame_fmt = ST_FRAME_FMT_JPEGXS_CODESTREAM;
  c.codec.codestream_size = 100000;
  return c;
}

class MtlSessionBadCompressedTest : public MtlSessionTest,
                                    public ::testing::WithParamInterface<BadConfig> {};

TEST_P(MtlSessionBadCompressedTest, NamesTheField) {
  mtl_session_config c = CompressedConfig(GetParam().dir);
  GetParam().change(c);
  ExpectRefused(c, GetParam().ret, GetParam().words);
}

INSTANTIATE_TEST_SUITE_P(
    , MtlSessionBadCompressedTest,
    ::testing::Values(
        BAD("Width", TX, EINVAL, "video.width is 0", c.video.width = 0),
        BAD("Fps", RX, EINVAL, "video.fps is 99", c.video.fps = (st_fps)99),
        BAD("FrameFmt", RX, EINVAL, "video.frame_fmt is 999",
            c.video.frame_fmt = (st_frame_fmt)999),
        BAD("ManyFrames", TX, EINVAL, "frame_count is 9", c.frame_count = 9),
        BAD("WireFmt", TX, EINVAL, "video.wire_fmt is set, but a compressed video",
            c.video.wire_fmt = ST20_FMT_YUV_422_8BIT),
        BAD("Linesize", TX, EINVAL, "video.linesize is set", c.video.linesize = 4800),
        BAD("Pacing", TX, EINVAL, "video.pacing is set",
            c.video.pacing = ST21_PACING_WIDE),
        BAD("Packing", TX, EINVAL, "video.packing is set",
            c.video.packing = ST20_PACKING_GPM),
        BAD("Codec", TX, EINVAL, "codec.codec is 9", c.codec.codec = (st22_codec)9),
        BAD("OtherCodec", TX, EINVAL, "which is not that of codec.codec",
            c.codec.codec = ST22_CODEC_H264),
        BAD("Quality", TX, EINVAL, "codec.quality is 9",
            c.codec.quality = (st22_quality_mode)9),
        BAD("QualityOnRx", RX, EINVAL, "codec.quality is set, but a compressed video rec",
            c.codec.quality = ST22_QUALITY_MODE_QUALITY),
        BAD("QualityWithoutPlugin", TX, EINVAL, "codec.quality is for a codec plugin",
            c.codec.quality = ST22_QUALITY_MODE_QUALITY),
        BAD("ThreadsWithoutPlugin", RX, EINVAL, "codec.threads is for a codec plugin",
            c.codec.threads = 2),
        BAD("NoSize", TX, EINVAL, "codec.codestream_size is 0",
            c.codec.codestream_size = 0),
        BAD("HugeSize", TX, EINVAL, "codec.codestream_size is 18446744073709551615",
            c.codec.codestream_size = SIZE_MAX),
        BAD("HugeSizeRx", RX, EINVAL, "codec.codestream_size is 2147483648",
            c.codec.codestream_size = 1u << 31),
        BAD("NoSizeRx", RX, EINVAL, "codec.codestream_size is 0",
            c.codec.codestream_size = 0),
        BAD("TimingParser", RX, EINVAL, "flags has 0x2, which is for video",
            c.flags = MTL_SESSION_FLAG_TIMING_PARSER)),
    [](const auto& info) { return info.param.name; });

mtl_session_config AudioConfig(mtl_session_dir dir) {
  mtl_session_config c = {};
  c.size = sizeof(c);
  c.dir = dir;
  c.media = MTL_SESSION_AUDIO;
  (void)snprintf(c.leg[0].ip, sizeof(c.leg[0].ip), "239.168.85.21");
  c.audio.fmt = ST30_FMT_PCM24;
  c.audio.channels = 2;
  return c;
}

class MtlSessionBadAudioTest : public MtlSessionTest,
                               public ::testing::WithParamInterface<BadConfig> {};

TEST_P(MtlSessionBadAudioTest, NamesTheField) {
  mtl_session_config c = AudioConfig(GetParam().dir);
  GetParam().change(c);
  ExpectRefused(c, GetParam().ret, GetParam().words);
}

INSTANTIATE_TEST_SUITE_P(
    , MtlSessionBadAudioTest,
    ::testing::Values(
        BAD("Fmt", TX, EINVAL, "audio.fmt is 9", c.audio.fmt = (st30_fmt)9),
        BAD("Sampling", TX, EINVAL, "audio.sampling is 9",
            c.audio.sampling = (st30_sampling)9),
        BAD("Ptime", TX, EINVAL, "audio.ptime is 99", c.audio.ptime = (st30_ptime)99),
        BAD("PtimeOf48kAt44k", TX, EINVAL, "audio.ptime is 0, which does not fit",
            c.audio.sampling = ST31_SAMPLING_44K),
        BAD("PtimeOf44kAt48k", RX, EINVAL, "audio.ptime is 6, which does not fit",
            c.audio.ptime = ST31_PTIME_1_09MS),
        BAD("Width", TX, EINVAL, "video.width is set, but an audio sender",
            c.video.width = 1920),
        BAD("NoChannels", TX, EINVAL, "audio.channels is 0", c.audio.channels = 0),
        BAD("ManyChannels", TX, EINVAL, "audio.channels is 64: a packet has room for ",
            c.audio.channels = 64),
        BAD("PartOfAPacket", TX, EINVAL,
            "audio.frame_samples is 100: it is a multiple "
            "of the 48",
            c.audio.frame_samples = 100),
        BAD("HugeFrame", TX, EINVAL, "audio.frame_samples is 4294967280",
            c.audio.frame_samples = 4294967280u),
        BAD("FrameOf2GiB", RX, EINVAL, "audio.frame_samples is 480000000",
            c.audio.frame_samples = 480000000),
        BAD("TimingParser", RX, EINVAL, "flags has 0x2, which is for video",
            c.flags = MTL_SESSION_FLAG_TIMING_PARSER),
        BAD("Retransmit", TX, EINVAL, "flags has 0x4, which is for video",
            c.flags = MTL_SESSION_FLAG_RETRANSMIT),
        BAD("OneFrame", TX, EINVAL, "frame_count is 1: audio and ANC have 2 to 65535",
            c.frame_count = 1),
        BAD("ManyFrames", TX, EINVAL, "frame_count is 65536: audio and ANC have 2 to",
            c.frame_count = 65536)),
    [](const auto& info) { return info.param.name; });

mtl_session_config AncConfig(mtl_session_dir dir) {
  mtl_session_config c = {};
  c.size = sizeof(c);
  c.dir = dir;
  c.media = MTL_SESSION_ANC;
  (void)snprintf(c.leg[0].ip, sizeof(c.leg[0].ip), "239.168.85.22");
  c.anc.fps = ST_FPS_P50;
  return c;
}

class MtlSessionBadAncTest : public MtlSessionTest,
                             public ::testing::WithParamInterface<BadConfig> {};

TEST_P(MtlSessionBadAncTest, NamesTheField) {
  mtl_session_config c = AncConfig(GetParam().dir);
  GetParam().change(c);
  ExpectRefused(c, GetParam().ret, GetParam().words);
}

INSTANTIATE_TEST_SUITE_P(
    , MtlSessionBadAncTest,
    ::testing::Values(
        BAD("Fps", TX, EINVAL, "anc.fps is 99", c.anc.fps = (st_fps)99),
        BAD("MaxSize", RX, EINVAL, "anc.max_size is 65536", c.anc.max_size = 65536),
        BAD("Channels", RX, EINVAL, "audio.channels is set, but an ANC receiver",
            c.audio.channels = 2),
        BAD("Retransmit", RX, EINVAL, "flags has 0x4, which is for video",
            c.flags = MTL_SESSION_FLAG_RETRANSMIT)),
    [](const auto& info) { return info.param.name; });

TEST_F(MtlSessionTest, NullArguments) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);

  EXPECT_EQ(mtl_session_create(mt, &c, nullptr), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("session is NULL"));
  EXPECT_EQ(mtl_session_create(mt, nullptr, &s), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("config is NULL"));
  EXPECT_EQ(mtl_session_create(nullptr, &c, &s), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("mt is not"));
  EXPECT_EQ(mtl_session_create(ut_session_not_mt(), &c, &s), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("mt is not"));

  mtl_frame* f;
  mtl_session_info info;
  EXPECT_EQ(mtl_session_free(nullptr, 0), -EINVAL);
  EXPECT_EQ(mtl_session_update(nullptr, &c), -EINVAL);
  EXPECT_EQ(mtl_session_get_info(nullptr, &info, sizeof(info)), -EINVAL);
  EXPECT_EQ(mtl_frame_acquire(nullptr, &f, 0), -EINVAL);
  EXPECT_EQ(mtl_frame_release(nullptr), -EINVAL);

  CreateGood(c);
  EXPECT_EQ(mtl_frame_acquire(s, nullptr, 0), -EINVAL);
  EXPECT_EQ(mtl_frame_submit(s, nullptr, 0), -EINVAL);
  EXPECT_EQ(mtl_session_update(s, nullptr), -EINVAL);
  EXPECT_EQ(mtl_session_get_info(s, nullptr, sizeof(info)), -EINVAL);
}

TEST_F(MtlSessionTest, SecondLegNeedsASecondPort) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  mt = ut_session_mt(1);
  SetText(c.leg[1].ip, "239.168.86.20");
  ExpectRefused(c, -EINVAL, "leg[1].ip is \"239.168.86.20\", but MTL has only one port");
}

/* While it is experimental, fields come in the middle too. */
TEST_F(MtlSessionTest, ProgramOfAnotherVersion) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.size += 8;
  ExpectRefused(c, -EINVAL, "build the program again");

  CreateGood(VideoConfig(MTL_SESSION_TX));
  mtl_session_info info;
  EXPECT_EQ(mtl_session_get_info(s, &info, sizeof(info) - 8), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("build the program again"));
}

TEST_F(MtlSessionTest, FailedPipelineTellsTheLog) {
  ut_pipe_fail_create("no free tx queue");
  EXPECT_EQ(Create(VideoConfig(MTL_SESSION_TX)), -EIO);
  EXPECT_EQ(s, nullptr);
  EXPECT_THAT(mtl_last_error(), HasSubstr("no free tx queue"));
}

/* ---- the settings that reach the pipeline ---- */

TEST_F(MtlSessionTest, VideoTxDefaults) {
  const uint8_t ip[] = {239, 168, 85, 20};
  CreateGood(VideoConfig(MTL_SESSION_TX));

  const st20p_tx_ops* o = ut_pipe_st20p_tx_ops();
  EXPECT_STREQ(o->name, "camera 1");
  EXPECT_EQ(o->port.num_port, 1);
  EXPECT_THAT(o->port.dip_addr[0], ElementsAreArray(ip));
  EXPECT_STREQ(o->port.port[0], "0000:af:01.0");
  EXPECT_EQ(o->port.udp_port[0], 20000);
  EXPECT_EQ(o->port.payload_type, 96);
  EXPECT_EQ(o->port.ssrc, 0u);
  EXPECT_EQ(o->width, 1920u);
  EXPECT_EQ(o->height, 1080u);
  EXPECT_EQ(o->fps, ST_FPS_P50);
  EXPECT_FALSE(o->interlaced);
  EXPECT_EQ(o->input_fmt, ST_FRAME_FMT_YUV422PLANAR10LE);
  EXPECT_EQ(o->transport_fmt, ST20_FMT_YUV_422_10BIT);
  EXPECT_EQ(o->transport_pacing, ST21_PACING_NARROW);
  EXPECT_EQ(o->transport_packing, ST20_PACKING_BPM);
  EXPECT_EQ(o->transport_linesize, 0u);
  EXPECT_EQ(o->framebuff_cnt, 3);
  EXPECT_EQ(o->flags, (uint32_t)(ST20P_TX_FLAG_BLOCK_GET | ST20P_TX_FLAG_USER_PACING |
                                 ST20P_TX_FLAG_USER_TIMESTAMP));

  mtl_session_info info;
  ASSERT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
  EXPECT_EQ(info.frame_count, 3u);
  EXPECT_STREQ(info.src_ip[0], "192.168.85.60");
  EXPECT_STREQ(info.src_ip[1], "");
  EXPECT_TRUE(info.converts);
  EXPECT_EQ(info.numa_node, 1);
  EXPECT_EQ(info.buffer_size, 1920u * 1080 * 4);
}

TEST_F(MtlSessionTest, VideoTxAllSet) {
  const uint8_t ip1[] = {239, 168, 86, 20};
  mtl_session_config c = WireConfig(MTL_SESSION_TX);
  SetText(c.leg[0].port, "0000:af:01.1");
  SetText(c.leg[1].port, "0000:af:01.0");
  SetText(c.leg[1].ip, "239.168.86.20");
  c.leg[0].udp_port = 5000;
  c.leg[1].udp_port = 5002;
  c.payload_type = 112;
  c.ssrc = 77;
  c.video.interlaced = true;
  c.video.linesize = 4864;
  c.video.pacing = ST21_PACING_WIDE;
  c.video.packing = ST20_PACKING_GPM;
  c.frame_count = 8;
  CreateGood(c);

  const st20p_tx_ops* o = ut_pipe_st20p_tx_ops();
  EXPECT_EQ(o->port.num_port, 2);
  EXPECT_STREQ(o->port.port[0], "0000:af:01.1");
  EXPECT_STREQ(o->port.port[1], "0000:af:01.0");
  EXPECT_THAT(o->port.dip_addr[1], ElementsAreArray(ip1));
  EXPECT_EQ(o->port.udp_port[0], 5000);
  EXPECT_EQ(o->port.udp_port[1], 5002);
  EXPECT_EQ(o->port.payload_type, 112);
  EXPECT_EQ(o->port.ssrc, 77u);
  EXPECT_TRUE(o->interlaced);
  EXPECT_EQ(o->transport_linesize, 4864u);
  EXPECT_EQ(o->transport_pacing, ST21_PACING_WIDE);
  EXPECT_EQ(o->transport_packing, ST20_PACKING_GPM);
  EXPECT_EQ(o->framebuff_cnt, 8);

  mtl_session_info info;
  ASSERT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
  EXPECT_STREQ(info.src_ip[0], "192.168.85.61");
  EXPECT_STREQ(info.src_ip[1], "192.168.85.60");
  EXPECT_FALSE(info.converts);
  /* a field, with the gaps */
  EXPECT_EQ(info.buffer_size, 4864u * 540);
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->buffer_size, info.buffer_size);
  EXPECT_EQ(f->data_size, info.buffer_size);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_release(f), 0);
  ut_pipe_done(1);
}

TEST_F(MtlSessionTest, LinesizeWithoutAGapIsTheDefault) {
  mtl_session_config c = WireConfig(MTL_SESSION_TX);
  c.video.linesize = 4800;
  CreateGood(c);
  EXPECT_EQ(ut_pipe_st20p_tx_ops()->transport_linesize, 0u);
}

TEST_F(MtlSessionTest, VideoRx) {
  const uint8_t ip[] = {239, 168, 85, 20}, from[] = {192, 168, 85, 9};
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  SetText(c.leg[0].source_ip, "192.168.85.9");
  c.ssrc = 5;
  c.video.interlaced = true;
  c.flags = MTL_SESSION_FLAG_INCOMPLETE | MTL_SESSION_FLAG_TIMING_PARSER;
  CreateGood(c);

  const st20p_rx_ops* o = ut_pipe_st20p_rx_ops();
  EXPECT_EQ(o->port.num_port, 1);
  EXPECT_THAT(o->port.ip_addr[0], ElementsAreArray(ip));
  EXPECT_THAT(o->port.mcast_sip_addr[0], ElementsAreArray(from));
  EXPECT_STREQ(o->port.port[0], "0000:af:01.0");
  EXPECT_EQ(o->port.udp_port[0], 20000);
  EXPECT_EQ(o->port.payload_type, 0); /* any */
  EXPECT_EQ(o->port.ssrc, 5u);
  EXPECT_EQ(o->width, 1920u);
  EXPECT_EQ(o->height, 1080u);
  EXPECT_EQ(o->fps, ST_FPS_P50);
  EXPECT_TRUE(o->interlaced);
  EXPECT_EQ(o->output_fmt, ST_FRAME_FMT_YUV422PLANAR10LE);
  EXPECT_EQ(o->transport_fmt, ST20_FMT_YUV_422_10BIT);
  EXPECT_EQ(o->framebuff_cnt, 3);
  EXPECT_EQ(o->flags,
            (uint32_t)(ST20P_RX_FLAG_BLOCK_GET | ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME |
                       ST20P_RX_FLAG_TIMING_PARSER_META));
}

TEST_F(MtlSessionTest, CompressedTx) {
  mtl_session_config c = CompressedConfig(MTL_SESSION_TX);
  c.video.interlaced = true;
  c.codec.no_boxes = true;
  c.flags = MTL_SESSION_FLAG_RETRANSMIT;
  CreateGood(c);
  const st22p_tx_ops* o = ut_pipe_st22p_tx_ops();
  EXPECT_EQ(o->port.payload_type, 96);
  EXPECT_EQ(o->width, 1920u);
  EXPECT_EQ(o->height, 1080u);
  EXPECT_EQ(o->fps, ST_FPS_P50);
  EXPECT_TRUE(o->interlaced);
  EXPECT_EQ(o->input_fmt, ST_FRAME_FMT_JPEGXS_CODESTREAM);
  EXPECT_EQ(o->codec, ST22_CODEC_JPEGXS);
  EXPECT_EQ(o->codestream_size, 100000u);
  EXPECT_EQ(o->framebuff_cnt, 3);
  EXPECT_EQ(o->rtcp.buffer_size, 1024);
  EXPECT_EQ(o->flags,
            (uint32_t)(ST22P_TX_FLAG_BLOCK_GET | ST22P_TX_FLAG_USER_PACING |
                       ST22P_TX_FLAG_USER_TIMESTAMP | ST22P_TX_FLAG_DISABLE_BOXES |
                       ST22P_TX_FLAG_ENABLE_RTCP));

  mtl_frame* f = nullptr;
  const st_frame* below = static_cast<st_frame*>(ut_pipe_frame(0));
  for (size_t used : {60000u, 100000u}) {
    ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
    /* not the size of the last time */
    EXPECT_EQ(f->data_size, 100000u);
    for (size_t bad : {0u, 100001u}) {
      f->data_size = bad;
      EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
      EXPECT_THAT(mtl_last_error(), HasSubstr("frame.data_size is"));
    }
    f->data_size = used;
    f->second_field = true;
    EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
    EXPECT_EQ(mtl_frame_release(f), 0);
    EXPECT_EQ(below->data_size, used);
    EXPECT_TRUE(below->second_field);
    ut_pipe_done(1);
  }
}

TEST_F(MtlSessionTest, CompressedWithAPlugin) {
  mtl_session_config c = CompressedConfig(MTL_SESSION_TX);
  c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  c.codec.quality = ST22_QUALITY_MODE_QUALITY;
  c.codec.threads = 4;
  CreateGood(c);
  EXPECT_EQ(ut_pipe_st22p_tx_ops()->input_fmt, ST_FRAME_FMT_YUV422PLANAR10LE);
  EXPECT_EQ(ut_pipe_st22p_tx_ops()->quality, ST22_QUALITY_MODE_QUALITY);
  EXPECT_EQ(ut_pipe_st22p_tx_ops()->codec_thread_cnt, 4u);
  /* pixels: always the whole picture */
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  f->data_size--;
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
  EXPECT_EQ(mtl_frame_release(f), 0);

  c.codec.threads = 5;
  EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("codec.threads"));
}

TEST_F(MtlSessionTest, CompressedRx) {
  mtl_session_config c = CompressedConfig(MTL_SESSION_RX);
  c.flags = MTL_SESSION_FLAG_INCOMPLETE | MTL_SESSION_FLAG_RETRANSMIT;
  c.codec.no_boxes = true;
  CreateGood(c);
  const st22p_rx_ops* o = ut_pipe_st22p_rx_ops();
  EXPECT_EQ(o->port.payload_type, 0);
  EXPECT_EQ(o->output_fmt, ST_FRAME_FMT_JPEGXS_CODESTREAM);
  EXPECT_EQ(o->max_codestream_size, 100000u);
  EXPECT_EQ(o->flags, (uint32_t)(ST22P_RX_FLAG_BLOCK_GET | ST22P_RX_FLAG_DISABLE_BOXES |
                                 ST22P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME |
                                 ST22P_RX_FLAG_ENABLE_RTCP));
  mtl_frame* f = nullptr;
  static_cast<st_frame*>(ut_pipe_frame(0))->data_size = 555;
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->data_size, 555u);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

TEST_F(MtlSessionTest, AudioTx) {
  mtl_session_config c = AudioConfig(MTL_SESSION_TX);
  c.payload_type = 111;
  CreateGood(c);
  const st30p_tx_ops* o = ut_pipe_st30p_tx_ops();
  EXPECT_EQ(o->name, nullptr);
  EXPECT_EQ(o->port.num_port, 1);
  EXPECT_EQ(o->port.udp_port[0], 20000);
  EXPECT_EQ(o->port.payload_type, 111);
  EXPECT_EQ(o->fmt, ST30_FMT_PCM24);
  EXPECT_EQ(o->channel, 2);
  EXPECT_EQ(o->sampling, ST30_SAMPLING_48K);
  EXPECT_EQ(o->ptime, ST30_PTIME_1MS);
  EXPECT_EQ(o->framebuff_size, 480u * 2 * 3); /* 10 ms */
  EXPECT_EQ(o->framebuff_cnt, 3);
  EXPECT_EQ(o->flags, (uint32_t)(ST30P_TX_FLAG_BLOCK_GET | ST30P_TX_FLAG_USER_PACING));

  mtl_session_info info;
  ASSERT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
  EXPECT_FALSE(info.converts);

  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_NE(f->addr[0], nullptr);
  EXPECT_EQ(f->data_size, 2880u);
  f->data_size = 288;
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("frame.data_size is 288"));
  f->data_size = 2880;
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(ut_pipe_calls()->put, 1);
  ut_pipe_done(1);
}

TEST_F(MtlSessionTest, AudioRx) {
  mtl_session_config c = AudioConfig(MTL_SESSION_RX);
  c.flags = MTL_SESSION_FLAG_INCOMPLETE;
  c.audio.fmt = ST31_FMT_AM824;
  c.audio.channels = 8;
  c.audio.sampling = ST30_SAMPLING_96K;
  c.audio.ptime = ST30_PTIME_125US;
  c.audio.frame_samples = 192;
  c.frame_count = 20;
  CreateGood(c);
  const st30p_rx_ops* o = ut_pipe_st30p_rx_ops();
  EXPECT_EQ(o->fmt, ST31_FMT_AM824);
  EXPECT_EQ(o->channel, 8);
  EXPECT_EQ(o->sampling, ST30_SAMPLING_96K);
  EXPECT_EQ(o->ptime, ST30_PTIME_125US);
  EXPECT_EQ(o->framebuff_size, 192u * 8 * 4);
  EXPECT_EQ(o->framebuff_cnt, 20);
  EXPECT_EQ(o->flags,
            (uint32_t)(ST30P_RX_FLAG_BLOCK_GET | ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME));

  mtl_frame* f = nullptr;
  st30_frame* below = static_cast<st30_frame*>(ut_pipe_frame(0));
  below->status = ST_FRAME_STATUS_CORRUPTED;
  below->rtp_timestamp = 77;
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->cause, MTL_CAUSE_PACKET_LOSS);
  EXPECT_EQ(f->rtp_timestamp, 77u);
  EXPECT_EQ(mtl_frame_release(f), 0);

  c.audio.channels = 2;
  EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("audio.channels"));
}

/* Each packet time with each sampling rate that has it: about 10 ms, in whole packets. */
TEST_F(MtlSessionTest, AudioFrameOfAboutTenMs) {
  int good = 0;
  for (int sampling = 0; sampling < ST30_SAMPLING_MAX; sampling++)
    for (int ptime = 0; ptime < ST30_PTIME_MAX; ptime++) {
      mtl_session_config c = AudioConfig(MTL_SESSION_TX);
      c.audio.sampling = (st30_sampling)sampling;
      c.audio.ptime = (st30_ptime)ptime;
      c.audio.channels = 1;
      bool fits = (sampling == ST31_SAMPLING_44K) == (ptime >= ST31_PTIME_1_09MS);
      ASSERT_EQ(Create(c), fits ? 0 : -EINVAL) << sampling << " " << ptime;
      if (!fits) continue;
      good++;
      uint32_t samples = ut_pipe_st30p_tx_ops()->framebuff_size / 3;
      uint32_t of_10_ms = st30_get_sample_rate((st30_sampling)sampling) / 100;
      EXPECT_EQ(samples % st30_get_sample_num(c.audio.ptime, c.audio.sampling), 0u);
      EXPECT_LE(samples, of_10_ms);
      EXPECT_GE(samples, of_10_ms * 8 / 10);
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
  EXPECT_EQ(good, 6 + 6 + 3);
}

TEST_F(MtlSessionTest, AncTx) {
  mtl_session_config c = AncConfig(MTL_SESSION_TX);
  c.anc.interlaced = true;
  CreateGood(c);
  const st40p_tx_ops* o = ut_pipe_st40p_tx_ops();
  EXPECT_EQ(o->port.payload_type, 96);
  EXPECT_EQ(o->fps, ST_FPS_P50);
  EXPECT_TRUE(o->interlaced);
  EXPECT_GE(o->max_udw_buff_size, 20u * 255);
  EXPECT_EQ(o->framebuff_cnt, 3);
  EXPECT_EQ(o->flags, (uint32_t)(ST40P_TX_FLAG_BLOCK_GET | ST40P_TX_FLAG_USER_PACING |
                                 ST40P_TX_FLAG_USER_TIMESTAMP));

  mtl_frame* f = nullptr;
  st40_frame_info* below = static_cast<st40_frame_info*>(ut_pipe_frame(0));
  below->meta_num = 7; /* of the last time */
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->addr[0], below->udw_buff_addr);
  EXPECT_EQ(f->anc_meta, below->meta);
  EXPECT_EQ(f->anc_meta_num, 0u);
  EXPECT_EQ(f->data_size, 0u);
  f->anc_meta[0].udw_size = 10;
  f->anc_meta[1].udw_offset = 10;
  f->anc_meta[1].udw_size = 20;
  f->anc_meta_num = 2;
  f->data_size = 30;
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(below->meta_num, 2u);
  EXPECT_EQ(below->udw_buffer_fill, 30u);
  ut_pipe_done(1);
}

/* The session below would send nothing any more after such a frame. */
TEST_F(MtlSessionTest, AncFrameThatCannotBeSent) {
  mtl_frame* f = nullptr;
  CreateGood(AncConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  auto refused = [&](const char* words) {
    EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
    EXPECT_THAT(mtl_last_error(), HasSubstr(words));
  };
  f->anc_meta_num = 21;
  refused("frame.anc_meta_num is 21");
  f->anc_meta_num = 1;
  f->data_size = f->buffer_size + 1;
  refused("frame.data_size is");
  f->data_size = 30;
  f->anc_meta[0].udw_size = 256;
  refused("frame.anc_meta[0].udw_size is 256");
  f->anc_meta[0].udw_size = 10;
  f->anc_meta[0].udw_offset = 21;
  refused("frame.anc_meta[0] has its data at 21 to 31");
  f->data_size = f->buffer_size;
  for (int i = 0; i < 5; i++) {
    f->anc_meta[i].udw_offset = i * 255;
    f->anc_meta[i].udw_size = 255;
  }
  f->anc_meta_num = 5;
  refused("frame.anc_meta needs");
  f->anc_meta_num = 4;
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_release(f), 0);
  ut_pipe_done(1);
}

TEST_F(MtlSessionTest, AncRx) {
  for (bool incomplete : {false, true}) {
    mtl_session_config c = AncConfig(MTL_SESSION_RX);
    c.anc.max_size = 1000;
    if (incomplete) c.flags = MTL_SESSION_FLAG_INCOMPLETE;
    CreateGood(c);
    const st40p_rx_ops* o = ut_pipe_st40p_rx_ops();
    EXPECT_EQ(o->max_udw_buff_size, 1000u);
    EXPECT_EQ(o->flags, (uint32_t)ST40P_RX_FLAG_BLOCK_GET);

    /* a damaged one, a good one, and one without its last packet */
    for (int i = 0; i < 3; i++) {
      st40_frame_info* below = static_cast<st40_frame_info*>(ut_pipe_frame(i));
      below->status = i == 0 ? ST_FRAME_STATUS_CORRUPTED : ST_FRAME_STATUS_COMPLETE;
      below->seq_discont = i == 0;
      below->rtp_marker = i != 2;
      below->rtp_timestamp = i;
      below->meta_num = 1;
      below->udw_buffer_fill = 7;
      below->pkts_total = below->pkts_recv[1] = 3;
      below->second_field = true;
    }
    ut_pipe_done(3);
    const mtl_cause cause[] = {MTL_CAUSE_PACKET_LOSS, MTL_CAUSE_NONE, MTL_CAUSE_UNKNOWN};
    for (int i = incomplete ? 0 : 1; i < 3; i++) {
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
      EXPECT_EQ(f->rtp_timestamp, (uint32_t)i);
      EXPECT_EQ(f->cause, cause[i]);
      EXPECT_EQ(f->anc_meta_num, 1u);
      EXPECT_EQ(f->data_size, 7u);
      EXPECT_EQ(f->buffer_size, 1000u);
      EXPECT_EQ(f->pkts_arrived, 3u);
      EXPECT_EQ(f->pkts_recv[0], 0u);
      EXPECT_EQ(f->pkts_recv[1], 3u);
      EXPECT_TRUE(f->second_field);
      EXPECT_EQ(mtl_frame_release(f), 0);
    }
    EXPECT_EQ(ut_pipe_calls()->put, 3); /* the damaged one is not lost */
    EXPECT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
    ut_pipe_reset();
  }
}

/* The sender has a fault: all its frames are damaged, and they keep coming. */
TEST_F(MtlSessionTest, DamagedAncFramesDoNotMakeTheWaitLonger) {
  CreateGood(AncConfig(MTL_SESSION_RX));
  std::atomic<bool> stop{false};
  for (int i = 0; i < 3; i++)
    static_cast<st40_frame_info*>(ut_pipe_frame(i))->status = ST_FRAME_STATUS_CORRUPTED;
  std::thread sender([&] {
    for (int i = 0; i < 1000 && !stop; i++) {
      ut_pipe_done(1);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  mtl_frame* f = nullptr;
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(50)), -ETIMEDOUT);
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(300));
  stop = true;
  sender.join();
}

TEST_F(MtlSessionTest, DamagedAncFramesWithoutAGap) {
  mtl_frame* f = nullptr;
  CreateGood(AncConfig(MTL_SESSION_RX));
  for (int i = 0; i < 3; i++)
    static_cast<st40_frame_info*>(ut_pipe_frame(i))->status = ST_FRAME_STATUS_CORRUPTED;
  ut_pipe_auto_done(true);
  ut_pipe_done(3);
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -ETIMEDOUT);
  EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(5)), -ETIMEDOUT);
  EXPECT_EQ(f, nullptr);
}

/* A program with wake_fd sleeps after -ETIMEDOUT: no good frame may be left. */
TEST_F(MtlSessionTest, GoodAncFrameBehindDamagedOnes) {
  mtl_frame* f = nullptr;
  CreateGood(AncConfig(MTL_SESSION_RX));
  for (int i = 0; i < 3; i++) {
    auto* below = static_cast<st40_frame_info*>(ut_pipe_frame(i));
    below->status = i < 2 ? ST_FRAME_STATUS_CORRUPTED : ST_FRAME_STATUS_COMPLETE;
    below->rtp_marker = true;
  }
  ut_pipe_done(3);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

/* The pipeline sends its own memory, whatever stands in the frame. */
TEST_F(MtlSessionTest, SubmitRefusesOtherMemory) {
  mtl_frame* f = nullptr;
  uint8_t mine[64];
  st40_meta my_meta[2] = {};
  auto refused = [&](const char* words) {
    EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
    EXPECT_THAT(mtl_last_error(), HasSubstr(words));
  };
  CreateGood(AncConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  mtl_frame good = *f;
  f->data_size = 0;
  f->anc_meta = my_meta;
  refused("frame.anc_meta was changed");
  f->anc_meta = good.anc_meta;
  f->addr[0] = mine;
  refused("frame.addr was changed");
  f->addr[0] = good.addr[0];
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_release(f), 0);
  ut_pipe_done(1);
  EXPECT_EQ(mtl_session_free(s, 0), 0);

  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  f->addr[2] = mine;
  refused("frame.addr was changed");
  f->addr[2] = nullptr;
  f->linesize[0]++;
  refused("frame.linesize was changed");
  f->linesize[0]--;
  f->data_size = --f->buffer_size;
  refused("frame.buffer_size was changed");
  EXPECT_EQ(mtl_frame_release(f), 0);
}

TEST_F(MtlSessionTest, DmaIfMtlHasAnEngine) {
  CreateGood(VideoConfig(MTL_SESSION_RX));
  EXPECT_FALSE(ut_pipe_st20p_rx_ops()->flags & ST20P_RX_FLAG_DMA_OFFLOAD);
  EXPECT_EQ(mtl_session_free(s, 0), 0);
  ut_session_set_dma(1, 0);
  CreateGood(VideoConfig(MTL_SESSION_RX));
  EXPECT_TRUE(ut_pipe_st20p_rx_ops()->flags & ST20P_RX_FLAG_DMA_OFFLOAD);
  EXPECT_EQ(mtl_session_free(s, 0), 0);
  ut_session_set_dma(0, MTL_FLAG_DMA_AUTO); /* MTL looks for one by itself */
  CreateGood(VideoConfig(MTL_SESSION_RX));
  EXPECT_TRUE(ut_pipe_st20p_rx_ops()->flags & ST20P_RX_FLAG_DMA_OFFLOAD);
}

TEST_F(MtlSessionTest, RetransmitOnBothSides) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.flags = MTL_SESSION_FLAG_RETRANSMIT;
  CreateGood(c);
  EXPECT_TRUE(ut_pipe_st20p_tx_ops()->flags & ST20P_TX_FLAG_ENABLE_RTCP);
  EXPECT_EQ(ut_pipe_st20p_tx_ops()->rtcp.buffer_size, 1024);
  EXPECT_EQ(mtl_session_free(s, 0), 0);
  c.dir = MTL_SESSION_RX;
  CreateGood(c);
  EXPECT_TRUE(ut_pipe_st20p_rx_ops()->flags & ST20P_RX_FLAG_ENABLE_RTCP);
}

TEST_F(MtlSessionTest, RxLegsCanShareAGroup) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  SetText(c.leg[1].ip, "239.168.85.20");
  CreateGood(c);
  EXPECT_EQ(ut_pipe_st20p_rx_ops()->port.num_port, 2);
}

/* ---- each field, for each pipeline ---- */

/* Both legs and all common fields, with values that are no default and all different. */
mtl_session_config Unusual(mtl_session_media media, mtl_session_dir dir) {
  mtl_session_config c = {};
  c.size = sizeof(c);
  c.dir = dir;
  c.media = media;
  c.name = "unusual";
  SetText(c.leg[0].ip, "239.10.11.12");
  SetText(c.leg[1].ip, "239.20.21.22");
  SetText(c.leg[0].port, "0000:af:01.1");
  SetText(c.leg[1].port, "0000:af:01.0");
  if (dir == MTL_SESSION_RX) {
    SetText(c.leg[0].source_ip, "192.168.1.2");
    SetText(c.leg[1].source_ip, "192.168.3.4");
  }
  c.leg[0].udp_port = 5001;
  c.leg[1].udp_port = 5002;
  c.payload_type = 113;
  c.ssrc = 0x12345678;
  c.frame_count = 5;
  if (media == MTL_SESSION_VIDEO) {
    c.video.frame_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE12;
    c.video.wire_fmt = ST20_FMT_YUV_422_12BIT;
    c.video.linesize = 4000;
    if (dir == MTL_SESSION_TX) {
      c.video.pacing = ST21_PACING_WIDE;
      c.video.packing = ST20_PACKING_GPM_SL;
    }
  } else if (media == MTL_SESSION_COMPRESSED) {
    c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR8;
    c.codec = {ST22_CODEC_H264_CBR, 54321, ST22_QUALITY_MODE_SPEED, 7, true};
    if (dir == MTL_SESSION_TX) c.codec.quality = ST22_QUALITY_MODE_QUALITY;
  } else if (media == MTL_SESSION_AUDIO) {
    c.audio = {ST31_FMT_AM824, 3, ST30_SAMPLING_96K, ST30_PTIME_250US, 72};
  } else {
    c.anc = {ST_FPS_P25, true, 3333};
  }
  if (dir == MTL_SESSION_RX) c.flags = MTL_SESSION_FLAG_INCOMPLETE;
  if (media == MTL_SESSION_VIDEO || media == MTL_SESSION_COMPRESSED) {
    c.flags |= MTL_SESSION_FLAG_RETRANSMIT;
    c.video.width = 1280;
    c.video.height = 722;
    c.video.fps = ST_FPS_P29_97;
    c.video.interlaced = true;
  }
  return c;
}

using ::testing::ElementsAre;

template <typename Port>
void ExpectCommon(const Port& p) {
  EXPECT_EQ(p.num_port, 2);
  EXPECT_STREQ(p.port[0], "0000:af:01.1");
  EXPECT_STREQ(p.port[1], "0000:af:01.0");
  EXPECT_THAT(p.udp_port, ElementsAre(5001, 5002));
  EXPECT_EQ(p.payload_type, 113);
  EXPECT_EQ(p.ssrc, 0x12345678u);
}

template <typename Ops>
void ExpectTx(const Ops& o) {
  EXPECT_STREQ(o.name, "unusual");
  EXPECT_EQ(o.framebuff_cnt, 5);
  EXPECT_NE(o.notify_frame_available, nullptr);
  ExpectCommon(o.port);
  EXPECT_THAT(o.port.dip_addr[0], ElementsAre(239, 10, 11, 12));
  EXPECT_THAT(o.port.dip_addr[1], ElementsAre(239, 20, 21, 22));
}

template <typename Ops>
void ExpectRx(const Ops& o) {
  EXPECT_STREQ(o.name, "unusual");
  EXPECT_EQ(o.framebuff_cnt, 5);
  EXPECT_NE(o.notify_frame_available, nullptr);
  ExpectCommon(o.port);
  EXPECT_THAT(o.port.ip_addr[0], ElementsAre(239, 10, 11, 12));
  EXPECT_THAT(o.port.ip_addr[1], ElementsAre(239, 20, 21, 22));
  EXPECT_THAT(o.port.mcast_sip_addr[0], ElementsAre(192, 168, 1, 2));
  EXPECT_THAT(o.port.mcast_sip_addr[1], ElementsAre(192, 168, 3, 4));
}

template <typename Ops>
void ExpectPicture(const Ops& o) {
  EXPECT_EQ(o.width, 1280u);
  EXPECT_EQ(o.height, 722u);
  EXPECT_EQ(o.fps, ST_FPS_P29_97);
  EXPECT_TRUE(o.interlaced);
  EXPECT_EQ(o.device, ST_PLUGIN_DEVICE_AUTO);
  EXPECT_NE(o.notify_event, nullptr);
}

template <typename Ops>
void ExpectCodec(const Ops& o) {
  EXPECT_EQ(o.pack_type, ST22_PACK_CODESTREAM);
  EXPECT_EQ(o.codec, ST22_CODEC_H264_CBR);
  EXPECT_EQ(o.codec_thread_cnt, 7u);
}

template <typename Ops>
void ExpectAudio(const Ops& o) {
  EXPECT_EQ(o.fmt, ST31_FMT_AM824);
  EXPECT_EQ(o.channel, 3);
  EXPECT_EQ(o.sampling, ST30_SAMPLING_96K);
  EXPECT_EQ(o.ptime, ST30_PTIME_250US);
  EXPECT_EQ(o.framebuff_size, 72u * 3 * 4);
}

TEST_F(MtlSessionTest, EachFieldOfVideo) {
  CreateGood(Unusual(MTL_SESSION_VIDEO, MTL_SESSION_TX));
  const st20p_tx_ops& tx = *ut_pipe_st20p_tx_ops();
  ExpectTx(tx);
  ExpectPicture(tx);
  EXPECT_EQ(tx.input_fmt, ST_FRAME_FMT_YUV422RFC4175PG2BE12);
  EXPECT_EQ(tx.transport_fmt, ST20_FMT_YUV_422_12BIT);
  EXPECT_EQ(tx.transport_linesize, 4000u);
  EXPECT_EQ(tx.transport_pacing, ST21_PACING_WIDE);
  EXPECT_EQ(tx.transport_packing, ST20_PACKING_GPM_SL);
  EXPECT_EQ(tx.rtcp.buffer_size, 1024);
  EXPECT_EQ(tx.flags,
            (uint32_t)(ST20P_TX_FLAG_BLOCK_GET | ST20P_TX_FLAG_USER_PACING |
                       ST20P_TX_FLAG_USER_TIMESTAMP | ST20P_TX_FLAG_ENABLE_RTCP));
  EXPECT_EQ(mtl_session_free(s, 0), 0);

  CreateGood(Unusual(MTL_SESSION_VIDEO, MTL_SESSION_RX));
  const st20p_rx_ops& rx = *ut_pipe_st20p_rx_ops();
  ExpectRx(rx);
  ExpectPicture(rx);
  EXPECT_EQ(rx.output_fmt, ST_FRAME_FMT_YUV422RFC4175PG2BE12);
  EXPECT_EQ(rx.transport_fmt, ST20_FMT_YUV_422_12BIT);
  EXPECT_EQ(rx.transport_linesize, 4000u);
  EXPECT_EQ(rx.flags,
            (uint32_t)(ST20P_RX_FLAG_BLOCK_GET | ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME |
                       ST20P_RX_FLAG_ENABLE_RTCP));
}

TEST_F(MtlSessionTest, EachFieldOfCompressed) {
  CreateGood(Unusual(MTL_SESSION_COMPRESSED, MTL_SESSION_TX));
  const st22p_tx_ops& tx = *ut_pipe_st22p_tx_ops();
  ExpectTx(tx);
  ExpectPicture(tx);
  ExpectCodec(tx);
  EXPECT_EQ(tx.input_fmt, ST_FRAME_FMT_YUV422PLANAR8);
  EXPECT_EQ(tx.codestream_size, 54321u);
  EXPECT_EQ(tx.quality, ST22_QUALITY_MODE_QUALITY);
  EXPECT_EQ(tx.rtcp.buffer_size, 1024);
  EXPECT_EQ(tx.flags,
            (uint32_t)(ST22P_TX_FLAG_BLOCK_GET | ST22P_TX_FLAG_USER_PACING |
                       ST22P_TX_FLAG_USER_TIMESTAMP | ST22P_TX_FLAG_DISABLE_BOXES |
                       ST22P_TX_FLAG_ENABLE_RTCP));
  EXPECT_EQ(mtl_session_free(s, 0), 0);

  CreateGood(Unusual(MTL_SESSION_COMPRESSED, MTL_SESSION_RX));
  const st22p_rx_ops& rx = *ut_pipe_st22p_rx_ops();
  ExpectRx(rx);
  ExpectPicture(rx);
  ExpectCodec(rx);
  EXPECT_EQ(rx.output_fmt, ST_FRAME_FMT_YUV422PLANAR8);
  EXPECT_EQ(rx.max_codestream_size, 54321u);
  EXPECT_EQ(rx.flags, (uint32_t)(ST22P_RX_FLAG_BLOCK_GET | ST22P_RX_FLAG_DISABLE_BOXES |
                                 ST22P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME |
                                 ST22P_RX_FLAG_ENABLE_RTCP));
}

TEST_F(MtlSessionTest, EachFieldOfAudio) {
  CreateGood(Unusual(MTL_SESSION_AUDIO, MTL_SESSION_TX));
  const st30p_tx_ops& tx = *ut_pipe_st30p_tx_ops();
  ExpectTx(tx);
  ExpectAudio(tx);
  EXPECT_EQ(tx.flags, (uint32_t)(ST30P_TX_FLAG_BLOCK_GET | ST30P_TX_FLAG_USER_PACING));
  EXPECT_EQ(mtl_session_free(s, 0), 0);

  CreateGood(Unusual(MTL_SESSION_AUDIO, MTL_SESSION_RX));
  const st30p_rx_ops& rx = *ut_pipe_st30p_rx_ops();
  ExpectRx(rx);
  ExpectAudio(rx);
  EXPECT_EQ(rx.flags,
            (uint32_t)(ST30P_RX_FLAG_BLOCK_GET | ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME));
}

TEST_F(MtlSessionTest, EachFieldOfAnc) {
  CreateGood(Unusual(MTL_SESSION_ANC, MTL_SESSION_TX));
  const st40p_tx_ops& tx = *ut_pipe_st40p_tx_ops();
  ExpectTx(tx);
  EXPECT_EQ(tx.fps, ST_FPS_P25);
  EXPECT_TRUE(tx.interlaced);
  EXPECT_EQ(tx.max_udw_buff_size, 3333u);
  EXPECT_EQ(tx.flags, (uint32_t)(ST40P_TX_FLAG_BLOCK_GET | ST40P_TX_FLAG_USER_PACING |
                                 ST40P_TX_FLAG_USER_TIMESTAMP));
  EXPECT_EQ(mtl_session_free(s, 0), 0);

  CreateGood(Unusual(MTL_SESSION_ANC, MTL_SESSION_RX));
  const st40p_rx_ops& rx = *ut_pipe_st40p_rx_ops();
  ExpectRx(rx);
  EXPECT_TRUE(rx.interlaced);
  EXPECT_EQ(rx.max_udw_buff_size, 3333u);
  EXPECT_EQ(rx.flags, (uint32_t)ST40P_RX_FLAG_BLOCK_GET);
}

/* ---- update ---- */

/* Both legs, for all pipelines. */
TEST_F(MtlSessionTest, UpdateMovesEachLeg) {
  for (int media = MTL_SESSION_VIDEO; media <= MTL_SESSION_ANC; media++)
    for (mtl_session_dir dir : {MTL_SESSION_TX, MTL_SESSION_RX}) {
      SCOPED_TRACE(testing::Message() << "media " << media << " dir " << dir);
      mtl_session_config c = Unusual((mtl_session_media)media, dir);
      ut_pipe_reset();
      CreateGood(c);
      SetText(c.leg[0].ip, "239.1.1.1");
      SetText(c.leg[1].ip, "239.2.2.2");
      c.leg[0].udp_port = 6001;
      c.leg[1].udp_port = 6002;
      if (dir == MTL_SESSION_RX) {
        SetText(c.leg[0].source_ip, "10.1.1.1");
        SetText(c.leg[1].source_ip, "10.2.2.2");
      }
      EXPECT_EQ(mtl_session_update(s, &c), 0) << mtl_last_error();
      EXPECT_EQ(ut_pipe_calls()->update, 1);
      if (dir == MTL_SESSION_TX) {
        EXPECT_THAT(ut_pipe_dest()->dip_addr[0], ElementsAre(239, 1, 1, 1));
        EXPECT_THAT(ut_pipe_dest()->dip_addr[1], ElementsAre(239, 2, 2, 2));
        EXPECT_THAT(ut_pipe_dest()->udp_port, ElementsAre(6001, 6002));
      } else {
        EXPECT_THAT(ut_pipe_source()->ip_addr[0], ElementsAre(239, 1, 1, 1));
        EXPECT_THAT(ut_pipe_source()->ip_addr[1], ElementsAre(239, 2, 2, 2));
        EXPECT_THAT(ut_pipe_source()->mcast_sip_addr[0], ElementsAre(10, 1, 1, 1));
        EXPECT_THAT(ut_pipe_source()->mcast_sip_addr[1], ElementsAre(10, 2, 2, 2));
        EXPECT_THAT(ut_pipe_source()->udp_port, ElementsAre(6001, 6002));
      }
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
}

/* One change of leg 1 alone is seen. */
TEST_F(MtlSessionTest, UpdateOfOnlyTheSecondLeg) {
  mtl_session_config c = Unusual(MTL_SESSION_AUDIO, MTL_SESSION_RX);
  CreateGood(c);
  c.leg[1].udp_port++;
  EXPECT_EQ(mtl_session_update(s, &c), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 1);
  SetText(c.leg[1].source_ip, "10.2.2.2");
  EXPECT_EQ(mtl_session_update(s, &c), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 2);
  SetText(c.leg[1].ip, "239.2.2.2");
  EXPECT_EQ(mtl_session_update(s, &c), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 3);
}

TEST_F(MtlSessionTest, UpdateMovesTheSender) {
  const uint8_t ip[] = {239, 1, 1, 1};
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);

  EXPECT_EQ(mtl_session_update(s, &c), 0) << mtl_last_error();
  EXPECT_EQ(ut_pipe_calls()->update, 0); /* the same */
  SetText(c.leg[0].ip, "239.1.1.1");
  c.leg[0].udp_port = 6000;
  c.name = "another name does not matter";
  EXPECT_EQ(mtl_session_update(s, &c), 0) << mtl_last_error();
  EXPECT_EQ(ut_pipe_calls()->update, 1);
  EXPECT_THAT(ut_pipe_dest()->dip_addr[0], ElementsAreArray(ip));
  EXPECT_EQ(ut_pipe_dest()->udp_port[0], 6000);
  EXPECT_EQ(mtl_session_update(s, &c), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 1);
}

TEST_F(MtlSessionTest, UpdateMovesTheReceiver) {
  const uint8_t ip[] = {239, 1, 1, 1}, from[] = {192, 168, 85, 9};
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  CreateGood(c);
  SetText(c.leg[0].ip, "239.1.1.1");
  SetText(c.leg[0].source_ip, "192.168.85.9");
  EXPECT_EQ(mtl_session_update(s, &c), 0) << mtl_last_error();
  EXPECT_THAT(ut_pipe_source()->ip_addr[0], ElementsAreArray(ip));
  EXPECT_THAT(ut_pipe_source()->mcast_sip_addr[0], ElementsAreArray(from));
  EXPECT_EQ(ut_pipe_source()->udp_port[0], 20000);
}

TEST_F(MtlSessionTest, UpdateOfAnotherFieldNamesIt) {
  struct Change {
    mtl_session_media media;
    const char* field;
    void (*change)(mtl_session_config& c);
  };
#define SET(field, value) #field, [](auto& c) { c.field = value; }
  const std::vector<Change> changes = {
      {MTL_SESSION_ANC, "dir",
       [](auto& c) {
         c = Unusual(MTL_SESSION_ANC, MTL_SESSION_RX);
         c.flags = 0;
       }},
      {MTL_SESSION_ANC, "media",
       [](auto& c) { c = Unusual(MTL_SESSION_AUDIO, MTL_SESSION_TX); }},
      {MTL_SESSION_ANC, "the number of legs", [](auto& c) { c.leg[1] = {}; }},
      {MTL_SESSION_ANC, "leg[0].port",
       [](auto& c) { std::swap(c.leg[0].port, c.leg[1].port); }},
      {MTL_SESSION_VIDEO, SET(flags, 0)},
      {MTL_SESSION_ANC, SET(delay_ns, 1)},
      {MTL_SESSION_AUDIO, SET(payload_type, 100)},
      {MTL_SESSION_AUDIO, SET(ssrc, 1)},
      {MTL_SESSION_AUDIO, SET(frame_count, 4)},
      {MTL_SESSION_VIDEO, SET(video.width, 640)},
      {MTL_SESSION_VIDEO, SET(video.height, 720)},
      {MTL_SESSION_VIDEO, SET(video.fps, ST_FPS_P25)},
      {MTL_SESSION_VIDEO, SET(video.interlaced, false)},
      {MTL_SESSION_COMPRESSED, "video.frame_fmt",
       [](auto& c) { c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE; }},
      {MTL_SESSION_VIDEO, SET(video.linesize, 4001)},
      {MTL_SESSION_VIDEO, SET(video.pacing, ST21_PACING_NARROW)},
      {MTL_SESSION_VIDEO, SET(video.packing, ST20_PACKING_BPM)},
      {MTL_SESSION_COMPRESSED, SET(codec.codec, ST22_CODEC_JPEGXS)},
      {MTL_SESSION_COMPRESSED, SET(codec.codestream_size, 54322)},
      {MTL_SESSION_COMPRESSED, SET(codec.quality, ST22_QUALITY_MODE_SPEED)},
      {MTL_SESSION_COMPRESSED, SET(codec.threads, 8)},
      {MTL_SESSION_COMPRESSED, SET(codec.no_boxes, false)},
      {MTL_SESSION_AUDIO, SET(audio.fmt, ST30_FMT_PCM16)},
      {MTL_SESSION_AUDIO, SET(audio.channels, 4)},
      {MTL_SESSION_AUDIO, SET(audio.sampling, ST30_SAMPLING_48K)},
      {MTL_SESSION_AUDIO, SET(audio.ptime, ST30_PTIME_125US)},
      {MTL_SESSION_AUDIO, SET(audio.frame_samples, 48)},
      {MTL_SESSION_ANC, SET(anc.fps, ST_FPS_P50)},
      {MTL_SESSION_ANC, SET(anc.interlaced, false)},
      {MTL_SESSION_ANC, SET(anc.max_size, 3334)},
  };
#undef SET
  for (const Change& change : changes) {
    SCOPED_TRACE(change.field);
    mtl_session_config c = Unusual(change.media, MTL_SESSION_TX);
    CreateGood(c);
    change.change(c);
    SetText(c.leg[0].ip, "239.1.1.1");
    EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
    EXPECT_THAT(mtl_last_error(),
                HasSubstr(std::string("cannot change ") + change.field + ":"));
    EXPECT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
  }
  EXPECT_EQ(ut_pipe_calls()->update, 0);

  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);
  c.video.wire_fmt = ST20_FMT_YUV_422_8BIT; /* needs a session without a line gap */
  EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("cannot change video.wire_fmt:"));
  SetText(c.leg[0].ip, "nowhere");
  EXPECT_EQ(mtl_session_update(s, &c), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("leg[0].ip"));
  EXPECT_EQ(ut_pipe_calls()->update, 0);
}

/* With two legs the first can have moved already. */
TEST_F(MtlSessionTest, FailedUpdateGoesBackToTheOldAddresses) {
  const uint8_t old_ip[] = {239, 168, 85, 20};
  const mtl_session_config before = VideoConfig(MTL_SESSION_TX);
  mtl_session_config c = before;
  CreateGood(before);
  SetText(c.leg[0].ip, "239.1.1.1");
  ut_pipe_fail_update(-EIO, 1);
  EXPECT_EQ(mtl_session_update(s, &c), -EIO);
  EXPECT_THAT(mtl_last_error(), HasSubstr("goes on with the old"));
  EXPECT_EQ(ut_pipe_calls()->update, 2);
  EXPECT_THAT(ut_pipe_dest()->dip_addr[0], ElementsAreArray(old_ip));
  EXPECT_EQ(mtl_session_update(s, &before), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 2); /* it has them */

  ut_pipe_fail_update(-EIO, 2);
  EXPECT_EQ(mtl_session_update(s, &c), -EIO);
  EXPECT_THAT(mtl_last_error(), HasSubstr("update again"));
  EXPECT_EQ(ut_pipe_calls()->update, 4);
  EXPECT_EQ(mtl_session_update(s, &before), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 5); /* nobody knows what it has */
  EXPECT_THAT(ut_pipe_dest()->dip_addr[0], ElementsAreArray(old_ip));
  EXPECT_EQ(mtl_session_update(s, &before), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 5);
}

TEST_F(MtlSessionTest, InfoDuringAnUpdate) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  SetText(c.leg[1].ip, "239.168.86.20");
  CreateGood(c);
  std::atomic<bool> stop{false};
  std::thread reader([&] {
    mtl_session_info info;
    while (!stop) {
      EXPECT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
      EXPECT_STREQ(info.src_ip[1], "192.168.85.61");
    }
  });
  for (int i = 0; i < 2000; i++) {
    c.leg[0].udp_port = c.leg[1].udp_port = 5000 + i;
    EXPECT_EQ(mtl_session_update(s, &c), 0);
  }
  stop = true;
  reader.join();
}

TEST_F(MtlSessionTest, FailedUpdateCanBeTriedAgain) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);
  SetText(c.leg[0].ip, "192.168.85.99");
  ut_pipe_fail_update(-EIO, 1);
  EXPECT_EQ(mtl_session_update(s, &c), -EIO);
  EXPECT_EQ(mtl_session_update(s, &c), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 3); /* and one back to the old address */
}

/* ---- frames ---- */

TEST_F(MtlSessionTest, I420HasWholeChromaLines) {
  mtl_frame* f = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.video.frame_fmt = ST_FRAME_FMT_YUV420PLANAR8;
  CreateGood(c);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0) << mtl_last_error();
  EXPECT_EQ(f->linesize[0], 1920u);
  EXPECT_EQ(f->linesize[1], 960u);
  EXPECT_EQ(f->linesize[2], 960u);
  auto start = [&](int i) { return (uint8_t*)f->addr[i] - (uint8_t*)f->addr[0]; };
  EXPECT_EQ(start(1), 1920 * 1080);
  EXPECT_EQ(start(2), 1920 * 1080 + 960 * 540);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

TEST_F(MtlSessionTest, SendAFrame) {
  mtl_frame* f = nullptr;
  CreateGood(WireConfig(MTL_SESSION_TX));

  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0) << mtl_last_error();
  const st_frame* below = static_cast<st_frame*>(ut_pipe_frame(0));
  EXPECT_EQ(f->addr[0], below->addr[0]);
  EXPECT_EQ(f->linesize[0], 4800u);
  EXPECT_EQ(f->buffer_size, 4800u * 1080);
  EXPECT_EQ(f->data_size, f->buffer_size);
  EXPECT_EQ(f->index, 0u);
  EXPECT_EQ(f->opaque, nullptr);
  f->second_field = true;
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(ut_pipe_calls()->put, 0); /* it leaves at the release */
  EXPECT_EQ(mtl_frame_release(f), 0) << mtl_last_error();
  EXPECT_EQ(ut_pipe_calls()->put, 1);
  EXPECT_EQ(ut_pipe_calls()->abort, 0);
  EXPECT_TRUE(below->second_field);
  ut_pipe_done(1);
}

TEST_F(MtlSessionTest, ReleaseWithoutSubmitDoesNotSend) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(ut_pipe_calls()->put, 0);
  EXPECT_EQ(ut_pipe_calls()->abort, 1);
}

TEST_F(MtlSessionTest, OpaqueAndIndexStayWithTheFrame) {
  mtl_frame* f[3];
  int tag[3];
  CreateGood(VideoConfig(MTL_SESSION_TX));
  for (int i = 0; i < 3; i++) {
    ASSERT_EQ(mtl_frame_acquire(s, &f[i], 0), 0);
    EXPECT_EQ(f[i]->index, (uint32_t)i);
    f[i]->opaque = &tag[i];
  }
  mtl_frame* none;
  EXPECT_EQ(mtl_frame_acquire(s, &none, 0), -ETIMEDOUT);
  EXPECT_EQ(none, nullptr);
  /* only the last one is back: it has its own opaque and not that of the first */
  EXPECT_EQ(mtl_frame_release(f[2]), 0);
  ASSERT_EQ(mtl_frame_acquire(s, &none, 0), 0);
  EXPECT_EQ(none, f[2]);
  EXPECT_EQ(none->opaque, &tag[2]);
  EXPECT_EQ(none->index, 2u);
  for (int i = 0; i < 3; i++) EXPECT_EQ(mtl_frame_release(f[i]), 0);
}

TEST_F(MtlSessionTest, ReceiveAFrame) {
  mtl_frame* f = nullptr;
  st20_rx_tp_meta tp;
  mtl_session_config c = WireConfig(MTL_SESSION_RX);
  c.flags = MTL_SESSION_FLAG_INCOMPLETE;
  CreateGood(c);

  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -ETIMEDOUT);
  st_frame* below = static_cast<st_frame*>(ut_pipe_frame(0));
  below->status = ST_FRAME_STATUS_CORRUPTED;
  below->data_size = 1000;
  below->rtp_timestamp = 1234;
  below->pkts_total = 100;
  below->pkts_recv[0] = 90;
  below->pkts_recv[1] = 80;
  below->second_field = true;
  below->tp[1] = &tp;
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->cause, MTL_CAUSE_PACKET_LOSS);
  EXPECT_EQ(f->data_size, 1000u);
  EXPECT_EQ(f->rtp_timestamp, 1234u);
  EXPECT_EQ(f->pkts_arrived, 100u);
  EXPECT_EQ(f->pkts_recv[0], 90u);
  EXPECT_EQ(f->pkts_recv[1], 80u);
  EXPECT_TRUE(f->second_field);
  EXPECT_EQ(f->timing[0], nullptr);
  EXPECT_EQ(f->timing[1], &tp);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("receiver"));
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(ut_pipe_calls()->put, 1);

  below->status = ST_FRAME_STATUS_RECONSTRUCTED;
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
  EXPECT_EQ(mtl_frame_release(f), 0);

  below->status = ST_FRAME_STATUS_DROPPED; /* a reason that the layer does not know */
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->cause, MTL_CAUSE_UNKNOWN);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

/* Both mistakes leave the frame and the session as they were. */
TEST_F(MtlSessionTest, SubmitAndReleaseTwice) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("submitted already"));
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(mtl_frame_release(f), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("not yours"));
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
  EXPECT_EQ(ut_pipe_calls()->put, 1);
  EXPECT_EQ(ut_pipe_calls()->abort, 0);
  ut_pipe_done(1);
}

TEST_F(MtlSessionTest, RefusedSubmitLeavesTheFrameYours) {
  mtl_frame* f = nullptr;
  mtl_session_handle other = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);

  EXPECT_EQ(mtl_frame_submit(s, f, 1ull << 63), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("media_time is 9223372036854775808"));
  f->data_size--;
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("frame.data_size"));
  f->data_size++;
  EXPECT_EQ(mtl_frame_submit(nullptr, f, 0), -EINVAL);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
  ut_pipe_done(1);

  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_session_create(mt, &c, &other), 0);
  EXPECT_EQ(mtl_frame_submit(other, f, 0), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("another session"));
  EXPECT_EQ(mtl_session_free(other, 0), 0);
  EXPECT_EQ(mtl_frame_submit(other, f, 0), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("freed"));
  EXPECT_EQ(mtl_frame_release(f), -EIO); /* the stub has only one pipeline */
}

/* ---- the media time of a receiver ---- */

class MtlSessionRxTimeTest : public MtlSessionTest {
 protected:
  /* The frame that has this RTP timestamp, if the clock says now. */
  mtl_frame Receive(uint32_t rtp, uint64_t now) {
    mtl_frame* f = nullptr;
    mtl_frame copy = {};
    ut_session_set_clock(now);
    void* below = ut_pipe_frame(0);
    if (media == MTL_SESSION_AUDIO)
      static_cast<st30_frame*>(below)->rtp_timestamp = rtp;
    else if (media == MTL_SESSION_ANC)
      static_cast<st40_frame_info*>(below)->rtp_timestamp = rtp;
    else
      static_cast<st_frame*>(below)->rtp_timestamp = rtp;
    ut_pipe_done(1);
    EXPECT_EQ(mtl_frame_acquire(s, &f, 0), 0) << mtl_last_error();
    if (f) {
      copy = *f;
      EXPECT_EQ(mtl_frame_release(f), 0);
    }
    return copy;
  }
  void Open(mtl_session_media m, std::function<void(mtl_session_config&)> change) {
    if (s) {
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
    media = m;
    mtl_session_config c = Unusual(m, MTL_SESSION_RX);
    c.flags = 0;
    change(c);
    CreateGood(c);
  }
  /* The RTP timestamp starts again between the third and the fourth. */
  static std::vector<uint64_t> Times(uint64_t clock) {
    uint64_t now = 1798502437 * ST_NS_PER_S;
    uint64_t round =
        (static_cast<unsigned __int128>(now) * clock / ST_NS_PER_S >> 32) + 1;
    auto at = static_cast<uint64_t>((static_cast<unsigned __int128>(round) << 32) *
                                    ST_NS_PER_S / clock);
    return {now, at - ST_NS_PER_S, at - 1000, at + 1000, at + ST_NS_PER_S};
  }
  const int64_t kHour = 3600 * static_cast<int64_t>(ST_NS_PER_S);
  mtl_session_media media = MTL_SESSION_VIDEO;
};

TEST_F(MtlSessionRxTimeTest, EachFrameHasItsExactTime) {
  for (mtl_session_media m : {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED}) {
    for (int fps = 0; fps < ST_FPS_MAX; fps++) {
      SCOPED_TRACE("media " + std::to_string(m) + " fps " + std::to_string(fps));
      auto rate = static_cast<st_fps>(fps);
      uint32_t num, den;
      st_fps_rational(rate, &num, &den);
      Open(m, [&](mtl_session_config& c) { c.video.fps = rate; });
      for (uint64_t time : Times(90000)) {
        uint64_t k0 = st_frame_index_at(rate, time);
        for (uint64_t k = k0; k < k0 + 8; k++) {
          auto ticks = static_cast<unsigned __int128>(k) * den * 90000;
          uint64_t start = st_frame_media_time(rate, k);
          for (int64_t late : {-5 * kHour, int64_t{0}, 5 * kHour}) {
            /* a sender that rounds down, one that rounds to the nearest tick, and one
             * that rounds down the time in ns and then the tick */
            for (auto tick : {ticks / num, (ticks + num / 2) / num,
                              static_cast<unsigned __int128>(start) * 9 / 100000}) {
              mtl_frame f = Receive(static_cast<uint32_t>(tick), start + late);
              ASSERT_EQ(f.media_index, k);
              ASSERT_EQ(f.media_time, start);
              ASSERT_EQ(f.margin_ns, 0);
            }
          }
          /* a sender without the grid of the frames: the time of the RTP timestamp */
          uint64_t off = ticks / num + 100;
          mtl_frame f = Receive(static_cast<uint32_t>(off), start);
          ASSERT_EQ(f.media_index, k);
          ASSERT_EQ(f.media_time, st_sample_media_time(90000, off));
        }
      }
    }
  }
}

TEST_F(MtlSessionRxTimeTest, AudioHasTheNumberOfItsFirstSample) {
  const std::pair<st30_sampling, uint32_t> rates[] = {{ST30_SAMPLING_48K, 48000},
                                                      {ST30_SAMPLING_96K, 96000}};
  for (const auto& rate : rates) {
    Open(MTL_SESSION_AUDIO, [&](mtl_session_config& c) {
      c.audio.sampling = rate.first;
      c.audio.ptime = ST30_PTIME_1MS;
      c.audio.frame_samples = 0;
    });
    for (uint64_t time : Times(rate.second)) {
      uint64_t n = static_cast<uint64_t>(static_cast<unsigned __int128>(time) *
                                         rate.second / ST_NS_PER_S);
      for (int64_t late : {-5 * kHour, int64_t{0}, 5 * kHour}) {
        mtl_frame f = Receive(static_cast<uint32_t>(n), time + late);
        ASSERT_EQ(f.media_index, n);
        ASSERT_EQ(f.media_time, st_sample_media_time(rate.second, n));
      }
    }
  }
}

/* A receiver of ANC does not know the frame rate. The time is rounded down to a tick, so
 * the first frame that is not before it is the one that the sender meant. */
TEST_F(MtlSessionRxTimeTest, AncHasTheTimeOfItsRtpTimestamp) {
  Open(MTL_SESSION_ANC, [](mtl_session_config&) {});
  for (int fps = 0; fps < ST_FPS_MAX; fps++) {
    auto rate = static_cast<st_fps>(fps);
    uint32_t num, den;
    st_fps_rational(rate, &num, &den);
    for (uint64_t time : Times(90000)) {
      uint64_t k = st_frame_index_at(rate, time);
      uint64_t tick =
          static_cast<uint64_t>(static_cast<unsigned __int128>(k) * den * 90000 / num);
      mtl_frame f = Receive(static_cast<uint32_t>(tick), time);
      ASSERT_EQ(f.media_index, 0u);
      ASSERT_EQ(f.media_time, st_sample_media_time(90000, tick));
      ASSERT_EQ(st_frame_index_at(rate, f.media_time), k);
    }
  }
}

/* ---- the media time of a sender ---- */

const mtl_session_media kAllMedia[] = {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED,
                                       MTL_SESSION_AUDIO, MTL_SESSION_ANC};

/* progressive, 25 fps */
mtl_session_config PlainTx(mtl_session_media media) {
  mtl_session_config c = Unusual(media, MTL_SESSION_TX);
  c.video.interlaced = c.anc.interlaced = false;
  if (media == MTL_SESSION_ANC) c.anc.fps = ST_FPS_P25;
  if (media == MTL_SESSION_VIDEO || media == MTL_SESSION_COMPRESSED)
    c.video.fps = ST_FPS_P25;
  return c;
}

/* MTL does not wait longer. The frame stays with the program, which can submit it later.
 */
TEST_F(MtlSessionTest, ATimeMoreThanOneSecondAheadIsRefused) {
  const uint64_t now = 1798502437 * ST_NS_PER_S, frame = 40000000; /* 25 fps */
  for (mtl_session_media media : kAllMedia) {
    for (uint64_t delay : {uint64_t{0}, uint64_t{500000000}, MTL_DELAY_ANY}) {
      SCOPED_TRACE(std::to_string(media) + " delay " + std::to_string(delay));
      const bool any = delay == MTL_DELAY_ANY;
      mtl_session_config c = PlainTx(media);
      c.delay_ns = delay;
      CreateGood(c);
      ut_session_set_clock(now);
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
      uint64_t late = any                          ? 0
                      : media == MTL_SESSION_AUDIO ? delay
                                                   : (delay + 39999999) / frame * frame;
      uint64_t far = now + ST_NS_PER_S - late;
      for (uint64_t time : {far, far + 3600 * ST_NS_PER_S}) {
        EXPECT_EQ(mtl_frame_submit(s, f, time), any ? 0 : -ERANGE);
        if (any) break;
        EXPECT_THAT(mtl_last_error(), ::testing::HasSubstr("ms from now"));
      }
      if (!any) {
        ut_session_set_clock(now + frame);
        EXPECT_EQ(mtl_frame_submit(s, f, far), 0) << mtl_last_error();
      }
      EXPECT_EQ(mtl_frame_release(f), 0);
      ut_pipe_done(1);
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
  }
}

/* 1 ms on both sides of the limit, which leaves 4 ms for the TR offset. */
TEST_F(MtlSessionTest, TheLimitOfATimeThatIsAhead) {
  const uint64_t now = 1798502437 * ST_NS_PER_S;
  for (mtl_session_media media : kAllMedia) {
    for (bool interlaced : {false, true}) {
      if (interlaced && media == MTL_SESSION_AUDIO) continue;
      SCOPED_TRACE(std::to_string(media) + " interlaced " + std::to_string(interlaced));
      mtl_session_config c = PlainTx(media);
      if (media == MTL_SESSION_ANC) {
        c.anc.interlaced = interlaced;
      } else {
        c.video.interlaced = interlaced;
      }
      CreateGood(c);
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
      uint64_t start = now + 2 * ST_NS_PER_S; /* a frame of 25 fps, with an even number */
      start -= start % 80000000;
      ut_session_set_clock(start - MTL_MS(997));
      EXPECT_EQ(mtl_frame_submit(s, f, start), -ERANGE);
      ut_session_set_clock(start - MTL_MS(995));
      EXPECT_EQ(mtl_frame_submit(s, f, start), 0) << mtl_last_error();
      EXPECT_EQ(mtl_frame_release(f), 0);
      ut_pipe_done(1);
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
  }
}

TEST_F(MtlSessionTest, TheDelayReachesThePipeline) {
  struct {
    uint64_t delay;
    uint32_t slots; /* at 25 fps */
  } const cases[] = {{0, 0}, {40000000, 1}, {500000000, 13}, {MTL_DELAY_ANY, 0}};
  for (mtl_session_media media : kAllMedia) {
    for (const auto& d : cases) {
      SCOPED_TRACE(std::to_string(media) + " delay " + std::to_string(d.delay));
      mtl_session_config c = PlainTx(media);
      c.delay_ns = d.delay;
      CreateGood(c);
      ut_pipe_media m = ut_pipe_media_of(0);
      EXPECT_TRUE(m.on);
      EXPECT_EQ(m.any, d.delay == MTL_DELAY_ANY);
      if (media == MTL_SESSION_AUDIO) {
        EXPECT_EQ(m.delay_ns, m.any ? 0 : d.delay);
        EXPECT_EQ(m.frame_samples, c.audio.frame_samples);
      } else {
        EXPECT_EQ(m.delay_slots, d.slots);
      }
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
      ASSERT_EQ(mtl_frame_submit(s, f, 1000000000), 0) << mtl_last_error();
      ASSERT_EQ(mtl_frame_release(f), 0);
      m = ut_pipe_media_of(0);
      EXPECT_EQ(m.time, 1000000000u);
      EXPECT_EQ(m.index, media == MTL_SESSION_AUDIO ? 96000u : 25u);
      ut_pipe_done(1);
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
  }
}

TEST_F(MtlSessionTest, EachResultIsToldOnce) {
  for (mtl_session_media media : kAllMedia) {
    SCOPED_TRACE(media);
    CreateGood(PlainTx(media));
    mtl_frame* f = nullptr;
    auto next = [&] { ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0); };
    auto send = [&](uint64_t time) {
      ASSERT_EQ(mtl_frame_submit(s, f, time), 0) << mtl_last_error();
      ASSERT_EQ(mtl_frame_release(f), 0);
    };
    auto nothing = [&] {
      EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
      EXPECT_EQ(f->media_time, 0u);
      EXPECT_EQ(f->media_index, 0u);
      EXPECT_EQ(f->margin_ns, 0);
    };
    next();
    nothing();
    send(2000000000);
    ut_pipe_result(0, MTL_CAUSE_LATE, -7);
    ut_pipe_done(1);
    next();
    EXPECT_EQ(f->cause, MTL_CAUSE_LATE);
    EXPECT_EQ(f->media_time, 2000000000u);
    EXPECT_EQ(f->media_index, ut_pipe_media_of(0).index);
    EXPECT_EQ(f->margin_ns, -7);
    EXPECT_EQ(mtl_frame_release(f), 0); /* not sent: no new result */
    next();
    nothing();
    send(3000000000);
    ut_pipe_result(0, MTL_CAUSE_NONE, 8);
    ut_pipe_done(1);
    next();
    EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
    EXPECT_EQ(f->media_time, 3000000000u);
    EXPECT_EQ(f->margin_ns, 8);
    send(0);
    ut_pipe_result(0, MTL_CAUSE_NONE, 9);
    ut_pipe_done(1);
    next();
    EXPECT_EQ(f->margin_ns, 0) << "no time, no margin";
    send(3000000000);
    ut_pipe_result(0, MTL_CAUSE_CODEC, 9);
    ut_pipe_done(1);
    next();
    EXPECT_EQ(f->cause, MTL_CAUSE_CODEC);
    EXPECT_EQ(f->margin_ns, 0) << "nobody knows it";
    EXPECT_EQ(mtl_frame_release(f), 0);
    EXPECT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
  }
}

TEST_F(MtlSessionTest, AFieldMustFitItsTime) {
  for (mtl_session_media media : {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED}) {
    for (uint64_t delay : {uint64_t{0}, MTL_DELAY_ANY}) {
      mtl_session_config c = PlainTx(media);
      c.video.interlaced = true;
      c.video.fps = ST_FPS_P50;
      c.delay_ns = delay;
      CreateGood(c);
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
      f->second_field = true;
      EXPECT_EQ(mtl_frame_submit(s, f, 1040000000), delay ? 0 : -EINVAL);
      if (!delay) {
        EXPECT_THAT(mtl_last_error(), HasSubstr("frame.second_field is true"));
        EXPECT_THAT(mtl_last_error(), HasSubstr("field 52"));
        EXPECT_EQ(mtl_frame_submit(s, f, 1060000000), 0) << mtl_last_error();
      }
      EXPECT_EQ(mtl_frame_release(f), 0);
      ut_pipe_done(1);
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
  }
}

/* ---- the status ---- */

uint64_t Sum(const mtl_session_status& t) {
  uint64_t sum = t.frames_ok + t.frames_damaged + t.frames_under_way;
  for (uint64_t lost : t.frames_lost) sum += lost;
  return sum;
}

TEST_F(MtlSessionTest, StatusRefusesAWrongSize) {
  mtl_session_status t;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  EXPECT_EQ(mtl_session_get_status(s, nullptr, sizeof(t)), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("status is NULL"));
  EXPECT_EQ(mtl_session_get_status(s, &t, sizeof(t) - 8), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("sizeof(struct mtl_session_status)"));
  EXPECT_EQ(mtl_session_get_status(nullptr, &t, sizeof(t)), -EINVAL);
  mtl_session_handle gone = s;
  EXPECT_EQ(mtl_session_free(s, 0), 0);
  s = nullptr;
  EXPECT_EQ(mtl_session_get_status(gone, &t, sizeof(t)), -EINVAL);
}

TEST_F(MtlSessionTest, StatusOfASender) {
  for (mtl_session_media media : kAllMedia) {
    SCOPED_TRACE(media);
    ut_pipe_reset();
    CreateGood(PlainTx(media));
    mtl_session_status t;
    auto expect = [&](uint32_t yours, uint64_t total, uint64_t ok, uint64_t late,
                      uint64_t unknown, uint64_t under_way) {
      ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0) << mtl_last_error();
      EXPECT_EQ(t.frames_yours, yours);
      EXPECT_EQ(t.frames_total, total);
      EXPECT_EQ(t.frames_ok, ok);
      EXPECT_EQ(t.frames_damaged, 0u);
      EXPECT_EQ(t.frames_lost[MTL_CAUSE_LATE], late);
      EXPECT_EQ(t.frames_lost[MTL_CAUSE_UNKNOWN], unknown);
      EXPECT_EQ(t.frames_lost[MTL_CAUSE_NONE], 0u);
      EXPECT_EQ(t.frames_under_way, under_way);
      EXPECT_EQ(Sum(t), t.frames_total);
    };
    expect(0, 0, 0, 0, 0, 0);
    mtl_frame *a = nullptr, *b = nullptr;
    ASSERT_EQ(mtl_frame_acquire(s, &a, 0), 0);
    ASSERT_EQ(mtl_frame_acquire(s, &b, 0), 0);
    expect(2, 0, 0, 0, 0, 0);
    ASSERT_EQ(mtl_frame_submit(s, a, 0), 0);
    expect(2, 0, 0, 0, 0, 0);
    ASSERT_EQ(mtl_frame_release(a), 0);
    expect(1, 1, 0, 0, 0, 1);
    ASSERT_EQ(mtl_frame_release(b), 0); /* never sent */
    expect(0, 1, 0, 0, 0, 1);
    ut_pipe_result(0, MTL_CAUSE_NONE, 0);
    expect(0, 1, 1, 0, 0, 0);
    ut_pipe_done(1);
    ASSERT_EQ(mtl_frame_acquire(s, &a, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, a, 1000000000), 0);
    ASSERT_EQ(mtl_frame_release(a), 0);
    ut_pipe_result(0, MTL_CAUSE_LATE, -1);
    expect(0, 2, 1, 1, 0, 0);
    ut_pipe_done(1);
    ut_pipe_fail_put();
    ASSERT_EQ(mtl_frame_acquire(s, &a, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, a, 0), 0);
    EXPECT_EQ(mtl_frame_release(a), -EIO);
    expect(0, 3, 1, 1, 1, 0);
    ut_pipe_done(1);
    EXPECT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
    /* the memory of the session is used again */
    CreateGood(PlainTx(media));
    expect(0, 0, 0, 0, 0, 0);
    EXPECT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
  }
}

TEST_F(MtlSessionTest, StatusOfAReceiver) {
  ut_pipe_numbers n = {};
  n.no_buffer = 100;
  n.incomplete = 20;
  n.pkts_no_buffer = 7;
  n.unrecovered = 8;
  n.leg[0] = {11, 12, 13};
  n.leg[1] = {21, 22, 23};
  for (mtl_session_media media : kAllMedia) {
    for (bool incomplete : {false, true}) {
      SCOPED_TRACE(std::to_string(media) + " incomplete " + std::to_string(incomplete));
      ut_pipe_reset();
      mtl_session_config c = Unusual(media, MTL_SESSION_RX);
      c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
      CreateGood(c);
      n.ready = 5;
      n.codec = 2;
      ut_pipe_set_numbers(&n);
      mtl_session_status t;
      ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0);
      EXPECT_EQ(t.frames_under_way, 3u);
      EXPECT_EQ(Sum(t), t.frames_total);

      auto* below = ut_pipe_frame(0);
      auto status = [&](st_frame_status value) {
        if (media == MTL_SESSION_AUDIO)
          static_cast<st30_frame*>(below)->status = value;
        else if (media == MTL_SESSION_ANC)
          static_cast<st40_frame_info*>(below)->status = value;
        else
          static_cast<st_frame*>(below)->status = value;
      };
      if (media == MTL_SESSION_ANC)
        static_cast<st40_frame_info*>(below)->rtp_marker = true;
      mtl_frame* f = nullptr;
      status(ST_FRAME_STATUS_COMPLETE);
      ut_pipe_done(1);
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
      ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0);
      EXPECT_EQ(t.frames_yours, 1u);
      EXPECT_EQ(mtl_frame_release(f), 0);
      status(ST_FRAME_STATUS_CORRUPTED);
      if (media == MTL_SESSION_ANC)
        static_cast<st40_frame_info*>(below)->seq_discont = true;
      ut_pipe_done(1);
      /* the pipelines give one only with the flag, but that of ANC always */
      bool given = incomplete || media != MTL_SESSION_ANC;
      EXPECT_EQ(mtl_frame_acquire(s, &f, 0), given ? 0 : -ETIMEDOUT);
      if (given) {
        EXPECT_EQ(mtl_frame_release(f), 0);
      }

      ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0);
      EXPECT_EQ(t.frames_yours, 0u);
      EXPECT_EQ(t.frames_ok, 1u);
      EXPECT_EQ(t.frames_damaged, given ? 1u : 0u);
      EXPECT_EQ(t.frames_under_way, 1u);
      EXPECT_EQ(t.frames_lost[MTL_CAUSE_NO_BUFFER], 100u);
      EXPECT_EQ(t.frames_lost[MTL_CAUSE_CODEC], 2u);
      EXPECT_EQ(t.frames_lost[MTL_CAUSE_PACKET_LOSS],
                (incomplete ? 0u : 20u) + (given ? 0u : 1u));
      EXPECT_EQ(t.frames_total, incomplete ? 105u : 125u);
      EXPECT_EQ(Sum(t), t.frames_total);
      EXPECT_EQ(t.pkts_no_buffer, 7u);
      EXPECT_EQ(t.pkts_unrecovered, 8u);
      ASSERT_EQ(t.num_leg, 2u);
      for (int i = 0; i < 2; i++) {
        EXPECT_EQ(t.leg[i].pkts, n.leg[i].pkts);
        EXPECT_EQ(t.leg[i].bytes, n.leg[i].bytes);
        EXPECT_EQ(t.leg[i].pkts_missing, n.leg[i].pkts_missing);
      }
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
  }
}

/* ANC frames in which something is wrong: packets are missing, or their data did not fit
 * or had a wrong checksum, or the end is missing. */
TEST_F(MtlSessionTest, CausesOfDamagedAncFrames) {
  struct Case {
    st_frame_status status;
    bool gap, marker;
    mtl_cause cause;
    bool always; /* you get it without INCOMPLETE too */
  };
  for (const Case& k :
       {Case{ST_FRAME_STATUS_COMPLETE, false, true, MTL_CAUSE_NONE, true},
        Case{ST_FRAME_STATUS_COMPLETE, false, false, MTL_CAUSE_UNKNOWN, true},
        Case{ST_FRAME_STATUS_CORRUPTED, true, true, MTL_CAUSE_PACKET_LOSS, false},
        Case{ST_FRAME_STATUS_CORRUPTED, true, false, MTL_CAUSE_PACKET_LOSS, false},
        Case{ST_FRAME_STATUS_CORRUPTED, false, true, MTL_CAUSE_UNKNOWN, false},
        Case{ST_FRAME_STATUS_CORRUPTED, false, false, MTL_CAUSE_UNKNOWN, false}}) {
    for (bool incomplete : {false, true}) {
      SCOPED_TRACE(std::to_string(k.status) + " gap " + std::to_string(k.gap) +
                   " marker " + std::to_string(k.marker) + " incomplete " +
                   std::to_string(incomplete));
      ut_pipe_reset();
      mtl_session_config c = Unusual(MTL_SESSION_ANC, MTL_SESSION_RX);
      c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
      CreateGood(c);
      auto* below = static_cast<st40_frame_info*>(ut_pipe_frame(0));
      below->status = k.status;
      below->seq_discont = k.gap;
      below->rtp_marker = k.marker;
      ut_pipe_numbers n = {};
      n.ready = 1;
      ut_pipe_set_numbers(&n);
      ut_pipe_done(1);
      bool given = incomplete || k.always;
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), given ? 0 : -ETIMEDOUT);
      if (given) {
        EXPECT_EQ(f->cause, k.cause);
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
      mtl_session_status t;
      ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0);
      EXPECT_EQ(t.frames_ok, k.cause ? 0u : 1u);
      EXPECT_EQ(t.frames_damaged, k.cause && given ? 1u : 0u);
      if (k.cause) {
        EXPECT_EQ(t.frames_lost[k.cause], given ? 0u : 1u);
      }
      EXPECT_EQ(t.frames_under_way, 0u);
      EXPECT_EQ(Sum(t), t.frames_total);
      EXPECT_EQ(mtl_session_free(s, 0), 0);
      s = nullptr;
    }
  }
}

/* As with a second packet core. The frames that the pipeline has are still counted. */
TEST_F(MtlSessionTest, StatusOfAReceiverWithoutTheNumbersOfItsSession) {
  ut_pipe_numbers n = {};
  n.ready = 5;
  n.codec = 1;
  n.no_buffer = n.incomplete = n.pkts_no_buffer = n.unrecovered = MTL_NOT_COUNTED;
  for (auto& leg : n.leg) leg = {MTL_NOT_COUNTED, MTL_NOT_COUNTED, MTL_NOT_COUNTED};
  for (bool incomplete : {false, true}) {
    SCOPED_TRACE(incomplete);
    ut_pipe_reset();
    mtl_session_config c = VideoConfig(MTL_SESSION_RX);
    c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
    CreateGood(c);
    ut_pipe_set_numbers(&n);
    mtl_session_status t;
    ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0);
    EXPECT_EQ(t.frames_total, MTL_NOT_COUNTED);
    EXPECT_EQ(t.frames_lost[MTL_CAUSE_NO_BUFFER], MTL_NOT_COUNTED);
    /* with the flag they are all acquired, and none is lost */
    EXPECT_EQ(t.frames_lost[MTL_CAUSE_PACKET_LOSS], incomplete ? 0 : MTL_NOT_COUNTED);
    EXPECT_EQ(t.frames_lost[MTL_CAUSE_CODEC], 1u);
    EXPECT_EQ(t.frames_under_way, 4u);
    EXPECT_EQ(t.leg[0].bytes, MTL_NOT_COUNTED);
    EXPECT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
  }
}

/* frames_under_way is calculated from the others, so the sum holds also if it is wrong:
 * a frame that moves on in a bad moment makes it less than 0, a very large number. */
TEST_F(MtlSessionTest, StatusWhileAFrameIsSent) {
  CreateGood(PlainTx(MTL_SESSION_VIDEO));
  auto send = [](void* session) {
    auto s = static_cast<mtl_session_handle>(session);
    mtl_frame* f = nullptr;
    ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
    ASSERT_EQ(mtl_frame_release(f), 0);
    ut_pipe_result(static_cast<int>(f->index), MTL_CAUSE_NONE, 0);
  };
  mtl_session_status t;
  ut_pipe_on_status(send, s);
  ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0);
  EXPECT_LE(t.frames_under_way, 1u);
  EXPECT_EQ(Sum(t), t.frames_total);

  /* the frame is back before the release returns */
  static mtl_session_status during;
  during = {};
  ut_pipe_on_put(
      [](void* session) {
        ut_pipe_result(1, MTL_CAUSE_NONE, 0);
        EXPECT_EQ(mtl_session_get_status(static_cast<mtl_session_handle>(session),
                                         &during, sizeof(during)),
                  0);
      },
      s);
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(f->index, 1u);
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(during.frames_total, 2u);
  EXPECT_EQ(during.frames_ok, 2u);
  EXPECT_EQ(during.frames_under_way, 0u);
  ut_pipe_done(2);
}

TEST_F(MtlSessionTest, StatusWhileAFrameArrives) {
  CreateGood(VideoConfig(MTL_SESSION_RX));
  auto receive = [](void* session) {
    ut_pipe_numbers n = {};
    n.ready = 1;
    ut_pipe_set_numbers(&n);
    ut_pipe_done(1);
    mtl_frame* f = nullptr;
    ASSERT_EQ(mtl_frame_acquire(static_cast<mtl_session_handle>(session), &f, 0), 0);
    ASSERT_EQ(mtl_frame_release(f), 0);
  };
  mtl_session_status t;
  ut_pipe_on_status(receive, s);
  ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0);
  EXPECT_LE(t.frames_under_way, 1u);
  EXPECT_EQ(Sum(t), t.frames_total);
  ASSERT_EQ(mtl_session_get_status(s, &t, sizeof(t)), 0);
  EXPECT_EQ(t.frames_ok, 1u);
  EXPECT_EQ(t.frames_under_way, 0u);
}

/* ---- waiting ---- */

TEST_F(MtlSessionTest, AcquireWaitsAsLongAsAsked) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_RX));

  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(35)), -ETIMEDOUT);
  auto waited = std::chrono::steady_clock::now() - start;
  EXPECT_GE(waited, std::chrono::milliseconds(35));
  EXPECT_LT(waited, std::chrono::milliseconds(500));
  EXPECT_LE(ut_pipe_calls()->max_block_ns, MTL_MS(35));
  EXPECT_LE(ut_pipe_calls()->get, 3) << "a wake costs CPU time";

  ut_pipe_reset();
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -ETIMEDOUT);
  EXPECT_EQ(ut_pipe_calls()->max_block_ns, 0u);
  EXPECT_EQ(ut_pipe_calls()->get, 1);
}

/* The timeout of the pipeline is for all threads. */
TEST_F(MtlSessionTest, AWaitDoesNotMakeThatOfAnotherThreadLonger) {
  CreateGood(VideoConfig(MTL_SESSION_RX));
  std::atomic<bool> stop{false};
  std::thread patient([&] {
    mtl_frame* f = nullptr;
    while (!stop) EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(300)), -ETIMEDOUT);
  });
  while (!ut_pipe_gets()) std::this_thread::yield();
  mtl_frame* second = nullptr;
  int before = ut_pipe_gets();
  EXPECT_EQ(mtl_frame_acquire(s, &second, MTL_MS(50)), -ETIMEDOUT);
  EXPECT_GE(ut_pipe_gets() - before, 4) << "10 ms at once";
  for (int i = 0; i < 2000; i++) {
    mtl_frame* f = nullptr;
    uint64_t timeout = i % 100 ? 0 : MTL_MS(1);
    auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(mtl_frame_acquire(s, &f, timeout), -ETIMEDOUT);
    ASSERT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(100));
  }
  stop = true;
  patient.join();
}

/* The pipeline does not tell of a frame that comes back without a submit. */
TEST_F(MtlSessionTest, AFrameReleasedWithoutASubmitEndsTheWait) {
  mtl_frame* f[2] = {};
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.frame_count = 2;
  CreateGood(c);
  for (auto& held : f) ASSERT_EQ(mtl_frame_acquire(s, &held, 0), 0);
  std::thread release([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(mtl_frame_release(f[0]), 0);
  });
  mtl_frame* next = nullptr;
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(mtl_frame_acquire(s, &next, MTL_MS(10000)), 0);
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
  release.join();
  EXPECT_EQ(mtl_frame_release(next), 0);
  EXPECT_EQ(mtl_frame_release(f[1]), 0);
}

TEST_F(MtlSessionTest, FailedSessionEndsTheWait) {
  mtl_frame *held = nullptr, *f = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.frame_count = 2;
  CreateGood(c);
  ASSERT_EQ(mtl_frame_acquire(s, &held, 0), 0);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);

  std::thread fail([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ut_pipe_fatal();
  });
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(10000)), -EIO);
  EXPECT_THAT(mtl_last_error(), HasSubstr("failed"));
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
  fail.join();
  EXPECT_EQ(mtl_frame_submit(s, held, 0), -EIO);
  EXPECT_EQ(mtl_session_update(s, &c), -EIO);
  /* the frame still has one release */
  EXPECT_EQ(mtl_frame_release(held), 0);
  EXPECT_EQ(mtl_frame_release(held), -EINVAL);
  EXPECT_EQ(mtl_session_free(s, MTL_MS(10000)), -ETIMEDOUT);
  s = nullptr;
  EXPECT_EQ(ut_pipe_calls()->free, 1);
}

/* The error comes after the session was looked at, and before the wait of the pipeline.
 */
TEST_F(MtlSessionTest, FailureJustBeforeTheWait) {
  void (*fail)(void*) = [](void*) { ut_pipe_fatal(); };
  void (*fail_and_wait)(void*) = [](void* session) {
    mtl_frame* f = nullptr;
    ut_pipe_fatal();
    /* the timeout of another thread changes nothing */
    EXPECT_EQ(mtl_frame_acquire(static_cast<mtl_session_handle>(session), &f, MTL_MS(1)),
              -EIO);
  };
  for (auto make : {VideoConfig, CompressedConfig}) {
    for (auto hook : {fail, fail_and_wait}) {
      SCOPED_TRACE(make == VideoConfig ? "VIDEO" : "COMPRESSED");
      mtl_frame *held[2] = {}, *f = nullptr;
      mtl_session_config c = make(MTL_SESSION_TX);
      c.frame_count = 2;
      CreateGood(c);
      for (auto& h : held) ASSERT_EQ(mtl_frame_acquire(s, &h, 0), 0);
      ut_pipe_on_get(hook, s);
      auto start = std::chrono::steady_clock::now();
      EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(10000)), -EIO);
      EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
      EXPECT_EQ(ut_pipe_calls()->block_ns, 0u);
      for (auto& h : held) EXPECT_EQ(mtl_frame_release(h), 0);
      FreeFailed();
    }
  }
}

/* The wake of the error ends only one wait of the pipeline, here not the long one. */
TEST_F(MtlSessionTest, FailureEndsTheWaitOfEachThread) {
  mtl_frame *held[2] = {}, *f = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.frame_count = 2;
  CreateGood(c);
  for (auto& h : held) ASSERT_EQ(mtl_frame_acquire(s, &h, 0), 0);
  auto start = std::chrono::steady_clock::now();
  std::thread alone([this] {
    mtl_frame* g = nullptr;
    EXPECT_EQ(mtl_frame_acquire(s, &g, MTL_MS(10000)), -EIO);
  });
  while (!ut_pipe_waiters()) std::this_thread::yield();
  ut_pipe_on_wait([](void*) { ut_pipe_fatal(); }, nullptr);
  EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(10000)), -EIO);
  alone.join();
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
  for (auto& h : held) EXPECT_EQ(mtl_frame_release(h), 0);
  FreeFailed();
}

TEST_F(MtlSessionTest, FailureIsKnownBeforeTheWake) {
  mtl_frame* held = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &held, MTL_MS(50)), 0);
  ut_pipe_on_wake(
      [](void* session) {
        mtl_frame* f = nullptr;
        EXPECT_EQ(ut_pipe_calls()->last_block_ns, 0u);
        EXPECT_EQ(mtl_frame_acquire(static_cast<mtl_session_handle>(session), &f, 0),
                  -EIO);
      },
      s);
  int wakes = ut_pipe_calls()->wake;
  ut_pipe_fatal();
  EXPECT_GT(ut_pipe_calls()->wake, wakes);
  EXPECT_EQ(mtl_frame_release(held), 0);
  FreeFailed();
}

TEST_F(MtlSessionTest, FailureDuringTheCreate) {
  mtl_frame* f = nullptr;
  ut_pipe_fatal_in_create();
  CreateGood(VideoConfig(MTL_SESSION_TX));
  EXPECT_EQ(ut_pipe_calls()->wake, 0) << "there is no pipeline yet";
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -EIO);
  FreeFailed();
}

TEST_F(MtlSessionTest, ADamagedFrameDoesNotStartTheTimeoutAgain) {
  mtl_frame* f = nullptr;
  CreateGood(AncConfig(MTL_SESSION_RX));
  static_cast<st40_frame_info*>(ut_pipe_frame(0))->status = ST_FRAME_STATUS_CORRUPTED;
  ut_pipe_done(1);
  EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(50)), -ETIMEDOUT);
  EXPECT_EQ(ut_pipe_calls()->max_block_ns, MTL_MS(50));
  EXPECT_LT(ut_pipe_calls()->block_ns, MTL_MS(50));
}

/* Without a conversion the pipeline knows only the first plane. */
TEST_F(MtlSessionTest, PlanesOfAFieldThatIsNotConverted) {
  for (bool interlaced : {false, true}) {
    SCOPED_TRACE(interlaced);
    mtl_frame* f = nullptr;
    mtl_session_config c = VideoConfig(MTL_SESSION_RX);
    c.video.wire_fmt = ST20_FMT_YUV_422_PLANAR10LE;
    c.video.interlaced = interlaced;
    CreateGood(c);
    static_cast<st_frame*>(ut_pipe_frame(0))->interlaced = interlaced;
    ut_pipe_done(1);
    ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
    auto* y = static_cast<uint8_t*>(f->addr[0]);
    size_t lines = interlaced ? 540 : 1080;
    EXPECT_EQ(f->addr[1], y + 3840 * lines);
    EXPECT_EQ(f->addr[2], y + (3840 + 1920) * lines);
    EXPECT_EQ(mtl_frame_release(f), 0);
    EXPECT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
  }
}

/* ---- free ---- */

TEST_F(MtlSessionTest, FreeWithAFrameOfYoursIsBusy) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_session_free(s, 0), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("\"camera 1\" is in use: 1"));
  EXPECT_EQ(ut_pipe_calls()->free, 0);

  /* nothing has changed: the frame can be sent, and another one too */
  mtl_frame* second = nullptr;
  EXPECT_EQ(mtl_frame_acquire(s, &second, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_submit(s, second, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_release(second), 0);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_session_free(s, 0), -EBUSY);
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(ut_pipe_calls()->put, 2);
  ut_pipe_done(2);
}

TEST_F(MtlSessionTest, FreeWaitsForTheFramesOnTheirWay) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  std::thread done([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(ut_pipe_calls()->free, 0);
    ut_pipe_done(1);
  });
  EXPECT_EQ(mtl_session_free(s, MTL_MS(10000)), 0) << mtl_last_error();
  done.join();
  EXPECT_EQ(ut_pipe_calls()->free, 1);
  EXPECT_EQ(ut_pipe_calls()->abort, 3); /* so the pipeline has nothing to wait for */

  /* all of it is gone, and each call says so */
  mtl_session_info info;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  mtl_session_handle gone = s;
  s = nullptr;
  EXPECT_EQ(mtl_session_free(gone, 0), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("freed already"));
  EXPECT_EQ(mtl_frame_release(f), -EINVAL);
  EXPECT_EQ(mtl_frame_submit(gone, f, 0), -EINVAL);
  EXPECT_EQ(mtl_frame_acquire(gone, &f, 0), -EINVAL);
  EXPECT_EQ(mtl_session_update(gone, &c), -EINVAL);
  EXPECT_EQ(mtl_session_get_info(gone, &info, sizeof(info)), -EINVAL);
}

TEST_F(MtlSessionTest, FreeAfterTheTimeoutIsStillFree) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(mtl_session_free(s, MTL_MS(20)), -ETIMEDOUT);
  EXPECT_EQ(ut_pipe_calls()->free, 1);
  s = nullptr;
}

TEST_F(MtlSessionTest, FreeOfAReceiverDoesNotWait) {
  CreateGood(VideoConfig(MTL_SESSION_RX));
  EXPECT_EQ(mtl_session_free(s, MTL_MS(10000)), 0);
  s = nullptr;
  EXPECT_EQ(ut_pipe_calls()->get, 0);
}

/* mtl_close() asks for them. */
TEST_F(MtlSessionTest, SessionsAreCounted) {
  char name[32] = "";
  mtl_session_handle second = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  EXPECT_EQ(st_session_count(mt, name, sizeof(name)), 0);
  CreateGood(c);
  c.name = "camera 2";
  ASSERT_EQ(mtl_session_create(mt, &c, &second), 0);
  EXPECT_EQ(st_session_count(mt, name, sizeof(name)), 2);
  EXPECT_STREQ(name, "camera 1");
  EXPECT_EQ(st_session_count(ut_session_not_mt(), name, sizeof(name)), 0);
  EXPECT_EQ(mtl_session_free(s, 0), 0);
  s = second;
  EXPECT_EQ(st_session_count(mt, name, sizeof(name)), 1);
  EXPECT_STREQ(name, "camera 2");
}

/* The memory of a session is used again, and nothing of the old one is left. */
TEST_F(MtlSessionTest, NewSessionStartsEmpty) {
  mtl_frame* f = nullptr;
  for (int i = 0; i < 20; i++) {
    mtl_session_config c = VideoConfig(MTL_SESSION_TX);
    c.frame_count = 2 + i % 7;
    CreateGood(c);
    for (uint32_t n = 0; n < c.frame_count; n++) {
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0) << mtl_last_error();
      EXPECT_EQ(f->opaque, nullptr);
      EXPECT_EQ(f->index, n);
      f->opaque = this;
      ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
      ASSERT_EQ(mtl_frame_release(f), 0);
    }
    ut_pipe_done(8);
    ASSERT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
  }
}

/* ---- wake_fd ---- */

/* Never 0, which is no wake_fd: other tests close stdin, at any time. */
int EventFd(int flags) {
  int any = eventfd(0, flags);
  int fd = fcntl(any, F_DUPFD, 3);
  close(any);
  return fd;
}

class MtlSessionWakeTest : public MtlSessionTest {
 protected:
  void SetUp() override {
    MtlSessionTest::SetUp();
    fd = EventFd(EFD_NONBLOCK);
  }
  void TearDown() override {
    MtlSessionTest::TearDown();
    close(fd);
  }
  uint64_t Read() {
    uint64_t n = 0;
    return read(fd, &n, sizeof(n)) == sizeof(n) ? n : 0;
  }
  int fd = -1;
};

TEST_F(MtlSessionWakeTest, SenderIsAwakeFromTheStart) {
  mtl_frame* f = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.wake_fd = fd;
  CreateGood(c);
  EXPECT_EQ(Read(), 1u);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(Read(), 0u);
  ut_pipe_done(1);
  EXPECT_EQ(Read(), 1u);
  /* another thread can wait for just this frame */
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(Read(), 1u);
  ut_pipe_fatal();
  EXPECT_EQ(Read(), 1u);
  EXPECT_EQ(mtl_session_free(s, 0), -ETIMEDOUT);
  s = nullptr;
}

TEST_F(MtlSessionWakeTest, ReceiverWakesForEachFrame) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  c.wake_fd = fd;
  CreateGood(c);
  EXPECT_EQ(Read(), 0u);
  ut_pipe_done(2);
  EXPECT_EQ(Read(), 2u);
}

TEST_F(MtlSessionWakeTest, ADuplicateLivesUntilTheFree) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  int mine = EventFd(EFD_NONBLOCK);
  int seen = dup(mine);
  c.wake_fd = mine;
  CreateGood(c);
  close(mine);
  ut_pipe_done(1);
  uint64_t n = 0;
  EXPECT_EQ(read(seen, &n, sizeof(n)), (ssize_t)sizeof(n));
  EXPECT_EQ(n, 1u);
  close(seen);
}

/* A tasklet writes to it, so it must never wait. */
TEST_F(MtlSessionWakeTest, FullDescriptorDoesNotBlock) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  uint64_t full = UINT64_MAX - 1;
  c.wake_fd = fd;
  CreateGood(c);
  ASSERT_EQ(write(fd, &full, sizeof(full)), (ssize_t)sizeof(full));
  EXPECT_EQ(ut_pipe_done(1), 1);
  EXPECT_EQ(Read(), full);
}

int OpenDescriptors() {
  int n = 0;
  for (int i = 0; i < 1024; i++) n += fcntl(i, F_GETFD) >= 0;
  return n;
}

TEST_F(MtlSessionWakeTest, FreeAndFailureCloseTheDuplicate) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  c.wake_fd = fd;
  const int before = OpenDescriptors();
  for (int i = 0; i < 3; i++) {
    CreateGood(c);
    EXPECT_EQ(OpenDescriptors(), before + 1);
    EXPECT_EQ(mtl_session_free(s, 0), 0);
    s = nullptr;
    EXPECT_EQ(OpenDescriptors(), before);
  }
  ut_pipe_fail_create("no queue");
  EXPECT_EQ(Create(c), -EIO);
  EXPECT_EQ(OpenDescriptors(), before);
}

TEST_F(MtlSessionWakeTest, UpdateCannotChangeIt) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  c.wake_fd = fd;
  CreateGood(c);
  c.wake_fd = 0;
  EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("cannot change wake_fd:"));
}

TEST_F(MtlSessionWakeTest, RefusesWhatCouldBlockOrIsNoEventfd) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  int blocking = EventFd(0);
  int pipes[2];
  ASSERT_EQ(pipe2(pipes, O_NONBLOCK), 0);
  c.wake_fd = blocking;
  ExpectRefused(c, -EINVAL, "EFD_NONBLOCK");
  c.wake_fd = pipes[1];
  ExpectRefused(c, -EINVAL, "is not an eventfd");
  close(blocking);
  close(pipes[0]);
  close(pipes[1]);
}

/* ---- threads ---- */

/* Threads share a session: no frame is given to two of them, and none is lost. */
TEST_F(MtlSessionTest, ThreadsShareASession) {
  std::atomic<int> owner[8] = {};
  std::atomic<int> sent{0};
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.frame_count = 4;
  ut_pipe_auto_done(true);
  CreateGood(c);

  std::vector<std::thread> threads;
  for (int t = 1; t <= 4; t++)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 2000; i++) {
        mtl_frame* f;
        if (mtl_frame_acquire(s, &f, MTL_MS(1000)) < 0) continue;
        int nobody = 0;
        EXPECT_TRUE(owner[f->index].compare_exchange_strong(nobody, t));
        if (i % 3) {
          EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
          sent++;
        }
        owner[f->index] = 0;
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
    });
  for (auto& t : threads) t.join();
  EXPECT_EQ(ut_pipe_calls()->put, sent);
  EXPECT_EQ(ut_pipe_calls()->put + ut_pipe_calls()->abort, 4 * 2000);
}

/* Of many threads that release a frame, one succeeds. */
TEST_F(MtlSessionTest, ReleaseOfOneFrameByManyThreads) {
  CreateGood(VideoConfig(MTL_SESSION_TX));
  for (int i = 0; i < 200; i++) {
    mtl_frame* f;
    std::atomic<int> good{0};
    ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
    std::vector<std::thread> threads;
    for (int t = 0; t < 3; t++)
      threads.emplace_back([&] { good += mtl_frame_release(f) == 0; });
    for (auto& t : threads) t.join();
    ASSERT_EQ(good, 1);
  }
  EXPECT_EQ(ut_pipe_calls()->abort, 200);
}

}  // namespace
