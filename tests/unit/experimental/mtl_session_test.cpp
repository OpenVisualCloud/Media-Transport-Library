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
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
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
  c.leg[0].ip = "239.168.85.20";
  c.video.width = 1920;
  c.video.height = 1080;
  c.video.fps = mtl_rate{50, 1};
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

class MtlSessionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ut_session_set_clock(1798502437 * MTL_NS_PER_S); /* all times of the tests are past */
    ut_pipe_reset();
    mt = ut_session_mt(2);
  }
  void TearDown() override {
    EXPECT_EQ(mtl_session_free(s), 0) << mtl_last_error();
  }
  int Create(const mtl_session_config& c) {
    return mtl_session_create(mt, &c, &s);
  }
  void CreateGood(const mtl_session_config& c) {
    ASSERT_EQ(Create(c), 0) << mtl_last_error();
    ASSERT_NE(s, nullptr);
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

/* The place of its memory in the pipeline. Only for video. */
int Place(const mtl_frame* f) {
  int i = 0;
  while (static_cast<st_frame*>(ut_pipe_frame(i))->addr[0] != f->addr[0]) i++;
  return i;
}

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
        BAD("DelayInMs", TX, EINVAL, "delay_ns is 40: this looks like ms",
            c.delay_ns = 40),
        BAD("ArpInMs", TX, EINVAL, "arp_timeout_ns is 5000: the unit is ns",
            c.arp_timeout_ns = 5000),
        BAD("DelayOnRx", RX, EINVAL, "delay_ns", c.delay_ns = 1),
        BAD("NoAddress", TX, EINVAL, "leg[0].ip is empty", c.leg[0].ip = nullptr),
        BAD("EmptyAddress", TX, EINVAL, "leg[0].ip is empty", c.leg[0].ip = ""),
        BAD("OnlySecondLeg", RX, EINVAL, "leg[0].ip is empty",
            std::swap(c.leg[0], c.leg[1])),
        BAD("Address", TX, EINVAL, "leg[0].ip is \"239.1.2\"", c.leg[0].ip = "239.1.2"),
        BAD("ZeroAddress", TX, EINVAL, "leg[0].ip is \"0.0.0.0\"",
            c.leg[0].ip = "0.0.0.0"),
        BAD("LongAddress", TX, EINVAL,
            "leg[0].ip is \"239.168.85.200/24\": this is too long",
            c.leg[0].ip = "239.168.85.200/24"),
        BAD("SecondAddress", TX, EINVAL, "leg[1].ip is \"x\"", c.leg[1].ip = "x"),
        BAD("SourceOnTx", TX, EINVAL, "leg[0].source_ip is for a receiver",
            c.leg[0].source_ip = "192.168.85.1"),
        BAD("Source", RX, EINVAL, "leg[0].source_ip is \"y\"", c.leg[0].source_ip = "y"),
        BAD("Port", TX, EINVAL, "leg[0].port is \"eth7\": MTL has 0000:af:01.0, 0000",
            c.leg[0].port = "eth7"),
        BAD("LongPort", TX, EINVAL, "this is too long",
            c.leg[0].port =
                "a port with a name that is longer than MTL_PORT_MAX_LEN, 64 bytes"),
        BAD("SamePortTwice", TX, EINVAL, "leg[1].port is \"0000:af:01.0\"",
            c.leg[1].ip = "239.168.85.21";
            c.leg[1].port = "0000:af:01.0"),
        BAD("SameAddressTwice", TX, EINVAL, "leg[1].ip is \"239.168.85.20\"",
            c.leg[1].ip = "239.168.85.20"),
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
            c.leg[1].port = "0000:af:01.1"),
        BAD("UdpPortWithoutIp", TX, EINVAL, "leg[1].udp_port is set, but leg[1].ip is",
            c.leg[1].udp_port = 20000),
        BAD("SourceWithoutIp", RX, EINVAL, "leg[1].source_ip is set, but leg[1].ip is",
            c.leg[1].source_ip = "10.0.0.1"),
        BAD("Fps", TX, EINVAL, "video.fps is 99/1: it is 24, 25, 30",
            c.video.fps = {99, 1}),
        BAD("NoFps", TX, EINVAL, "video.fps is 0/0", c.video.fps = {}),
        BAD("FpsWithoutDen", TX, EINVAL, "video.fps is 50/0", c.video.fps = {50, 0}),
        BAD("RoundedFps", RX, EINVAL,
            "video.fps is 2997/100: it is 24, 25, 30, 50, 60, "
            "100 or 120 over 1, or 24000, 30000, 60000 or 120000 over 1001, do you mean "
            "30000/1001?",
            c.video.fps = {2997, 100}),
        BAD("FramesOfInterlaced", TX, EINVAL,
            "video.fps is 25/1: interlaced counts fields: 1080i50 is 50/1",
            c.video.fps = {25, 1};
            c.video.interlaced = true),
        BAD("FramesOfInterlacedNtsc", RX, EINVAL, "interlaced counts fields",
            c.video.fps = {30000, 1001};
            c.video.interlaced = true),
        BAD("ArpTimeoutOnRx", RX, EINVAL, "arp_timeout_ns is set, but a video receiver",
            c.arp_timeout_ns = 1),
        BAD("Reserved", RX, EINVAL, "video.reserved is set", c.video.reserved[3] = 1),
        BAD("ReservedOfALeg", TX, EINVAL, "leg[1].reserved is set",
            c.leg[1].reserved[0] = 1),
        BAD("FrameFmt", TX, EINVAL, "video.frame_fmt is 999",
            c.video.frame_fmt = (st_frame_fmt)999),
        BAD("FrameFmtInAGap", TX, EINVAL, "video.frame_fmt is 31",
            c.video.frame_fmt = (st_frame_fmt)31),
        BAD("CodestreamAsPixels", TX, EINVAL, "that is for COMPRESSED",
            c.video.frame_fmt = ST_FRAME_FMT_JPEGXS_CODESTREAM),
        BAD("WireFmt", TX, EINVAL, "video.wire_fmt is 99",
            c.video.wire_fmt = (st20_fmt)99),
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
          EXPECT_EQ(mtl_session_free(s), 0);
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
  EXPECT_EQ(mtl_session_free(s), 0);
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
        BAD("Fps", RX, EINVAL, "video.fps is 99/1", c.video.fps = {99, 1}),
        BAD("FrameFmt", RX, EINVAL, "video.frame_fmt is 999",
            c.video.frame_fmt = (st_frame_fmt)999),
        BAD("ManyFrames", TX, EINVAL, "frame_count is 9", c.frame_count = 9),
        BAD("WireFmt", TX, EINVAL, "video.wire_fmt is set, but a compressed video",
            c.video.wire_fmt = ST20_FMT_YUV_422_8BIT),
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
  c.leg[0].ip = "239.168.85.21";
  c.audio.fmt = MTL_AUDIO_PCM24;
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
        BAD("Fmt", TX, EINVAL, "audio.fmt is 9", c.audio.fmt = (mtl_audio_fmt)9),
        BAD("NoFmt", TX, EINVAL, "audio.fmt is 0: set it to what the other side has",
            c.audio.fmt = {}),
        BAD("SampleRate", TX, EINVAL, "audio.sample_rate is 32000: it is 48000, 96000",
            c.audio.sample_rate = 32000),
        BAD("PacketSamples", TX, EINVAL,
            "audio.packet_samples is 47: with 48000 Hz it is 48, 6, 12, 16, 4 or 192",
            c.audio.packet_samples = 47),
        BAD("PacketOf48kAt44k", TX, EINVAL,
            "audio.packet_samples is 12: with 44100 Hz it is 48, 6 or 4",
            c.audio.sample_rate = 44100;
            c.audio.packet_samples = 12),
        BAD("PacketOf48kAt96k", RX, EINVAL,
            "audio.packet_samples is 48: with 96000 Hz it is 96, 12, 24, 32, 8 or 384",
            c.audio.sample_rate = 96000;
            c.audio.packet_samples = 48),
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
  c.leg[0].ip = "239.168.85.22";
  c.anc.fps = mtl_rate{50, 1};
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
        BAD("Fps", TX, EINVAL, "anc.fps is 99/1", c.anc.fps = {99, 1}),
        BAD("NoFps", TX, EINVAL, "anc.fps is 0/0", c.anc.fps = {}),
        BAD("FpsOfRx", RX, EINVAL, "anc.fps is 1/0", c.anc.fps = {1, 0}),
        BAD("FramesOfInterlaced", TX, EINVAL, "anc.fps is 25/1: interlaced counts",
            c.anc.fps = {25, 1};
            c.anc.interlaced = true),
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
  mtl_session_status status = {};
  EXPECT_EQ(mtl_session_free(nullptr), 0);
  EXPECT_EQ(mtl_session_stop(nullptr), 0);
  EXPECT_EQ(mtl_session_drain(nullptr, 0), 0);
  EXPECT_EQ(mtl_frame_release(nullptr), 0);
  EXPECT_EQ(mtl_session_resume(nullptr), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("The session is NULL"));
  EXPECT_EQ(mtl_session_check(nullptr, &status, sizeof(status)), -EINVAL);
  EXPECT_EQ(mtl_session_update(nullptr, &c), -EINVAL);
  EXPECT_EQ(mtl_session_get_info(nullptr, &info, sizeof(info)), -EINVAL);
  EXPECT_EQ(mtl_frame_acquire(nullptr, &f, 0), -EINVAL);

  CreateGood(c);
  EXPECT_EQ(mtl_frame_acquire(s, nullptr, 0), -EINVAL);
  EXPECT_EQ(mtl_frame_submit(s, nullptr, 0), -EINVAL);
  EXPECT_EQ(mtl_session_update(s, nullptr), -EINVAL);
  EXPECT_EQ(mtl_session_get_info(s, nullptr, sizeof(info)), -EINVAL);
}

TEST_F(MtlSessionTest, SecondLegNeedsASecondPort) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  mt = ut_session_mt(1);
  c.leg[1].ip = "239.168.86.20";
  ExpectRefused(c, -EINVAL, "leg[1].ip is \"239.168.86.20\", but MTL has only one port");
}

/* Only after the create: a converter plugin could do it. */
TEST_F(MtlSessionTest, NoConversionBetweenTheFormats) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.video.frame_fmt = ST_FRAME_FMT_UYVY;
  CreateGood(c);
  EXPECT_EQ(mtl_session_free(s), 0);
  s = nullptr;
  ut_pipe_fail_create("get converter fail");
  EXPECT_EQ(Create(c), -ENOTSUP);
  EXPECT_STREQ(
      mtl_last_error(),
      "video.frame_fmt is UYVY: with video.wire_fmt ST20_FMT_YUV_422_10BIT a sender "
      "has YUV422PLANAR10LE, V210, Y210, YUV422RFC4175PG2BE10, "
      "YUV422PLANAR16LE");
  c.dir = MTL_SESSION_RX;
  EXPECT_EQ(Create(c), -EIO) << "a receiver has it";
}

/* What the header says of frame_fmt. */
TEST_F(MtlSessionTest, FormatsThatTheHeaderNames) {
  auto fits = [&](mtl_session_dir dir, st_frame_fmt fmt, st20_fmt wire) {
    mtl_session_config c = VideoConfig(dir);
    c.video.width = 1920;
    c.video.frame_fmt = fmt;
    c.video.wire_fmt = wire;
    ut_pipe_fail_create("no"); /* then create looks at the formats */
    const int ret = Create(c);
    EXPECT_TRUE(ret == -EIO || ret == -ENOTSUP) << mtl_last_error();
    return ret == -EIO;
  };
  const st20_fmt none = static_cast<st20_fmt>(0);
  for (auto fmt : {ST_FRAME_FMT_YUV422PLANAR10LE, ST_FRAME_FMT_YUV422PLANAR16LE,
                   ST_FRAME_FMT_V210, ST_FRAME_FMT_Y210}) {
    EXPECT_TRUE(fits(MTL_SESSION_TX, fmt, none)) << st_frame_fmt_name(fmt);
    EXPECT_TRUE(fits(MTL_SESSION_RX, fmt, none)) << st_frame_fmt_name(fmt);
  }
  for (auto fmt :
       {ST_FRAME_FMT_UYVY, ST_FRAME_FMT_YUV422PLANAR8, ST_FRAME_FMT_YUV420PLANAR8}) {
    EXPECT_FALSE(fits(MTL_SESSION_TX, fmt, none)) << st_frame_fmt_name(fmt);
    EXPECT_TRUE(fits(MTL_SESSION_RX, fmt, none)) << st_frame_fmt_name(fmt);
  }
  EXPECT_TRUE(fits(MTL_SESSION_TX, ST_FRAME_FMT_UYVY, ST20_FMT_YUV_422_8BIT));
}

TEST_F(MtlSessionTest, V210OnTheNetworkHasGpm) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.video.width = 1920;
  c.video.frame_fmt = ST_FRAME_FMT_V210;
  c.video.wire_fmt = ST20_FMT_V210;
  for (auto packing : {ST20_PACKING_BPM, ST20_PACKING_GPM, ST20_PACKING_GPM_SL}) {
    c.video.packing = packing;
    CreateGood(c);
    EXPECT_EQ(ut_pipe_st20p_tx_ops()->transport_packing,
              packing == ST20_PACKING_BPM ? ST20_PACKING_GPM : packing);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

/* A newer program works, unless it uses what this MTL does not know. */
TEST_F(MtlSessionTest, ProgramOfAnotherVersion) {
  struct {
    mtl_session_config c;
    uint64_t later;
  } config = {VideoConfig(MTL_SESSION_TX), 0};
  config.c.size = sizeof(config);
  ASSERT_EQ(mtl_session_create(mt, &config.c, &s), 0) << mtl_last_error();
  EXPECT_EQ(mtl_session_free(s), 0);
  config.later = 1;
  EXPECT_EQ(mtl_session_create(mt, &config.c, &s), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("built for a newer MTL"));
  config.c.size = 5000;
  EXPECT_EQ(mtl_session_create(mt, &config.c, &s), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("start with mtl_session_config_of()"));

  CreateGood(VideoConfig(MTL_SESSION_TX));
  struct {
    mtl_session_info i;
    uint64_t later;
  } info;
  struct {
    mtl_session_status t;
    uint64_t later;
  } status = {};
  info.later = status.later = 5;
  EXPECT_EQ(mtl_session_get_info(s, &info.i, sizeof(info)), 0);
  EXPECT_EQ(info.i.frame_count, 3u);
  EXPECT_EQ(info.later, 0u);
  EXPECT_EQ(mtl_session_check(s, &status.t, sizeof(status)), 0);
  EXPECT_EQ(status.later, 0u);
  EXPECT_EQ(mtl_session_get_info(s, &info.i, sizeof(info.i) - 8), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("sizeof(struct mtl_session_info)"));
  EXPECT_EQ(mtl_session_get_info(s, &info.i, 5000), -EINVAL);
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
  EXPECT_EQ(o->flags,
            (uint32_t)(ST20P_TX_FLAG_USER_PACING | ST20P_TX_FLAG_USER_TIMESTAMP));

  mtl_session_info info;
  ASSERT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
  EXPECT_EQ(info.frame_count, 3u);
  EXPECT_STREQ(info.leg[0].ip, "192.168.85.60");
  EXPECT_STREQ(info.leg[0].port, "0000:af:01.0");
  EXPECT_STREQ(info.leg[1].ip, "");
  EXPECT_EQ(info.rate.num, 50u);
  EXPECT_EQ(info.rate.den, 1u);
  EXPECT_EQ(info.index_step, 1u);
  EXPECT_EQ(info.delay_ns, 0u);
  EXPECT_EQ(info.buffer_size, 1920u * 1080 * 4);
}

TEST_F(MtlSessionTest, VideoTxAllSet) {
  const uint8_t ip1[] = {239, 168, 86, 20};
  mtl_session_config c = WireConfig(MTL_SESSION_TX);
  c.leg[0].port = "0000:af:01.1";
  c.leg[1].port = "0000:af:01.0";
  c.leg[1].ip = "239.168.86.20";
  c.leg[0].udp_port = 5000;
  c.leg[1].udp_port = 5002;
  c.payload_type = 112;
  c.video.interlaced = true;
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
  EXPECT_TRUE(o->interlaced);
  EXPECT_EQ(o->transport_pacing, ST21_PACING_WIDE);
  EXPECT_EQ(o->transport_packing, ST20_PACKING_GPM);
  EXPECT_EQ(o->framebuff_cnt, 8);

  mtl_session_info info;
  ASSERT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
  EXPECT_STREQ(info.leg[0].ip, "192.168.85.61");
  EXPECT_STREQ(info.leg[1].ip, "192.168.85.60");
  EXPECT_STREQ(info.leg[1].port, "0000:af:01.0");
  EXPECT_EQ(info.buffer_size, 4800u * 540); /* a field */
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->buffer_size, info.buffer_size);
  EXPECT_EQ(f->data_size, info.buffer_size);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_frame_release(f), 0);
  ut_pipe_done(1);
}

TEST_F(MtlSessionTest, VideoRx) {
  const uint8_t ip[] = {239, 168, 85, 20}, from[] = {192, 168, 85, 9};
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  c.leg[0].source_ip = "192.168.85.9";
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
  EXPECT_EQ(o->width, 1920u);
  EXPECT_EQ(o->height, 1080u);
  EXPECT_EQ(o->fps, ST_FPS_P50);
  EXPECT_TRUE(o->interlaced);
  EXPECT_EQ(o->output_fmt, ST_FRAME_FMT_YUV422PLANAR10LE);
  EXPECT_EQ(o->transport_fmt, ST20_FMT_YUV_422_10BIT);
  EXPECT_EQ(o->framebuff_cnt, 3);
  EXPECT_EQ(o->flags, (uint32_t)(ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME |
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
            (uint32_t)(ST22P_TX_FLAG_USER_PACING | ST22P_TX_FLAG_USER_TIMESTAMP |
                       ST22P_TX_FLAG_DISABLE_BOXES | ST22P_TX_FLAG_ENABLE_RTCP));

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
  EXPECT_EQ(o->flags, (uint32_t)(ST22P_RX_FLAG_DISABLE_BOXES |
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
  EXPECT_THAT(o->name, ::testing::MatchesRegex("audio tx [0-9]+"));
  EXPECT_EQ(o->port.num_port, 1);
  EXPECT_EQ(o->port.udp_port[0], 20000);
  EXPECT_EQ(o->port.payload_type, 111);
  EXPECT_EQ(o->fmt, ST30_FMT_PCM24);
  EXPECT_EQ(o->channel, 2);
  EXPECT_EQ(o->sampling, ST30_SAMPLING_48K);
  EXPECT_EQ(o->ptime, ST30_PTIME_1MS);
  EXPECT_EQ(o->framebuff_size, 480u * 2 * 3); /* 10 ms */
  EXPECT_EQ(o->framebuff_cnt, 3);
  EXPECT_EQ(o->flags, (uint32_t)(ST30P_TX_FLAG_USER_PACING | ST30P_TX_FLAG_NOTIFY_EVENT));

  mtl_session_info info;
  ASSERT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
  EXPECT_EQ(info.rate.num, 48000u);
  EXPECT_EQ(info.index_step, 480u);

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
  c.audio.fmt = MTL_AUDIO_AM824;
  c.audio.channels = 8;
  c.audio.sample_rate = 96000;
  c.audio.packet_samples = 12;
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
  EXPECT_EQ(o->flags, (uint32_t)(ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME));

  mtl_frame* f = nullptr;
  st30_frame* below = static_cast<st30_frame*>(ut_pipe_frame(0));
  below->status = ST_FRAME_STATUS_CORRUPTED;
  below->rtp_timestamp = 77;
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->cause, MTL_CAUSE_PACKET_LOSS);
  EXPECT_EQ(mtl_frame_release(f), 0);

  c.audio.channels = 2;
  EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("audio.channels"));
}

/* Each packet time with each sampling rate that has it: about 10 ms, in whole packets. */
TEST_F(MtlSessionTest, AudioFrameOfAboutTenMs) {
  struct {
    uint32_t rate, packet;
    st30_sampling sampling;
    st30_ptime ptime;
  } const cases[] = {{0, 0, ST30_SAMPLING_48K, ST30_PTIME_1MS},
                     {48000, 48, ST30_SAMPLING_48K, ST30_PTIME_1MS},
                     {48000, 6, ST30_SAMPLING_48K, ST30_PTIME_125US},
                     {48000, 12, ST30_SAMPLING_48K, ST30_PTIME_250US},
                     {48000, 16, ST30_SAMPLING_48K, ST30_PTIME_333US},
                     {48000, 4, ST30_SAMPLING_48K, ST31_PTIME_80US},
                     {48000, 192, ST30_SAMPLING_48K, ST30_PTIME_4MS},
                     {96000, 0, ST30_SAMPLING_96K, ST30_PTIME_1MS},
                     {96000, 96, ST30_SAMPLING_96K, ST30_PTIME_1MS},
                     {96000, 12, ST30_SAMPLING_96K, ST30_PTIME_125US},
                     {96000, 24, ST30_SAMPLING_96K, ST30_PTIME_250US},
                     {96000, 32, ST30_SAMPLING_96K, ST30_PTIME_333US},
                     {96000, 8, ST30_SAMPLING_96K, ST31_PTIME_80US},
                     {96000, 384, ST30_SAMPLING_96K, ST30_PTIME_4MS},
                     {44100, 0, ST31_SAMPLING_44K, ST31_PTIME_1_09MS},
                     {44100, 6, ST31_SAMPLING_44K, ST31_PTIME_0_14MS},
                     {44100, 4, ST31_SAMPLING_44K, ST31_PTIME_0_09MS}};
  for (const auto& k : cases) {
    SCOPED_TRACE(std::to_string(k.rate) + " " + std::to_string(k.packet));
    mtl_session_config c = AudioConfig(MTL_SESSION_TX);
    c.audio.sample_rate = k.rate;
    c.audio.packet_samples = k.packet;
    c.audio.channels = 1;
    CreateGood(c);
    const st30p_tx_ops* o = ut_pipe_st30p_tx_ops();
    EXPECT_EQ(o->sampling, k.sampling);
    EXPECT_EQ(o->ptime, k.ptime);
    uint32_t samples = o->framebuff_size / 3;
    uint32_t of_10_ms = st30_get_sample_rate(k.sampling) / 100;
    EXPECT_EQ(samples % st30_get_sample_num(k.ptime, k.sampling), 0u);
    EXPECT_LE(samples, of_10_ms);
    EXPECT_GE(samples, of_10_ms * 8 / 10);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

TEST_F(MtlSessionTest, EachFormatOfAudio) {
  const std::pair<mtl_audio_fmt, st30_fmt> cases[] = {{MTL_AUDIO_PCM24, ST30_FMT_PCM24},
                                                      {MTL_AUDIO_PCM16, ST30_FMT_PCM16},
                                                      {MTL_AUDIO_AM824, ST31_FMT_AM824},
                                                      {MTL_AUDIO_PCM8, ST30_FMT_PCM8}};
  for (const auto& k : cases) {
    mtl_session_config c = AudioConfig(MTL_SESSION_TX);
    c.audio.fmt = k.first;
    CreateGood(c);
    EXPECT_EQ(ut_pipe_st30p_tx_ops()->fmt, k.second);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

/* As num and den, and also with a common factor. */
TEST_F(MtlSessionTest, EachFrameRate) {
  const std::pair<mtl_rate, st_fps> cases[] = {{{24, 1}, ST_FPS_P24},
                                               {{25, 1}, ST_FPS_P25},
                                               {{30, 1}, ST_FPS_P30},
                                               {{50, 1}, ST_FPS_P50},
                                               {{60, 1}, ST_FPS_P60},
                                               {{100, 1}, ST_FPS_P100},
                                               {{120, 1}, ST_FPS_P120},
                                               {{24000, 1001}, ST_FPS_P23_98},
                                               {{30000, 1001}, ST_FPS_P29_97},
                                               {{60000, 1001}, ST_FPS_P59_94},
                                               {{120000, 1001}, ST_FPS_P119_88},
                                               {{50000, 1000}, ST_FPS_P50}};
  for (const auto& k : cases) {
    mtl_session_config c = VideoConfig(MTL_SESSION_TX);
    c.video.fps = k.first;
    CreateGood(c);
    EXPECT_EQ(ut_pipe_st20p_tx_ops()->fps, k.second) << k.first.num;
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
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
  EXPECT_EQ(o->flags,
            (uint32_t)(ST40P_TX_FLAG_USER_PACING | ST40P_TX_FLAG_USER_TIMESTAMP |
                       ST40P_TX_FLAG_NOTIFY_EVENT));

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
    EXPECT_EQ(o->flags, 0u);

    /* a damaged one, a good one, and one without its last packet */
    for (int i = 0; i < 3; i++) {
      st40_frame_info* below = static_cast<st40_frame_info*>(ut_pipe_frame(i));
      below->status = i == 0 ? ST_FRAME_STATUS_CORRUPTED : ST_FRAME_STATUS_COMPLETE;
      below->seq_discont = i == 0;
      below->rtp_marker = i != 2;
      below->rtp_timestamp = i;
      below->meta_num = 1;
      below->udw_buffer_fill = 7;
      below->second_field = true;
    }
    ut_pipe_done(3);
    const mtl_cause cause[] = {MTL_CAUSE_PACKET_LOSS, MTL_CAUSE_NONE,
                               MTL_CAUSE_PACKET_LOSS};
    for (int i = incomplete ? 0 : 1; i < 3; i++) {
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
      EXPECT_EQ(f->cause, cause[i]);
      EXPECT_EQ(f->anc_meta_num, 1u);
      EXPECT_EQ(f->data_size, 7u);
      EXPECT_EQ(f->buffer_size, 1000u);
      EXPECT_TRUE(f->second_field);
      EXPECT_EQ(mtl_frame_release(f), 0);
    }
    EXPECT_EQ(ut_pipe_calls()->put, 3); /* the damaged one is not lost */
    EXPECT_EQ(mtl_session_free(s), 0);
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
  EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(20)), -ETIMEDOUT);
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
  EXPECT_EQ(mtl_session_free(s), 0);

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
  EXPECT_EQ(mtl_session_free(s), 0);
  ut_session_set_dma(1, 0);
  CreateGood(VideoConfig(MTL_SESSION_RX));
  EXPECT_TRUE(ut_pipe_st20p_rx_ops()->flags & ST20P_RX_FLAG_DMA_OFFLOAD);
  EXPECT_EQ(mtl_session_free(s), 0);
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
  EXPECT_EQ(mtl_session_free(s), 0);
  c.dir = MTL_SESSION_RX;
  CreateGood(c);
  EXPECT_TRUE(ut_pipe_st20p_rx_ops()->flags & ST20P_RX_FLAG_ENABLE_RTCP);
}

TEST_F(MtlSessionTest, RxLegsCanShareAGroup) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  c.leg[1].ip = "239.168.85.20";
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
  c.leg[0].ip = "239.10.11.12";
  c.leg[1].ip = "239.20.21.22";
  c.leg[0].port = "0000:af:01.1";
  c.leg[1].port = "0000:af:01.0";
  if (dir == MTL_SESSION_RX) {
    c.leg[0].source_ip = "192.168.1.2";
    c.leg[1].source_ip = "192.168.3.4";
  }
  c.leg[0].udp_port = 5001;
  c.leg[1].udp_port = 5002;
  c.payload_type = 113;
  c.frame_count = 5;
  if (media == MTL_SESSION_VIDEO) {
    c.video.frame_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE12;
    c.video.wire_fmt = ST20_FMT_YUV_422_12BIT;
    if (dir == MTL_SESSION_TX) {
      c.video.pacing = ST21_PACING_WIDE;
      c.video.packing = ST20_PACKING_GPM_SL;
    }
  } else if (media == MTL_SESSION_COMPRESSED) {
    c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR8;
    c.codec = {ST22_CODEC_H264_CBR, ST22_QUALITY_MODE_SPEED, 54321, 7, true, {}};
    if (dir == MTL_SESSION_TX) c.codec.quality = ST22_QUALITY_MODE_QUALITY;
  } else if (media == MTL_SESSION_AUDIO) {
    c.audio = {MTL_AUDIO_AM824, 3, 96000, 24, 72, {}};
  } else {
    c.anc = {{60000, 1001}, true, 3333, {}};
  }
  if (dir == MTL_SESSION_RX) c.flags = MTL_SESSION_FLAG_INCOMPLETE;
  if (media == MTL_SESSION_VIDEO || media == MTL_SESSION_COMPRESSED) {
    c.flags |= MTL_SESSION_FLAG_RETRANSMIT;
    c.video.width = 1280;
    c.video.height = 722;
    c.video.fps = mtl_rate{60000, 1001};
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
  EXPECT_EQ(o.fps, ST_FPS_P59_94);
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
  EXPECT_EQ(tx.transport_pacing, ST21_PACING_WIDE);
  EXPECT_EQ(tx.transport_packing, ST20_PACKING_GPM_SL);
  EXPECT_EQ(tx.rtcp.buffer_size, 1024);
  EXPECT_EQ(tx.flags,
            (uint32_t)(ST20P_TX_FLAG_USER_PACING | ST20P_TX_FLAG_USER_TIMESTAMP |
                       ST20P_TX_FLAG_ENABLE_RTCP));
  EXPECT_EQ(mtl_session_free(s), 0);

  CreateGood(Unusual(MTL_SESSION_VIDEO, MTL_SESSION_RX));
  const st20p_rx_ops& rx = *ut_pipe_st20p_rx_ops();
  ExpectRx(rx);
  ExpectPicture(rx);
  EXPECT_EQ(rx.output_fmt, ST_FRAME_FMT_YUV422RFC4175PG2BE12);
  EXPECT_EQ(rx.transport_fmt, ST20_FMT_YUV_422_12BIT);
  EXPECT_EQ(rx.flags, (uint32_t)(ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME |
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
            (uint32_t)(ST22P_TX_FLAG_USER_PACING | ST22P_TX_FLAG_USER_TIMESTAMP |
                       ST22P_TX_FLAG_DISABLE_BOXES | ST22P_TX_FLAG_ENABLE_RTCP));
  EXPECT_EQ(mtl_session_free(s), 0);

  CreateGood(Unusual(MTL_SESSION_COMPRESSED, MTL_SESSION_RX));
  const st22p_rx_ops& rx = *ut_pipe_st22p_rx_ops();
  ExpectRx(rx);
  ExpectPicture(rx);
  ExpectCodec(rx);
  EXPECT_EQ(rx.output_fmt, ST_FRAME_FMT_YUV422PLANAR8);
  EXPECT_EQ(rx.max_codestream_size, 54321u);
  EXPECT_EQ(rx.flags, (uint32_t)(ST22P_RX_FLAG_DISABLE_BOXES |
                                 ST22P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME |
                                 ST22P_RX_FLAG_ENABLE_RTCP));
}

TEST_F(MtlSessionTest, EachFieldOfAudio) {
  CreateGood(Unusual(MTL_SESSION_AUDIO, MTL_SESSION_TX));
  const st30p_tx_ops& tx = *ut_pipe_st30p_tx_ops();
  ExpectTx(tx);
  ExpectAudio(tx);
  EXPECT_EQ(tx.flags, (uint32_t)(ST30P_TX_FLAG_USER_PACING | ST30P_TX_FLAG_NOTIFY_EVENT));
  EXPECT_EQ(mtl_session_free(s), 0);

  CreateGood(Unusual(MTL_SESSION_AUDIO, MTL_SESSION_RX));
  const st30p_rx_ops& rx = *ut_pipe_st30p_rx_ops();
  ExpectRx(rx);
  ExpectAudio(rx);
  EXPECT_EQ(rx.flags, (uint32_t)(ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME));
}

TEST_F(MtlSessionTest, EachFieldOfAnc) {
  CreateGood(Unusual(MTL_SESSION_ANC, MTL_SESSION_TX));
  const st40p_tx_ops& tx = *ut_pipe_st40p_tx_ops();
  ExpectTx(tx);
  EXPECT_EQ(tx.fps, ST_FPS_P59_94);
  EXPECT_TRUE(tx.interlaced);
  EXPECT_EQ(tx.max_udw_buff_size, 3333u);
  EXPECT_EQ(tx.flags,
            (uint32_t)(ST40P_TX_FLAG_USER_PACING | ST40P_TX_FLAG_USER_TIMESTAMP |
                       ST40P_TX_FLAG_NOTIFY_EVENT));
  EXPECT_EQ(mtl_session_free(s), 0);

  CreateGood(Unusual(MTL_SESSION_ANC, MTL_SESSION_RX));
  const st40p_rx_ops& rx = *ut_pipe_st40p_rx_ops();
  ExpectRx(rx);
  EXPECT_TRUE(rx.interlaced);
  EXPECT_EQ(rx.max_udw_buff_size, 3333u);
  EXPECT_EQ(rx.flags, 0u);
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
      c.leg[0].ip = "239.1.1.1";
      c.leg[1].ip = "239.2.2.2";
      c.leg[0].udp_port = 6001;
      c.leg[1].udp_port = 6002;
      if (dir == MTL_SESSION_RX) {
        c.leg[0].source_ip = "10.1.1.1";
        c.leg[1].source_ip = "10.2.2.2";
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
      EXPECT_EQ(mtl_session_free(s), 0);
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
  c.leg[1].source_ip = "10.2.2.2";
  EXPECT_EQ(mtl_session_update(s, &c), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 2);
  c.leg[1].ip = "239.2.2.2";
  EXPECT_EQ(mtl_session_update(s, &c), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 3);
}

TEST_F(MtlSessionTest, UpdateMovesTheSender) {
  const uint8_t ip[] = {239, 1, 1, 1};
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);

  EXPECT_EQ(mtl_session_update(s, &c), 0) << mtl_last_error();
  EXPECT_EQ(ut_pipe_calls()->update, 0); /* the same */
  c.leg[0].ip = "239.1.1.1";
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
  c.leg[0].ip = "239.1.1.1";
  c.leg[0].source_ip = "192.168.85.9";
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
      {MTL_SESSION_ANC, SET(delay_ns, 1000)},
      {MTL_SESSION_AUDIO, SET(payload_type, 100)},
      {MTL_SESSION_AUDIO, SET(arp_timeout_ns, MTL_MS(1))},
      {MTL_SESSION_AUDIO, SET(frame_count, 4)},
      {MTL_SESSION_VIDEO, SET(video.width, 640)},
      {MTL_SESSION_VIDEO, SET(video.height, 720)},
      {MTL_SESSION_VIDEO, "video.fps", [](auto& c) { c.video.fps = {50, 1}; }},
      {MTL_SESSION_VIDEO, SET(video.interlaced, false)},
      {MTL_SESSION_COMPRESSED, "video.frame_fmt",
       [](auto& c) { c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE; }},
      {MTL_SESSION_VIDEO, SET(video.pacing, ST21_PACING_NARROW)},
      {MTL_SESSION_VIDEO, SET(video.packing, ST20_PACKING_BPM)},
      {MTL_SESSION_COMPRESSED, SET(codec.codec, ST22_CODEC_JPEGXS)},
      {MTL_SESSION_COMPRESSED, SET(codec.codestream_size, 54322)},
      {MTL_SESSION_COMPRESSED, SET(codec.quality, ST22_QUALITY_MODE_SPEED)},
      {MTL_SESSION_COMPRESSED, SET(codec.threads, 8)},
      {MTL_SESSION_COMPRESSED, SET(codec.no_boxes, false)},
      {MTL_SESSION_AUDIO, SET(audio.fmt, MTL_AUDIO_PCM16)},
      {MTL_SESSION_AUDIO, SET(audio.channels, 4)},
      {MTL_SESSION_AUDIO, "audio.sample_rate",
       [](auto& c) {
         c.audio.sample_rate = 48000;
         c.audio.packet_samples = 12;
       }},
      {MTL_SESSION_AUDIO, SET(audio.packet_samples, 12)},
      {MTL_SESSION_AUDIO, SET(audio.frame_samples, 48)},
      {MTL_SESSION_ANC, "anc.fps", [](auto& c) { c.anc.fps = {60, 1}; }},
      {MTL_SESSION_ANC, SET(anc.interlaced, false)},
      {MTL_SESSION_ANC, SET(anc.max_size, 3334)},
  };
#undef SET
  for (const Change& change : changes) {
    SCOPED_TRACE(change.field);
    mtl_session_config c = Unusual(change.media, MTL_SESSION_TX);
    CreateGood(c);
    change.change(c);
    c.leg[0].ip = "239.1.1.1";
    EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
    EXPECT_THAT(mtl_last_error(),
                HasSubstr(std::string("cannot change ") + change.field + ":"));
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
  EXPECT_EQ(ut_pipe_calls()->update, 0);

  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);
  c.video.wire_fmt = ST20_FMT_YUV_422_8BIT;
  EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("cannot change video.wire_fmt:"));
  c.leg[0].ip = "nowhere";
  EXPECT_EQ(mtl_session_update(s, &c), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("leg[0].ip"));
  EXPECT_EQ(ut_pipe_calls()->update, 0);
}

/* With two legs the first can have moved already. */
TEST_F(MtlSessionTest, FailedUpdateGoesBackToTheOldAddresses) {
  const uint8_t old_ip[] = {239, 168, 85, 20};
  const mtl_session_config before = VideoConfig(MTL_SESSION_TX);
  mtl_session_config c = before;
  mtl_frame* f = nullptr;
  CreateGood(before);
  c.leg[0].ip = "239.1.1.1";
  ut_pipe_fail_update(-EIO, 1);
  EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
  EXPECT_THAT(mtl_last_error(), HasSubstr("goes on with the old"));
  EXPECT_EQ(ut_pipe_calls()->update, 2);
  EXPECT_THAT(ut_pipe_dest()->dip_addr[0], ElementsAreArray(old_ip));
  EXPECT_EQ(mtl_session_update(s, &before), 0);
  EXPECT_EQ(ut_pipe_calls()->update, 2); /* it has them */
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);

  /* nobody knows what it has now: no frame may go to a wrong place */
  ut_pipe_fail_update(-EIO, 2);
  EXPECT_EQ(mtl_session_update(s, &c), -EIO);
  EXPECT_THAT(mtl_last_error(), HasSubstr("could not go back: free the session"));
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -EIO);
  EXPECT_EQ(mtl_session_update(s, &before), -EIO);
}

TEST_F(MtlSessionTest, InfoDuringAnUpdate) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.leg[1].ip = "239.168.86.20";
  CreateGood(c);
  std::atomic<bool> stop{false};
  std::thread reader([&] {
    mtl_session_info info;
    while (!stop) {
      EXPECT_EQ(mtl_session_get_info(s, &info, sizeof(info)), 0);
      EXPECT_STREQ(info.leg[1].ip, "192.168.85.61");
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
  c.leg[0].ip = "192.168.85.99";
  ut_pipe_fail_update(-EIO, 1);
  EXPECT_EQ(mtl_session_update(s, &c), -ENOTSUP);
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
  EXPECT_THAT(f->lines, ElementsAre(1080, 540, 540, 0));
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
  EXPECT_EQ(f->lines[0], 1080u);
  EXPECT_EQ(f->lines[1], 0u);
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

TEST_F(MtlSessionTest, OpaqueStaysWithTheMemory) {
  mtl_frame* f[3];
  int tag[3];
  CreateGood(VideoConfig(MTL_SESSION_TX));
  for (int i = 0; i < 3; i++) {
    ASSERT_EQ(mtl_frame_acquire(s, &f[i], 0), 0);
    EXPECT_EQ(f[i]->opaque, nullptr);
    f[i]->opaque = &tag[i];
  }
  mtl_frame* none;
  void* memory = f[2]->addr[0];
  EXPECT_EQ(mtl_frame_acquire(s, &none, 0), -ETIMEDOUT);
  EXPECT_EQ(none, nullptr);
  /* only the last one is back: it has its own opaque and not that of the first */
  EXPECT_EQ(mtl_frame_release(f[2]), 0);
  ASSERT_EQ(mtl_frame_acquire(s, &f[2], 0), 0);
  EXPECT_EQ(f[2]->addr[0], memory);
  EXPECT_EQ(f[2]->opaque, &tag[2]);
  for (int i = 0; i < 3; i++) EXPECT_EQ(mtl_frame_release(f[i]), 0);
}

/* The pipeline puts the memory of its session into any of its frames. */
TEST_F(MtlSessionTest, OpaqueOfAReceiverStaysWithTheMemory) {
  for (auto media :
       {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED, MTL_SESSION_AUDIO, MTL_SESSION_ANC}) {
    SCOPED_TRACE(media);
    mtl_session_config c = Unusual(media, MTL_SESSION_RX);
    c.flags = MTL_SESSION_FLAG_INCOMPLETE;
    CreateGood(c);
    std::map<void*, void*> tags;
    int tag[3];
    const uint32_t slots = ut_pipe_count();
    ASSERT_GE(slots, 2u);
    for (uint32_t i = 0; i < 200; i++) {
      mtl_frame* f = nullptr;
      if (i % 3 == 1) ut_pipe_swap_memory(0, 1);
      ut_pipe_done(1);
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0) << mtl_last_error();
      if (!tags.count(f->addr[0])) {
        EXPECT_EQ(f->opaque, nullptr);
        ASSERT_LT(tags.size(), 3u);
        f->opaque = tags[f->addr[0]] = &tag[tags.size()];
      }
      EXPECT_EQ(f->opaque, tags[f->addr[0]]) << i;
      EXPECT_EQ(mtl_frame_release(f), 0);
    }
    EXPECT_GE(tags.size(), 2u);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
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
  below->second_field = true;
  below->tp[1] = &tp;
  ut_pipe_arrival arrival = {5, 7, false};
  ut_pipe_set_arrival(0, &arrival);
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->cause, MTL_CAUSE_PACKET_LOSS);
  EXPECT_EQ(f->data_size, 1000u);
  EXPECT_EQ(f->pkts_missing, 7u);
  EXPECT_EQ(f->missing_before, 5u);
  EXPECT_FALSE(f->new_start);
  EXPECT_TRUE(f->second_field);
  EXPECT_EQ(f->timing[0], nullptr);
  EXPECT_EQ(f->timing[1], &tp);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("receiver"));
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(ut_pipe_calls()->put, 1);

  below->status = ST_FRAME_STATUS_RECONSTRUCTED;
  arrival = {0, 0, true};
  ut_pipe_set_arrival(0, &arrival);
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
  EXPECT_TRUE(f->new_start);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

/* Both mistakes leave the frame and the session as they were. */
TEST_F(MtlSessionTest, SubmitAndReleaseTwice) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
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
  EXPECT_EQ(mtl_frame_submit(other, f, 0), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("not of this session"));
  EXPECT_EQ(mtl_session_free(other), 0);
  EXPECT_EQ(mtl_frame_submit(other, f, 0), -EINVAL);
  EXPECT_EQ(mtl_frame_release(f), -EIO); /* the stub has only one pipeline */
}

/* ---- the media time of a receiver ---- */

const mtl_rate kRates[] = {{24000, 1001}, {24, 1},        {25, 1},       {30000, 1001},
                           {30, 1},       {50, 1},        {60000, 1001}, {60, 1},
                           {100, 1},      {120000, 1001}, {120, 1}};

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
      EXPECT_EQ(mtl_session_free(s), 0);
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
    uint64_t now = 1798502437 * MTL_NS_PER_S;
    uint64_t round =
        (static_cast<unsigned __int128>(now) * clock / MTL_NS_PER_S >> 32) + 1;
    auto at = static_cast<uint64_t>((static_cast<unsigned __int128>(round) << 32) *
                                    MTL_NS_PER_S / clock);
    return {now, at - MTL_NS_PER_S, at - 1000, at + 1000, at + MTL_NS_PER_S};
  }
  const int64_t kHour = 3600 * static_cast<int64_t>(MTL_NS_PER_S);
  mtl_session_media media = MTL_SESSION_VIDEO;
};

TEST_F(MtlSessionRxTimeTest, EachFrameHasItsExactTime) {
  for (mtl_session_media m : {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED}) {
    for (mtl_rate rate : kRates) {
      const uint32_t num = rate.num, den = rate.den;
      SCOPED_TRACE("media " + std::to_string(m) + " fps " + std::to_string(num));
      Open(m, [&](mtl_session_config& c) {
        c.video.fps = rate;
        c.video.interlaced = false;
      });
      for (uint64_t time : Times(90000)) {
        uint64_t k0 = mtl_index_at(rate, time);
        for (uint64_t k = k0; k < k0 + 8; k++) {
          auto ticks = static_cast<unsigned __int128>(k) * den * 90000;
          uint64_t start = mtl_media_time(rate, k);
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
          ASSERT_EQ(f.media_time, mtl_media_time({90000, 1}, off));
        }
      }
    }
  }
}

/* As it came, not near media_time: a program follows the clock of the sender with it. */
TEST_F(MtlSessionRxTimeTest, EachMediaHasTheTimeOfItsArrival) {
  for (auto media :
       {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED, MTL_SESSION_AUDIO, MTL_SESSION_ANC}) {
    SCOPED_TRACE(media);
    Open(media, [](mtl_session_config&) {});
    for (uint64_t time : Times(90000)) {
      EXPECT_EQ(Receive(0, time).arrival_time, time);
      EXPECT_EQ(Receive(12345, time + 7).arrival_time, time + 7);
    }
  }
}

TEST_F(MtlSessionRxTimeTest, AudioHasTheNumberOfItsFirstSample) {
  for (uint32_t rate : {48000u, 96000u}) {
    Open(MTL_SESSION_AUDIO, [&](mtl_session_config& c) {
      c.audio.sample_rate = rate;
      c.audio.packet_samples = 0;
      c.audio.frame_samples = 0;
    });
    for (uint64_t time : Times(rate)) {
      uint64_t n = static_cast<uint64_t>(static_cast<unsigned __int128>(time) * rate /
                                         MTL_NS_PER_S);
      for (int64_t late : {-5 * kHour, int64_t{0}, 5 * kHour}) {
        mtl_frame f = Receive(static_cast<uint32_t>(n), time + late);
        ASSERT_EQ(f.media_index, n);
        ASSERT_EQ(f.media_time, mtl_media_time({rate, 1}, n));
      }
    }
  }
}

/* Without the frame rate: it is not known in ANC. The time is rounded down to a tick, so
 * the first frame that is not before it is the one that the sender meant. */
TEST_F(MtlSessionRxTimeTest, AncHasTheTimeOfItsRtpTimestamp) {
  Open(MTL_SESSION_ANC, [](mtl_session_config& c) { c.anc.fps = {}; });
  for (mtl_rate rate : kRates) {
    const uint32_t num = rate.num, den = rate.den;
    for (uint64_t time : Times(90000)) {
      uint64_t k = mtl_index_at(rate, time);
      uint64_t tick =
          static_cast<uint64_t>(static_cast<unsigned __int128>(k) * den * 90000 / num);
      mtl_frame f = Receive(static_cast<uint32_t>(tick), time);
      ASSERT_EQ(f.media_index, 0u);
      ASSERT_EQ(f.media_time, mtl_media_time({90000, 1}, tick));
      ASSERT_EQ(mtl_index_at(rate, f.media_time), k);
    }
  }
}

TEST_F(MtlSessionRxTimeTest, AncWithAFrameRateHasItsNumber) {
  for (mtl_rate rate : kRates) {
    Open(MTL_SESSION_ANC, [&](mtl_session_config& c) {
      c.anc.fps = rate;
      c.anc.interlaced = false;
    });
    for (uint64_t time : Times(90000)) {
      uint64_t k = mtl_index_at(rate, time);
      uint64_t tick = static_cast<uint64_t>(static_cast<unsigned __int128>(k) * rate.den *
                                            90000 / rate.num);
      mtl_frame f = Receive(static_cast<uint32_t>(tick), time);
      ASSERT_EQ(f.media_index, k);
      ASSERT_EQ(f.media_time, mtl_media_time(rate, k));
    }
  }
}

/* What the pipeline needs for missing_before. */
TEST_F(MtlSessionRxTimeTest, ThePipelineGetsTheRate) {
  Open(MTL_SESSION_VIDEO, [](mtl_session_config&) {});
  ut_pipe_news_of n = ut_pipe_news();
  EXPECT_EQ(n.clock, 90000u);
  EXPECT_EQ(n.mul, 60000u);
  EXPECT_EQ(n.den, 1001u);
  EXPECT_EQ(n.samples, 0u);
  Open(MTL_SESSION_AUDIO, [](mtl_session_config&) {});
  n = ut_pipe_news();
  EXPECT_EQ(n.clock, 96000u);
  EXPECT_EQ(n.mul, 96000u);
  EXPECT_EQ(n.den, 1u);
  EXPECT_EQ(n.samples, 72u);
  Open(MTL_SESSION_ANC, [](mtl_session_config& c) { c.anc.fps = {}; });
  n = ut_pipe_news();
  EXPECT_EQ(n.clock, 90000u);
  EXPECT_EQ(n.mul, 0u);
}

/* ---- the media time of a sender ---- */

const mtl_session_media kAllMedia[] = {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED,
                                       MTL_SESSION_AUDIO, MTL_SESSION_ANC};

/* progressive, 25 fps */
mtl_session_config PlainTx(mtl_session_media media) {
  mtl_session_config c = Unusual(media, MTL_SESSION_TX);
  c.video.interlaced = c.anc.interlaced = false;
  if (media == MTL_SESSION_ANC) c.anc.fps = mtl_rate{25, 1};
  if (media == MTL_SESSION_VIDEO || media == MTL_SESSION_COMPRESSED)
    c.video.fps = mtl_rate{25, 1};
  return c;
}

/* MTL does not wait longer. The frame stays with the program, which can submit it later.
 */
TEST_F(MtlSessionTest, ATimeThatIsFarAheadIsRefused) {
  const uint64_t now = 1798502437 * MTL_NS_PER_S, frame = 40000000; /* 25 fps */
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
      uint64_t far = now + MTL_NS_PER_S - late;
      for (uint64_t time : {far, far + 3600 * MTL_NS_PER_S}) {
        EXPECT_EQ(mtl_frame_submit(s, f, time), any ? 0 : -ERANGE);
        if (any) break;
        EXPECT_THAT(mtl_last_error(), ::testing::HasSubstr("ms from now"));
      }
      if (!any) {
        ut_session_set_clock(now + 3 * frame);
        EXPECT_EQ(mtl_frame_submit(s, f, far), 0) << mtl_last_error();
      }
      EXPECT_EQ(mtl_frame_release(f), 0);
      ut_pipe_done(1);
      EXPECT_EQ(mtl_session_free(s), 0);
      s = nullptr;
    }
  }
}

/* 1 ms on both sides of the limit of 0.9 s. */
TEST_F(MtlSessionTest, TheLimitOfATimeThatIsAhead) {
  const uint64_t now = 1798502437 * MTL_NS_PER_S;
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
      if (interlaced) c.video.fps = c.anc.fps = {50, 1};
      if (media == MTL_SESSION_ANC)
        c.video = {};
      else
        c.anc = {};
      CreateGood(c);
      mtl_frame* f = nullptr;
      ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
      uint64_t start =
          now + 2 * MTL_NS_PER_S; /* a frame of 25 fps, with an even number */
      start -= start % 80000000;
      ut_session_set_clock(start - MTL_MS(901));
      EXPECT_EQ(mtl_frame_submit(s, f, start), -ERANGE);
      ut_session_set_clock(start - MTL_MS(899));
      EXPECT_EQ(mtl_frame_submit(s, f, start), 0) << mtl_last_error();
      EXPECT_EQ(mtl_frame_release(f), 0);
      ut_pipe_done(1);
      EXPECT_EQ(mtl_session_free(s), 0);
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
      EXPECT_EQ(mtl_session_free(s), 0);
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
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

TEST_F(MtlSessionTest, AFieldMustFitItsTime) {
  for (mtl_session_media media :
       {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED, MTL_SESSION_ANC}) {
    for (uint64_t delay : {uint64_t{0}, MTL_DELAY_ANY}) {
      mtl_session_config c = PlainTx(media);
      (media == MTL_SESSION_ANC ? c.anc.interlaced : c.video.interlaced) = true;
      (media == MTL_SESSION_ANC ? c.anc.fps : c.video.fps) = mtl_rate{50, 1};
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
      EXPECT_EQ(mtl_session_free(s), 0);
      s = nullptr;
    }
  }
}

/* ---- the status ---- */

/* All numbers that depend on each other. */
void ExpectSum(const mtl_session_status& t) {
  uint64_t bad = 0;
  for (uint64_t n : t.frames_by_cause) bad += n;
  EXPECT_EQ(bad, t.frames_bad);
  EXPECT_EQ(t.frames_ok + bad + t.frames_under_way, t.frames_total);
}

TEST_F(MtlSessionTest, StatusRefusesAWrongSize) {
  mtl_session_status t = {};
  CreateGood(VideoConfig(MTL_SESSION_TX));
  EXPECT_EQ(mtl_session_check(s, nullptr, sizeof(t)), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("status is NULL"));
  EXPECT_EQ(mtl_session_check(s, &t, sizeof(t) - 8), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("sizeof(struct mtl_session_status)"));
}

TEST_F(MtlSessionTest, StatusOfASender) {
  for (mtl_session_media media : kAllMedia) {
    SCOPED_TRACE(media);
    ut_pipe_reset();
    CreateGood(PlainTx(media));
    mtl_session_status t = {};
    auto expect = [&](uint64_t total, uint64_t ok, uint64_t late, uint64_t not_sent,
                      uint64_t under_way) {
      ASSERT_GE(mtl_session_check(s, &t, sizeof(t)), 0) << mtl_last_error();
      EXPECT_EQ(t.frames_total, total);
      EXPECT_EQ(t.frames_ok, ok);
      EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_LATE], late);
      EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_NOT_SENT], not_sent);
      EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_NONE], 0u);
      EXPECT_EQ(t.frames_under_way, under_way);
      ExpectSum(t);
    };
    expect(0, 0, 0, 0, 0);
    mtl_frame *a = nullptr, *b = nullptr;
    ASSERT_EQ(mtl_frame_acquire(s, &a, 0), 0);
    ASSERT_EQ(mtl_frame_acquire(s, &b, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, a, 0), 0);
    expect(0, 0, 0, 0, 0);
    ASSERT_EQ(mtl_frame_release(a), 0);
    ASSERT_EQ(mtl_frame_release(b), 0); /* never sent */
    expect(1, 0, 0, 0, 1);
    ut_pipe_result(0, MTL_CAUSE_NONE, 0);
    expect(1, 1, 0, 0, 0);
    ut_pipe_done(1);
    ASSERT_EQ(mtl_frame_acquire(s, &a, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, a, 1000000000), 0);
    ASSERT_EQ(mtl_frame_release(a), 0);
    ut_pipe_result(0, MTL_CAUSE_LATE, -1);
    expect(2, 1, 1, 0, 0);
    ut_pipe_done(1);
    ut_pipe_fail_put();
    ASSERT_EQ(mtl_frame_acquire(s, &a, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, a, 0), 0);
    EXPECT_EQ(mtl_frame_release(a), -EIO);
    expect(3, 1, 1, 1, 0);
    ut_pipe_done(1);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
    /* the memory of the session is used again */
    CreateGood(PlainTx(media));
    expect(0, 0, 0, 0, 0);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

TEST_F(MtlSessionTest, StatusOfAReceiver) {
  ut_pipe_numbers n = {};
  n.ready = 5;
  n.codec = 2;
  n.no_buffer = 100;
  n.incomplete = 20;
  n.unseen = 30;
  n.lost = 8;
  n.leg[0] = {false, 11, 12, 13, 14, {}};
  n.leg[1] = {false, 21, 22, 23, 24, {}};
  for (mtl_session_media media : kAllMedia) {
    for (bool incomplete : {false, true}) {
      SCOPED_TRACE(std::to_string(media) + " incomplete " + std::to_string(incomplete));
      ut_pipe_reset();
      mtl_session_config c = Unusual(media, MTL_SESSION_RX);
      c.flags = incomplete ? MTL_SESSION_FLAG_INCOMPLETE : 0;
      CreateGood(c);
      ut_pipe_set_numbers(&n);
      mtl_session_status t = {};
      ASSERT_GE(mtl_session_check(s, &t, sizeof(t)), 0);
      EXPECT_EQ(t.frames_under_way, 3u);
      ExpectSum(t);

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
      EXPECT_EQ(mtl_frame_release(f), 0);
      status(ST_FRAME_STATUS_CORRUPTED);
      if (media == MTL_SESSION_ANC)
        static_cast<st40_frame_info*>(below)->seq_discont = true;
      ut_pipe_done(1);
      /* the pipelines give one only with the flag, but that of ANC always */
      bool given = incomplete || media != MTL_SESSION_ANC;
      EXPECT_EQ(mtl_frame_acquire(s, &f, 0), given ? 0 : -ETIMEDOUT);
      EXPECT_EQ(mtl_frame_release(f), 0);
      EXPECT_EQ(ut_pipe_hidden() != 0, !given) << "missing before the next one";

      ASSERT_GE(mtl_session_check(s, &t, sizeof(t)), 0);
      EXPECT_EQ(t.frames_ok, 1u);
      EXPECT_EQ(t.frames_under_way, 1u);
      EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_NO_BUFFER], 100u);
      EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_CODEC], 2u);
      EXPECT_EQ(t.frames_by_cause[MTL_CAUSE_PACKET_LOSS], (incomplete ? 30u : 50u) + 1);
      EXPECT_EQ(t.frames_total, incomplete ? 135u : 155u);
      ExpectSum(t);
      EXPECT_EQ(t.pkts_lost, 8u);
      ASSERT_EQ(t.num_leg, 2u);
      for (int i = 0; i < 2; i++) {
        EXPECT_EQ(t.leg[i].pkts, n.leg[i].pkts);
        EXPECT_EQ(t.leg[i].bytes, n.leg[i].bytes);
        EXPECT_EQ(t.leg[i].pkts_missing, n.leg[i].pkts_missing);
        EXPECT_EQ(t.leg[i].pkts_refused, n.leg[i].pkts_refused);
        EXPECT_TRUE(t.leg[i].link_up);
      }
      EXPECT_EQ(mtl_session_free(s), 0);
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
        Case{ST_FRAME_STATUS_COMPLETE, false, false, MTL_CAUSE_PACKET_LOSS, true},
        Case{ST_FRAME_STATUS_CORRUPTED, true, true, MTL_CAUSE_PACKET_LOSS, false},
        Case{ST_FRAME_STATUS_CORRUPTED, true, false, MTL_CAUSE_PACKET_LOSS, false},
        Case{ST_FRAME_STATUS_CORRUPTED, false, true, MTL_CAUSE_BAD_DATA, false},
        Case{ST_FRAME_STATUS_CORRUPTED, false, false, MTL_CAUSE_BAD_DATA, false}}) {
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
      }
      EXPECT_EQ(mtl_frame_release(f), 0);
      mtl_session_status t = {};
      ASSERT_GE(mtl_session_check(s, &t, sizeof(t)), 0);
      EXPECT_EQ(t.frames_ok, k.cause ? 0u : 1u);
      EXPECT_EQ(t.frames_by_cause[k.cause], k.cause ? 1u : 0u);
      EXPECT_EQ(t.frames_under_way, 0u);
      ExpectSum(t);
      EXPECT_EQ(mtl_session_free(s), 0);
      s = nullptr;
    }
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
    ASSERT_EQ(Place(f), 0);
    ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
    ASSERT_EQ(mtl_frame_release(f), 0);
    ut_pipe_result(0, MTL_CAUSE_NONE, 0);
  };
  mtl_session_status t = {};
  ut_pipe_on_status(send, s);
  ASSERT_GE(mtl_session_check(s, &t, sizeof(t)), 0);
  EXPECT_LE(t.frames_under_way, 1u);
  ExpectSum(t);

  /* the frame is back before the release returns */
  static mtl_session_status during;
  during = {};
  ut_pipe_on_put(
      [](void* session) {
        ut_pipe_result(1, MTL_CAUSE_NONE, 0);
        EXPECT_GE(mtl_session_check(static_cast<mtl_session_handle>(session), &during,
                                    sizeof(during)),
                  0);
      },
      s);
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(Place(f), 1);
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(during.frames_total, 2u);
  EXPECT_EQ(during.frames_ok, 2u);
  EXPECT_EQ(during.frames_under_way, 0u);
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
  mtl_session_status t = {};
  ut_pipe_on_status(receive, s);
  ASSERT_GE(mtl_session_check(s, &t, sizeof(t)), 0);
  EXPECT_LE(t.frames_under_way, 1u);
  ExpectSum(t);
  ASSERT_GE(mtl_session_check(s, &t, sizeof(t)), 0);
  EXPECT_EQ(t.frames_ok, 1u);
  EXPECT_EQ(t.frames_under_way, 0u);
}

/* ---- is all well? ---- */

/* Never 0, which is no wake_fd: other tests close stdin, at any time. */
int EventFd(int flags) {
  int any = eventfd(0, flags);
  int fd = fcntl(any, F_DUPFD, 3);
  close(any);
  return fd;
}

class MtlSessionCheckTest : public MtlSessionTest {
 protected:
  /* The session is older than the second in which nothing is a problem. */
  void Open(const mtl_session_config& c) {
    CreateGood(c);
    status = {};
    n = {};
    Look(MTL_MS(100));
    for (int i = 0; i < 12; i++) Look(MTL_MS(100));
  }
  /* The admin thread looks after this time, and packets came, and a frame of them. */
  void Look(uint64_t ns, bool leg0 = true, bool leg1 = true) {
    n.ready += (leg0 || leg1) && makes_frames;
    n.arrived[0] += leg0;
    n.arrived[1] += leg1;
    ut_pipe_set_numbers(&n);
    ut_session_look_after(ns);
  }
  int Check() {
    return mtl_session_check(s, &status, sizeof(status));
  }
  void Expect(int bits, const char* text) {
    EXPECT_EQ(Check(), bits) << status.text;
    EXPECT_THAT(status.text, HasSubstr(text));
  }
  /* A frame whose time is so far from the clock. */
  void Receive(int64_t off) {
    mtl_frame* f = nullptr;
    auto time = static_cast<unsigned __int128>(1798502437 * MTL_NS_PER_S + off);
    static_cast<st_frame*>(ut_pipe_frame(0))->rtp_timestamp =
        static_cast<uint32_t>(time * 90000 / MTL_NS_PER_S);
    ut_pipe_done(1);
    ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
    ASSERT_EQ(mtl_frame_release(f), 0);
  }
  void SendLate(int place) {
    mtl_frame* f = nullptr;
    ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, f, 1000000000), 0);
    ASSERT_EQ(mtl_frame_release(f), 0);
    ut_pipe_result(place, MTL_CAUSE_LATE, -1);
    ut_pipe_done(1);
  }
  ut_pipe_numbers n = {};
  bool makes_frames = true;
  mtl_session_status status = {};
};

mtl_session_config TwoLegs(mtl_session_dir dir) {
  mtl_session_config c = WireConfig(dir);
  c.leg[1].ip = "239.168.86.20";
  return c;
}

TEST_F(MtlSessionCheckTest, AllIsWellAndTheRate) {
  Open(VideoConfig(MTL_SESSION_RX));
  Expect(0, " of 50 frames/s");
  n.ready += 49;
  for (int i = 0; i < 50; i++) Receive(0);
  n.leg[0].bytes = 250000000;
  Look(MTL_MS(1000));
  EXPECT_EQ(Check(), 0);
  EXPECT_THAT(status.text,
              ::testing::MatchesRegex("ok: (50.0|4[0-9].[0-9]) of 50 frames/s, "
                                      "(2.000|1.[0-9]*) Gb/s"));
  EXPECT_NE(status.time, 0u);
}

/* A program that is too slow, but gives no times, sees it only here. */
TEST_F(MtlSessionCheckTest, TheRateThatItShouldHave) {
  auto expect = [&](const mtl_session_config& c, const char* text) {
    Open(c);
    Expect(0, text);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  };
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.video.fps = mtl_rate{30000, 1001};
  expect(c, "ok: 0.0 of 29.97 frames/s");
  c = AudioConfig(MTL_SESSION_TX);
  c.audio.sample_rate = 48000;
  c.audio.packet_samples = 48;
  c.audio.frame_samples = 480;
  expect(c, "ok: 0.0 of 100 frames/s");
  c = PlainTx(MTL_SESSION_ANC);
  c.dir = MTL_SESSION_RX;
  c.delay_ns = 0;
  c.anc.fps = mtl_rate{};
  expect(c, " frames/s");
}

TEST_F(MtlSessionCheckTest, NoPackets) {
  Open(TwoLegs(MTL_SESSION_RX));
  for (int i = 0; i < 9; i++) Look(MTL_MS(100), false, false);
  Expect(0, "ok");
  Look(MTL_MS(100), false, false);
  Look(MTL_MS(100), false, false);
  Expect(MTL_PROBLEM_NO_PACKETS,
         "NO_PACKETS: nothing from 239.168.85.20:20000 on port 0000:af:01.0 for 1 s: is "
         "the sender on, and the address right?");
  mtl_frame* f = nullptr;
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -ETIMEDOUT);
  EXPECT_THAT(mtl_last_error(), HasSubstr("NO_PACKETS: nothing from 239.168.85.20"));
  Look(MTL_MS(100), true, false);
  Expect(MTL_PROBLEM_ONE_LEG,
         "ONE_LEG: nothing from 239.168.86.20:20000 on port 0000:af:01.1 of leg 1 for 1 "
         "s, only the other leg works");
  Look(MTL_MS(100));
  Expect(0, "ok");
  /* a new session, and one with a new address, has time to begin */
  EXPECT_EQ(mtl_session_free(s), 0);
  CreateGood(VideoConfig(MTL_SESSION_RX));
  Look(MTL_MS(900), false);
  Expect(0, "ok");
}

TEST_F(MtlSessionCheckTest, AnUpdateHasTimeToBegin) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  Open(c);
  for (int i = 0; i < 9; i++) Look(MTL_MS(100), false);
  c.leg[0].ip = "239.1.1.1";
  ASSERT_EQ(mtl_session_update(s, &c), 0);
  for (int i = 0; i < 9; i++) Look(MTL_MS(100), false);
  Expect(0, "ok");
  Look(MTL_MS(100), false);
  Look(MTL_MS(100), false);
  Expect(MTL_PROBLEM_NO_PACKETS, "nothing from 239.1.1.1:20000");
}

/* What was with the old address is over at once. */
TEST_F(MtlSessionCheckTest, AnUpdateEndsTheProblem) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  mtl_frame* f = nullptr;
  Open(c);
  for (int i = 0; i < 11; i++) Look(MTL_MS(100), false);
  Expect(MTL_PROBLEM_NO_PACKETS, "NO_PACKETS");
  c.leg[0].ip = "239.1.1.1";
  ASSERT_EQ(mtl_session_update(s, &c), 0);
  Expect(0, "ok");
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -ETIMEDOUT);
  EXPECT_STREQ(mtl_last_error(), "Nothing came in time");
}

/* AUDIO and ANC count the lost frames only when the next one comes, but it is known that
 * there is no room. */
TEST_F(MtlSessionCheckTest, AReceiverThatNeverReleases) {
  Open(AudioConfig(MTL_SESSION_RX));
  n.no_room++;
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_LATE, "LATE: frames are lost, as all 3 were in use: be faster");
}

TEST_F(MtlSessionCheckTest, Restarted) {
  Open(VideoConfig(MTL_SESSION_RX));
  n.restarts++;
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_RESTARTED, "RESTARTED: the sender began again, 1 times");
  EXPECT_EQ(mtl_session_free(s), 0);
  Open(PlainTx(MTL_SESSION_VIDEO));
  ut_pipe_recovered();
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_RESTARTED, "RESTARTED: MTL replaced a queue that hung, 1 times");
  EXPECT_EQ(status.restarts, 1u);
}

/* The last one was late, and then the program pauses. */
TEST_F(MtlSessionCheckTest, APauseIsNoWrongClock) {
  Open(VideoConfig(MTL_SESSION_RX));
  Receive(-37 * int64_t{MTL_NS_PER_S});
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_CLOCK, "CLOCK");
  for (int i = 0; i < 10; i++) Look(MTL_MS(100));
  Expect(0, "ok");
}

/* A sender with a wrong payload type or size. */
TEST_F(MtlSessionCheckTest, PacketsThatDoNotFit) {
  Open(TwoLegs(MTL_SESSION_RX));
  n.leg[1].pkts_refused = 7;
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_REFUSED,
         "REFUSED: 7 packets do not fit the config, for example their payload type or "
         "size, port 0000:af:01.1 of leg 1");
  /* now it is the other leg */
  for (int i = 0; i < 11; i++) {
    n.leg[0].pkts_refused += 100;
    Look(MTL_MS(100), false, false);
  }
  Expect(MTL_PROBLEM_NO_PACKETS | MTL_PROBLEM_REFUSED,
         "NO_PACKETS: packets come to 239.168.85.20:20000, but none fits the config");
}

TEST_F(MtlSessionCheckTest, Link) {
  for (mtl_session_dir dir : {MTL_SESSION_TX, MTL_SESSION_RX}) {
    Open(TwoLegs(dir));
    ut_session_set_link(1, false);
    Look(MTL_MS(100));
    Expect(MTL_PROBLEM_LINK, "LINK: port 0000:af:01.1 of leg 1 has no link");
    EXPECT_TRUE(status.leg[0].link_up);
    EXPECT_FALSE(status.leg[1].link_up);
    Look(MTL_MS(100));
    ut_session_set_link(1, true);
    Look(MTL_MS(100));
    Expect(0, "ok");
    EXPECT_TRUE(status.leg[1].link_up);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

TEST_F(MtlSessionCheckTest, LateAndOverload) {
  Open(PlainTx(MTL_SESSION_VIDEO));
  SendLate(0);
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_LATE,
         "LATE: 1 frames came too late: submit them earlier, with more delay_ns, or take "
         "more frame_count");
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  ut_pipe_result(0, MTL_CAUSE_OVERLOAD, -1);
  ut_pipe_done(1);
  ut_session_skip(MTL_MS(2000));
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_OVERLOAD, "OVERLOAD: MTL was too slow for 1 frames");
}

TEST_F(MtlSessionCheckTest, AReceiverThatHoldsAllFrames) {
  Open(VideoConfig(MTL_SESSION_RX));
  n.no_buffer = 4;
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_LATE,
         "LATE: 4 frames are lost, as all 3 were in use: be faster, or take more "
         "frame_count");
  mtl_frame* f[3];
  for (int i = 0; i < 3; i++)
    static_cast<st_frame*>(ut_pipe_frame(i))->rtp_timestamp =
        static_cast<uint32_t>(1798502437ull * 90000);
  ut_pipe_done(3);
  ASSERT_EQ(mtl_frame_acquire(s, &f[0], 0), 0);
  Expect(MTL_PROBLEM_LATE,
         "LATE: 4 frames are lost, as all 3 were in use, 1 of them by you: be faster");
  for (int i = 1; i < 3; i++) ASSERT_EQ(mtl_frame_acquire(s, &f[i], 0), 0);
  Expect(MTL_PROBLEM_LATE,
         "LATE: 4 frames are lost, as all 3 were in use, 3 of them by you: release them "
         "earlier, or take more frame_count");
  for (auto* frame : f) ASSERT_EQ(mtl_frame_release(frame), 0);
}

/* It waits for a frame that only it can give back. */
TEST_F(MtlSessionCheckTest, AProgramThatHoldsAllFrames) {
  for (mtl_session_dir dir : {MTL_SESSION_TX, MTL_SESSION_RX}) {
    mtl_frame* f[3];
    mtl_frame* more = nullptr;
    SCOPED_TRACE(dir);
    Open(WireConfig(dir));
    for (int i = 0; i < 3; i++)
      static_cast<st_frame*>(ut_pipe_frame(i))->rtp_timestamp =
          static_cast<uint32_t>(1798502437ull * 90000);
    ut_pipe_done(3);
    for (auto& frame : f) ASSERT_EQ(mtl_frame_acquire(s, &frame, 0), 0);
    Look(MTL_MS(2000));
    Expect(0, "ok");
    EXPECT_EQ(mtl_frame_acquire(s, &more, 0), -ETIMEDOUT);
    EXPECT_STREQ(mtl_last_error(),
                 "You hold all 3 frames of \"camera 1\": release one, or take more "
                 "frame_count");
    Look(MTL_MS(900));
    Expect(0, "ok");
    Look(MTL_MS(200));
    Expect(MTL_PROBLEM_LATE, "LATE: you held all 3 frames, and waited for one: release");
    ASSERT_EQ(mtl_frame_release(f[0]), 0);
    ut_pipe_done(1);
    ASSERT_EQ(mtl_frame_acquire(s, &f[0], 0), 0);
    Expect(MTL_PROBLEM_LATE, "LATE: you held all 3 frames");
    Look(MTL_MS(2000));
    Expect(0, "ok");
    for (auto& frame : f) ASSERT_EQ(mtl_frame_release(frame), 0);
    ASSERT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

/* What the numbers of a check show, its bits show too. */
TEST_F(MtlSessionCheckTest, ACheckWaitsForNoWatcher) {
  Open(VideoConfig(MTL_SESSION_RX));
  Expect(0, "ok");
  mtl_session_status other = {};
  n.incomplete = 1;
  ut_pipe_set_numbers(&n);
  Expect(MTL_PROBLEM_LOST, "LOST: 1 frames");
  EXPECT_EQ(status.frames_bad, 1u);
  EXPECT_EQ(mtl_session_check(s, &other, sizeof(other)), MTL_PROBLEM_LOST);
  Look(MTL_MS(1100));
  Expect(0, "ok");
}

TEST_F(MtlSessionCheckTest, LostFramesNameTheirCause) {
  Open(VideoConfig(MTL_SESSION_RX));
  n.incomplete = 2;
  n.lost = 5;
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_LOST,
         "LOST: 2 frames, most of them: packets are missing, 5 packets");
  ut_session_skip(MTL_MS(2000));
  Look(MTL_MS(100));
  (void)Check();
  Expect(0, "ok");
  n.codec = 3;
  n.lost = 0;
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_LOST, "LOST: 5 frames, most of them: refused by the codec");
}

/* 37 s are TAI against UTC, the usual mistake. */
TEST_F(MtlSessionCheckTest, ClockOfTheSender) {
  Open(VideoConfig(MTL_SESSION_RX));
  const int64_t second = MTL_NS_PER_S;
  Receive(-37 * second);
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_CLOCK,
         "CLOCK: the media time of the sender is 37.0 s behind the clock of MTL: 37 s is "
         "TAI against UTC");
  Receive(100 * second);
  Look(MTL_MS(100));
  Expect(MTL_PROBLEM_CLOCK,
         "is 100.0 s ahead of the clock of MTL: is one of both without");
  Receive(-second / 10);
  Look(MTL_MS(100));
  Expect(0, "ok");
}

TEST_F(MtlSessionCheckTest, ClockOfTheProgram) {
  const uint64_t now = 1798502437 * MTL_NS_PER_S;
  Open(PlainTx(MTL_SESSION_VIDEO));
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_submit(s, f, now + 3600 * MTL_NS_PER_S), -ERANGE);
  Look(MTL_MS(100));
  Expect(
      MTL_PROBLEM_CLOCK,
      "CLOCK: the media time that you give is 3600.0 s ahead of the clock of MTL: make "
      "it from mtl_ptp_read_time()");
  /* one that is only early is told by -ERANGE */
  EXPECT_EQ(mtl_frame_submit(s, f, now + 5 * MTL_NS_PER_S / 2), -ERANGE);
  EXPECT_EQ(mtl_frame_submit(s, f, now), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
  ut_pipe_result(0, MTL_CAUSE_NONE, 5);
  ut_pipe_done(1);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
  Look(MTL_MS(100));
  Expect(0, "ok");
}

/* Each sender can lose its queue, or get a new one. */
TEST_F(MtlSessionCheckTest, EachSenderTellsOfItsQueue) {
  for (auto media :
       {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED, MTL_SESSION_AUDIO, MTL_SESSION_ANC}) {
    SCOPED_TRACE(media);
    mtl_frame* f = nullptr;
    CreateGood(PlainTx(media));
    ut_pipe_recovered();
    Expect(MTL_PROBLEM_RESTARTED, "RESTARTED: MTL replaced a queue");
    ut_pipe_fatal();
    Expect(MTL_PROBLEM_FAILED | MTL_PROBLEM_RESTARTED, "FAILED");
    EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -EIO);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

/* One leg of a sender refuses all packets, and then both. */
TEST_F(MtlSessionCheckTest, ALegThatTakesNoPackets) {
  for (bool kernel : {false, true}) {
    SCOPED_TRACE(kernel);
    ut_session_set_kernel(kernel);
    Open(TwoLegs(MTL_SESSION_TX));
    n.hung[1] = true;
    ut_pipe_recovered();
    for (int i = 0; i < 20; i++) Look(MTL_MS(100));
    (void)Check();
    Expect(MTL_PROBLEM_ONE_LEG,
           kernel ? "ONE_LEG: port 0000:af:01.1 of leg 1 takes no packets for "
                    "239.168.86.20, maybe it has no route, only the other leg works"
                  : "ONE_LEG: port 0000:af:01.1 of leg 1 takes no packets for "
                    "239.168.86.20, only the other leg works");
    EXPECT_EQ(status.restarts, kernel ? 0u : 1u) << "a kernel port has no other queue";
    n.hung[0] = true;
    mtl_frame* f = nullptr;
    ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
    ASSERT_EQ(mtl_frame_release(f), 0);
    ut_pipe_result(0, MTL_CAUSE_NOT_SENT, 0);
    ut_pipe_done(1);
    Look(MTL_MS(100));
    Expect(MTL_PROBLEM_LOST,
           "LOST: 1 frames, most of them: not sent by the port: port 0000:af:01.0 of leg "
           "0 takes no packets for 239.168.85.20");
    n.hung[0] = n.hung[1] = false;
    for (int i = 0; i < 12; i++) Look(MTL_MS(100));
    Expect(0, "ok");
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
  ut_session_set_kernel(false);
}

/* Whatever the reason in MTL is. */
TEST_F(MtlSessionCheckTest, PacketsButNoFrame) {
  for (auto media :
       {MTL_SESSION_VIDEO, MTL_SESSION_COMPRESSED, MTL_SESSION_AUDIO, MTL_SESSION_ANC}) {
    SCOPED_TRACE(media);
    mtl_session_config c = Unusual(media, MTL_SESSION_RX);
    CreateGood(c);
    status = {};
    n = {};
    makes_frames = false;
    for (int i = 0; i < 9; i++) {
      Look(MTL_MS(100));
      Expect(0, "ok");
    }
    for (int i = 0; i < 3; i++) Look(MTL_MS(100));
    Expect(MTL_PROBLEM_LOST, "LOST: packets come to ");
    EXPECT_THAT(status.text, HasSubstr("but no frame for 1 s: if the format is right, "
                                       "free the session, and create a new one"));
    for (int i = 0; i < 20; i++) Look(MTL_MS(100));
    Expect(MTL_PROBLEM_LOST, "no frame for 3 s");
    /* frames again: good ones, or ones that are lost */
    makes_frames = true;
    for (int i = 0; i < 12; i++) Look(MTL_MS(100));
    makes_frames = false;
    Expect(0, "ok");
    /* a pause, and 1 s from its end */
    for (int i = 0; i < 30; i++) Look(MTL_MS(100), false, false);
    Expect(MTL_PROBLEM_NO_PACKETS, "NO_PACKETS");
    for (int i = 0; i < 9; i++) Look(MTL_MS(100));
    Expect(0, "ok");
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

/* It says LATE, and that is the reason. */
TEST_F(MtlSessionCheckTest, PacketsWithoutRoomAreNoOtherLoss) {
  Open(AudioConfig(MTL_SESSION_RX));
  makes_frames = false;
  for (int i = 0; i < 30; i++, n.no_room++) Look(MTL_MS(100));
  EXPECT_EQ(Check() & ~MTL_PROBLEM_LATE, 0) << status.text;
}

TEST_F(MtlSessionCheckTest, FramesThatNoPortSent) {
  Open(PlainTx(MTL_SESSION_AUDIO));
  mtl_frame* f = nullptr;
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  f->data_size = f->buffer_size;
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  ut_pipe_result(0, MTL_CAUSE_NOT_SENT, 0);
  ut_pipe_done(1);
  Expect(MTL_PROBLEM_LOST, "LOST: 1 frames, most of them: not sent by the port");
}

TEST_F(MtlSessionCheckTest, FailedIsTheFirst) {
  Open(PlainTx(MTL_SESSION_VIDEO));
  SendLate(0);
  Look(MTL_MS(100));
  ut_pipe_fatal();
  Expect(MTL_PROBLEM_FAILED | MTL_PROBLEM_LATE,
         "FAILED: free the session, and create a new one");
}

/* Two threads look at one session, one seldom. Each sees each problem. */
TEST_F(MtlSessionCheckTest, EachWatcherHasItsOwnLook) {
  Open(PlainTx(MTL_SESSION_VIDEO));
  mtl_session_status seldom = {};
  EXPECT_EQ(mtl_session_check(s, &seldom, sizeof(seldom)), 0);
  SendLate(0);
  Look(MTL_MS(100));
  EXPECT_EQ(Check(), MTL_PROBLEM_LATE);
  Look(MTL_MS(500));
  EXPECT_EQ(Check(), MTL_PROBLEM_LATE) << "it stays for a second";
  Look(MTL_MS(3000));
  EXPECT_EQ(Check(), 0);
  EXPECT_EQ(mtl_session_check(s, &seldom, sizeof(seldom)), MTL_PROBLEM_LATE);
  EXPECT_EQ(mtl_session_check(s, &seldom, sizeof(seldom)), 0);
  /* the struct of another session, or of one that was here before, is as a new one */
  mtl_session_status old = seldom;
  EXPECT_EQ(mtl_session_free(s), 0);
  Open(PlainTx(MTL_SESSION_VIDEO));
  EXPECT_EQ(mtl_session_check(s, &old, sizeof(old)), 0) << old.text;
}

/* A receiver can begin in the middle of a frame, and that is no problem. The numbers have
 * it. */
TEST_F(MtlSessionCheckTest, AFirstDamagedFrameIsNoProblem) {
  CreateGood(VideoConfig(MTL_SESSION_RX));
  Look(MTL_MS(100));
  n.incomplete = 1;
  Look(MTL_MS(100));
  Expect(0, "ok");
  EXPECT_EQ(status.frames_bad, 1u);
  Look(MTL_MS(2000));
  Expect(0, "ok");
}

/* All else is one from the start. */
TEST_F(MtlSessionCheckTest, TheFirstSecondHasProblems) {
  CreateGood(PlainTx(MTL_SESSION_VIDEO));
  SendLate(0);
  Expect(MTL_PROBLEM_LATE, "LATE: 1 frames");
  EXPECT_EQ(mtl_session_free(s), 0);
  CreateGood(VideoConfig(MTL_SESSION_RX));
  n.leg[0].pkts_refused = 1;
  ut_pipe_set_numbers(&n);
  Expect(MTL_PROBLEM_REFUSED, "REFUSED: 1 packets");
  n.no_buffer = 1;
  ut_pipe_set_numbers(&n);
  Expect(MTL_PROBLEM_LATE | MTL_PROBLEM_REFUSED,
         "LATE: 1 frames are lost, as all 3 were in use");
}

/* Each problem of one session, one after the other, wakes a poll() twice. */
TEST_F(MtlSessionCheckTest, WakesWhenAProblemComesOrGoes) {
  int fd = EventFd(EFD_NONBLOCK);
  auto wakes = [&] {
    uint64_t count = 0;
    return read(fd, &count, sizeof(count)) < 0 ? 0 : count;
  };
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  c.wake_fd = fd;
  Open(c);
  EXPECT_EQ(wakes(), 0u);
  n.incomplete++;
  Look(MTL_MS(100));
  EXPECT_EQ(wakes(), 1u);
  EXPECT_EQ(Check(), MTL_PROBLEM_LOST);
  for (int i = 0; i < 9; i++) Look(MTL_MS(100));
  EXPECT_EQ(wakes(), 0u);
  Look(MTL_MS(100));
  EXPECT_EQ(wakes(), 1u);
  EXPECT_EQ(Check(), 0);
  EXPECT_EQ(wakes(), 0u);

  /* who comes when it is over still sees it, and is woken to see the end */
  n.incomplete++;
  Look(MTL_MS(100));
  Look(MTL_MS(1000));
  EXPECT_EQ(wakes(), 2u);
  EXPECT_EQ(Check(), MTL_PROBLEM_LOST);
  EXPECT_EQ(wakes(), 1u);
  EXPECT_EQ(Check(), 0);
  EXPECT_EQ(wakes(), 0u);

  /* a check that finds it first wakes the others, once */
  n.incomplete++;
  ut_pipe_set_numbers(&n);
  EXPECT_EQ(Check(), MTL_PROBLEM_LOST);
  EXPECT_EQ(wakes(), 1u);
  EXPECT_EQ(Check(), MTL_PROBLEM_LOST);
  Look(MTL_MS(100));
  EXPECT_EQ(wakes(), 0u);
  Look(MTL_MS(1000));
  EXPECT_EQ(wakes(), 1u);
  close(fd);
}

/* ---- waiting ---- */

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

void Sleep(int ms) {
  std::this_thread::sleep_for(milliseconds(ms));
}

TEST_F(MtlSessionTest, AcquireWaitsAsLongAsAsked) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_RX));

  auto start = Clock::now();
  EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(35)), -ETIMEDOUT);
  EXPECT_THAT(mtl_last_error(), HasSubstr("Nothing came in time"));
  auto waited = Clock::now() - start;
  EXPECT_GE(waited, milliseconds(35));
  EXPECT_LT(waited, milliseconds(500));
  EXPECT_LE(ut_pipe_calls()->get, 3) << "a wake costs CPU time";

  ut_pipe_reset();
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -ETIMEDOUT);
  EXPECT_EQ(ut_pipe_calls()->get, 1);
}

/* The wait of one thread does not change that of another one. */
TEST_F(MtlSessionTest, EachThreadHasItsOwnTimeout) {
  CreateGood(VideoConfig(MTL_SESSION_RX));
  std::thread patient([&] {
    mtl_frame* f = nullptr;
    EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_FOREVER), -ECANCELED);
  });
  while (!ut_pipe_gets()) std::this_thread::yield();
  for (int i = 0; i < 1000; i++) {
    mtl_frame* f = nullptr;
    auto start = Clock::now();
    EXPECT_EQ(mtl_frame_acquire(s, &f, i % 100 ? 0 : MTL_MS(1)), -ETIMEDOUT);
    ASSERT_LT(Clock::now() - start, milliseconds(100));
  }
  EXPECT_EQ(mtl_session_stop(s), 0);
  patient.join();
}

/* What ends a wait, in the worst moment: after the look for a frame, and before the
 * wait. Without the event count this waits for the 10 s. */
TEST_F(MtlSessionTest, NoWakeIsLostJustBeforeTheWait) {
  struct {
    const char* name;
    void (*hook)(void* session);
    int ret;
  } const cases[] = {
      {"frame", [](void*) { ut_pipe_done(1); }, 0},
      {"failure", [](void*) { ut_pipe_fatal(); }, -EIO},
      {"stop",
       [](void* session) { mtl_session_stop(static_cast<mtl_session_handle>(session)); },
       -ECANCELED},
  };
  for (const auto& k : cases) {
    SCOPED_TRACE(k.name);
    mtl_frame* f = nullptr;
    CreateGood(VideoConfig(MTL_SESSION_RX));
    ut_pipe_on_get(k.hook, s);
    auto start = Clock::now();
    EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(10000)), k.ret);
    EXPECT_LT(Clock::now() - start, milliseconds(500));
    EXPECT_EQ(mtl_frame_release(f), 0);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

/* Many threads wait, and each frame ends the wait of one. */
TEST_F(MtlSessionTest, EachFrameWakesAThread) {
  mtl_session_config c = AudioConfig(MTL_SESSION_RX);
  std::atomic<int> got{0};
  const int kThreads = 8, kFrames = 4000;
  c.frame_count = 16;
  CreateGood(c);
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; i++)
    threads.emplace_back([&] {
      mtl_frame* f = nullptr;
      while (mtl_frame_acquire(s, &f, MTL_FOREVER) == 0) {
        got++;
        EXPECT_EQ(mtl_frame_release(f), 0);
      }
    });
  auto start = Clock::now();
  for (int sent = 0; sent < kFrames && Clock::now() - start < milliseconds(10000);) {
    int now = ut_pipe_done(1 + sent % 5);
    sent += now;
    if (!now || sent % 3 == 0)
      while (got < sent && Clock::now() - start < milliseconds(10000))
        std::this_thread::yield();
  }
  while (got < kFrames && Clock::now() - start < milliseconds(10000))
    std::this_thread::yield();
  EXPECT_GE(got, kFrames);
  EXPECT_EQ(mtl_session_stop(s), 0);
  for (auto& t : threads) t.join();
}

TEST_F(MtlSessionTest, AFrameReleasedWithoutASubmitEndsTheWait) {
  mtl_frame* f[2] = {};
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.frame_count = 2;
  CreateGood(c);
  for (auto& held : f) ASSERT_EQ(mtl_frame_acquire(s, &held, 0), 0);
  std::thread release([&] {
    Sleep(5);
    EXPECT_EQ(mtl_frame_release(f[0]), 0);
  });
  mtl_frame* next = nullptr;
  auto start = Clock::now();
  EXPECT_EQ(mtl_frame_acquire(s, &next, MTL_MS(10000)), 0);
  EXPECT_LT(Clock::now() - start, milliseconds(500));
  release.join();
  EXPECT_EQ(mtl_frame_release(next), 0);
  EXPECT_EQ(mtl_frame_release(f[1]), 0);
}

/* Each call after a failure, and each thread that waits. */
TEST_F(MtlSessionTest, FailedSession) {
  mtl_frame *held = nullptr, *f = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.frame_count = 2;
  CreateGood(c);
  ASSERT_EQ(mtl_frame_acquire(s, &held, 0), 0);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);

  std::atomic<int> ended{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; i++)
    threads.emplace_back([&, i] {
      mtl_frame* g = nullptr;
      int ret =
          i ? mtl_frame_acquire(s, &g, MTL_FOREVER) : mtl_session_drain(s, MTL_FOREVER);
      EXPECT_EQ(ret, -EIO);
      EXPECT_THAT(mtl_last_error(), HasSubstr("failed"));
      ended++;
    });
  while (ut_pipe_gets() < 5) std::this_thread::yield();
  EXPECT_EQ(ended, 0);
  ut_pipe_fatal();
  for (auto& t : threads) t.join();
  EXPECT_EQ(mtl_frame_submit(s, held, 0), -EIO);
  EXPECT_EQ(mtl_session_update(s, &c), -EIO);
  EXPECT_EQ(mtl_session_resume(s), -EIO);
  EXPECT_EQ(mtl_session_stop(s), 0);
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -EIO) << "also if it is stopped";
  /* the frame still has one release */
  EXPECT_EQ(mtl_frame_release(held), 0);
  EXPECT_EQ(mtl_frame_release(held), -EINVAL);
  EXPECT_EQ(mtl_session_free(s), 0);
  s = nullptr;
  EXPECT_EQ(ut_pipe_calls()->free, 1);
}

TEST_F(MtlSessionTest, FailureDuringTheCreate) {
  mtl_frame* f = nullptr;
  ut_pipe_fatal_in_create();
  CreateGood(VideoConfig(MTL_SESSION_TX));
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -EIO);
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
    const uint32_t lines = interlaced ? 540 : 1080;
    EXPECT_EQ(f->addr[1], y + size_t{3840} * lines);
    EXPECT_EQ(f->addr[2], y + size_t{3840 + 1920} * lines);
    EXPECT_THAT(f->lines, ElementsAre(lines, lines, lines, 0));
    EXPECT_EQ(mtl_frame_release(f), 0);
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

/* ---- stop and resume ---- */

TEST_F(MtlSessionTest, StopEndsEachWaitAndTheRestGoesOn) {
  mtl_frame *f = nullptr, *none = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.frame_count = 2;
  CreateGood(c);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_session_stop(s), 0);
  EXPECT_EQ(mtl_session_stop(s), 0);
  EXPECT_EQ(mtl_frame_acquire(s, &none, 0), -ECANCELED);
  EXPECT_THAT(mtl_last_error(), HasSubstr("\"camera 1\" is stopped"));
  EXPECT_EQ(mtl_frame_acquire(s, &none, MTL_FOREVER), -ECANCELED);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(ut_pipe_calls()->put, 1);
  EXPECT_EQ(mtl_session_drain(s, 0), -ETIMEDOUT);
  EXPECT_THAT(mtl_last_error(), HasSubstr("Frames of \"camera 1\" are still under way"));
  ut_pipe_done(1);
  EXPECT_EQ(mtl_session_drain(s, 0), 0);
  EXPECT_EQ(mtl_session_resume(s), 0);
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

/* The resume comes before the thread that waits runs again. */
TEST_F(MtlSessionTest, AResumeDoesNotHideTheStop) {
  CreateGood(VideoConfig(MTL_SESSION_RX));
  for (int i = 0; i < 50; i++) {
    const int gets = ut_pipe_gets();
    std::thread waits([&] {
      mtl_frame* f = nullptr;
      EXPECT_EQ(mtl_frame_acquire(s, &f, MTL_MS(10000)), -ECANCELED);
    });
    while (ut_pipe_gets() == gets) std::this_thread::yield();
    EXPECT_EQ(mtl_session_stop(s), 0);
    EXPECT_EQ(mtl_session_resume(s), 0);
    waits.join();
  }
}

TEST_F(MtlSessionTest, ResumeGivesWhatWaited) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_RX));
  ut_pipe_done(1);
  EXPECT_EQ(mtl_session_stop(s), 0);
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -ECANCELED);
  EXPECT_EQ(mtl_session_drain(s, MTL_FOREVER), 0) << "a receiver";
  EXPECT_EQ(mtl_session_resume(s), 0);
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

/* rte_delay_us_sleep() would never end with these. */
TEST_F(MtlSessionTest, DrainEndsUnderManySignals) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  struct sigaction handler = {}, old = {};
  handler.sa_handler = [](int) {};
  ASSERT_EQ(sigaction(SIGALRM, &handler, &old), 0);
  itimerval often = {{0, 20}, {0, 20}}, off = {};
  ASSERT_EQ(setitimer(ITIMER_REAL, &often, nullptr), 0);
  int ret = mtl_session_drain(s, MTL_MS(20));
  setitimer(ITIMER_REAL, &off, nullptr);
  sigaction(SIGALRM, &old, nullptr);
  EXPECT_EQ(ret, -ETIMEDOUT);
  ut_pipe_done(1);
}

TEST_F(MtlSessionTest, DrainEndsWithTheLastFrame) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  std::thread done([] {
    Sleep(10);
    ut_pipe_done(1);
  });
  EXPECT_EQ(mtl_session_drain(s, MTL_MS(10000)), 0) << mtl_last_error();
  done.join();
}

/* A signal comes at any place of the thread, also inside a call of MTL. The handler stops
 * the session, and the thread under it goes on: with a lock it would hang. */
mtl_session_handle g_stop_in_handler;
std::atomic<int> g_handler_runs;
std::atomic<int> g_handler_errors;
std::atomic<bool> g_may_be_gone;

void StopInHandler(int) {
  int before = errno;
  errno = 4711;
  int ret = mtl_session_stop(g_stop_in_handler);
  if (ret && !(g_may_be_gone && ret == -EINVAL)) g_handler_errors++;
  if (errno != 4711) g_handler_errors++;
  g_handler_runs++;
  errno = before;
}

class SignalStorm {
 public:
  explicit SignalStorm(mtl_session_handle s) {
    struct sigaction a = {};
    a.sa_handler = StopInHandler;
    g_stop_in_handler = s;
    g_handler_runs = g_handler_errors = 0;
    g_may_be_gone = false;
    sigaction(SIGUSR1, &a, &before_);
    storm_ = std::thread([this, to = pthread_self()] {
      while (!end_) {
        pthread_kill(to, SIGUSR1);
        for (int i = 0; i < 20; i++) std::this_thread::yield();
      }
    });
  }
  ~SignalStorm() {
    end_ = true;
    storm_.join();
    sigaction(SIGUSR1, &before_, nullptr);
    EXPECT_EQ(g_handler_errors, 0);
  }

 private:
  std::atomic<bool> end_{false};
  struct sigaction before_;
  std::thread storm_;
};

TEST_F(MtlSessionTest, StopInASignalHandlerInsideEachCall) {
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ut_pipe_auto_done(true);
  int sent = 0, stopped = 0;
  mtl_session_status status = {};
  {
    SignalStorm storm(s);
    auto start = Clock::now();
    while (g_handler_runs < 2000 && Clock::now() - start < milliseconds(3000)) {
      mtl_frame* f = nullptr;
      int ret = mtl_frame_acquire(s, &f, MTL_MS(1));
      ASSERT_TRUE(ret == 0 || ret == -ECANCELED) << ret;
      if (ret) {
        stopped++;
        ASSERT_EQ(mtl_session_resume(s), 0);
        continue;
      }
      ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
      ASSERT_GE(mtl_session_check(s, &status, sizeof(status)), 0);
      ASSERT_EQ(mtl_frame_release(f), 0);
      sent++;
    }
    g_may_be_gone = true; /* the handler goes on with the old handle */
    EXPECT_EQ(mtl_session_free(s), 0);
    s = nullptr;
    int before = g_handler_runs;
    while (g_handler_runs < before + 10 && Clock::now() - start < milliseconds(4000))
      std::this_thread::yield();
  }
  EXPECT_GT(sent, 0);
  EXPECT_GT(stopped, 0);
  EXPECT_EQ(static_cast<uint64_t>(sent), static_cast<uint64_t>(ut_pipe_calls()->put));
}

/* ---- free ---- */

TEST_F(MtlSessionTest, FreeWithAFrameOfYoursIsBusy) {
  mtl_frame *f = nullptr, *second = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_session_free(s), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("The session \"camera 1\" is stopped, but not "
                                          "freed: you hold 1 of its frames"));
  EXPECT_EQ(ut_pipe_calls()->free, 0);

  EXPECT_EQ(mtl_frame_acquire(s, &second, 0), -ECANCELED);
  EXPECT_EQ(mtl_frame_submit(s, f, 0), 0) << mtl_last_error();
  EXPECT_EQ(mtl_session_free(s), -EBUSY);
  EXPECT_EQ(mtl_frame_release(f), 0);
  EXPECT_EQ(ut_pipe_calls()->put, 1);
  ut_pipe_done(1);
  EXPECT_EQ(mtl_session_resume(s), 0) << "it is there";
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

/* All of it is gone, and each call says so. */
TEST_F(MtlSessionTest, EachCallAfterTheFree) {
  mtl_frame *f = nullptr, *g = nullptr;
  mtl_session_info info;
  mtl_session_status status = {};
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ASSERT_EQ(mtl_frame_release(f), 0);
  mtl_session_handle gone = s;
  EXPECT_EQ(mtl_session_free(s), 0);
  auto each_call = [&] {
    EXPECT_EQ(mtl_session_free(gone), -EINVAL);
    EXPECT_THAT(mtl_last_error(), HasSubstr("The session was freed"));
    EXPECT_EQ(mtl_session_stop(gone), -EINVAL);
    EXPECT_EQ(mtl_session_resume(gone), -EINVAL);
    EXPECT_EQ(mtl_session_drain(gone, 0), -EINVAL);
    EXPECT_EQ(mtl_session_check(gone, &status, sizeof(status)), -EINVAL);
    EXPECT_EQ(mtl_frame_acquire(gone, &g, 0), -EINVAL);
    EXPECT_EQ(mtl_frame_release(f), -EINVAL);
    EXPECT_EQ(mtl_frame_submit(gone, f, 0), -EINVAL);
    EXPECT_EQ(mtl_session_update(gone, &c), -EINVAL);
    EXPECT_EQ(mtl_session_get_info(gone, &info, sizeof(info)), -EINVAL);
  };
  each_call();
  /* also if the next session has the same memory, and the one after it */
  for (int i = 0; i < 3; i++) {
    CreateGood(c);
    EXPECT_NE(s, gone);
    each_call();
    EXPECT_EQ(mtl_frame_acquire(s, &g, 0), 0) << "the new one is not stopped";
    EXPECT_EQ(mtl_frame_release(g), 0);
    EXPECT_EQ(mtl_session_free(s), 0);
  }
  s = nullptr;
}

TEST_F(MtlSessionTest, FreeDropsWhatWaits) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  for (int i = 0; i < 2; i++) {
    ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
    ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
    ASSERT_EQ(mtl_frame_release(f), 0);
  }
  EXPECT_EQ(mtl_session_free(s), 0);
  s = nullptr;
  EXPECT_EQ(ut_pipe_calls()->drop, 1);
  EXPECT_EQ(ut_pipe_calls()->free, 1);

  CreateGood(VideoConfig(MTL_SESSION_RX));
  EXPECT_EQ(mtl_session_free(s), 0);
  s = nullptr;
  EXPECT_EQ(ut_pipe_calls()->drop, 1) << "not for a receiver";
}

TEST_F(MtlSessionTest, FreeThatFailsCanBeTriedAgain) {
  char name[32];
  CreateGood(VideoConfig(MTL_SESSION_TX));
  ut_pipe_fail_free(1);
  EXPECT_EQ(mtl_session_free(s), -EBUSY);
  EXPECT_EQ(st_session_count(mt, name, sizeof(name)), 1);
  EXPECT_EQ(mtl_session_free(s), 0);
  s = nullptr;
  EXPECT_EQ(st_session_count(mt, name, sizeof(name)), 0);
}

/* Threads in every call while another one frees: each comes back, the free waits for
 * them, and nobody touches the new session in the same place. */
TEST_F(MtlSessionTest, FreeWhileThreadsUseTheSession) {
  for (int round = 0; round < 60; round++) {
    const bool tx = round % 2;
    CreateGood(VideoConfig(tx ? MTL_SESSION_TX : MTL_SESSION_RX));
    std::atomic<int> freed{0}, running{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; i++)
      threads.emplace_back([&, i, h = s] {
        running++;
        for (int n = 0;; n++) {
          int ret = 0;
          mtl_frame* f = nullptr;
          mtl_session_status status = {};
          if (i < 2)
            ret = mtl_frame_acquire(h, &f, MTL_FOREVER);
          else if (i == 2)
            ret = mtl_session_check(h, &status, sizeof(status));
          else if (i == 3)
            ret = n % 2 ? mtl_session_drain(h, 0) : mtl_session_resume(h);
          else if (n > 100 + round * 7)
            ret = mtl_session_free(h);
          if (f) {
            ASSERT_EQ(mtl_frame_release(f), 0);
          }
          if (i >= 4 && ret == 0 && n > 100 + round * 7) freed++;
          if (ret == -EINVAL || (i < 2 && ret == -ECANCELED)) break;
        }
      });
    while (running < 6) std::this_thread::yield();
    for (auto& t : threads) t.join();
    ASSERT_EQ(freed, 1);
    s = nullptr;
  }
}

/* The free is inside the wait for a call that hangs in the pipeline: the others hear of
 * it at once. */
TEST_F(MtlSessionTest, CallsDuringAFree) {
  static std::atomic<bool> inside, go;
  inside = go = false;
  CreateGood(VideoConfig(MTL_SESSION_RX));
  ut_pipe_on_status(
      [](void*) {
        inside = true;
        while (!go) std::this_thread::yield();
      },
      nullptr);
  std::thread checker([&] {
    mtl_session_status status = {};
    EXPECT_GE(mtl_session_check(s, &status, sizeof(status)), 0);
  });
  while (!inside) std::this_thread::yield();
  std::atomic<bool> freed{false};
  std::thread freer([&] {
    EXPECT_EQ(mtl_session_free(s), 0);
    freed = true;
  });
  mtl_frame* f = nullptr;
  auto start = Clock::now();
  while (mtl_session_resume(s) != -ECANCELED && Clock::now() - start < milliseconds(5000))
    std::this_thread::yield();
  EXPECT_THAT(mtl_last_error(), HasSubstr("Another thread frees the session"));
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), -ECANCELED);
  EXPECT_EQ(mtl_session_stop(s), 0);
  EXPECT_EQ(mtl_session_free(s), -EBUSY);
  EXPECT_FALSE(freed);
  EXPECT_EQ(ut_pipe_calls()->free, 0);
  char name[32];
  EXPECT_EQ(st_session_count(mt, name, sizeof(name)), 1);
  go = true;
  checker.join();
  freer.join();
  s = nullptr;
}

TEST_F(MtlSessionTest, ManySessionsAreRefusedWithAWord) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  std::vector<mtl_session_handle> all;
  mtl_session_handle one = nullptr;
  int ret;
  while (!(ret = mtl_session_create(mt, &c, &one)) && all.size() < 5000)
    all.push_back(one);
  EXPECT_EQ(ret, -EIO);
  EXPECT_THAT(mtl_last_error(), HasSubstr("there are 4096 sessions already"));
  EXPECT_GT(all.size(), 4000u);
  for (auto h : all) ASSERT_EQ(mtl_session_free(h), 0);
}

/* ---- the receiver at a unicast address ---- */

TEST_F(MtlSessionTest, AReceiverThatDoesNotAnswer) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);
  EXPECT_EQ(ut_session_arps(), 0) << "a group has no receiver to ask";
  EXPECT_EQ(mtl_session_free(s), 0);
  s = nullptr;
  c.leg[0].ip = "192.168.85.99";
  ut_session_set_arp(6000);
  EXPECT_EQ(Create(c), -ETIMEDOUT);
  EXPECT_THAT(
      mtl_last_error(),
      HasSubstr("leg[0].ip is \"192.168.85.99\", and nobody answers there for 5000 "
                "ms: is the receiver on, and in the network of port 0000:af:01.0?"));
  EXPECT_EQ(s, nullptr);
  EXPECT_EQ(ut_pipe_calls()->create, 1);
  c.arp_timeout_ns = MTL_MS(7000);
  CreateGood(c);
  /* an update asks too, and the session goes on if nobody answers */
  c.leg[0].ip = "192.168.85.100";
  ut_session_set_arp(8000);
  EXPECT_EQ(mtl_session_update(s, &c), -ETIMEDOUT);
  EXPECT_EQ(ut_pipe_calls()->update, 0);
  ut_session_set_arp(-1);
  EXPECT_EQ(mtl_session_update(s, &c), -EIO);
  EXPECT_THAT(mtl_last_error(),
              HasSubstr("MTL cannot send there: ut_session_arp, no ro"));
}

TEST_F(MtlSessionTest, FreeEndsTheWaitOfAnUpdate) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  CreateGood(c);
  c.leg[0].ip = "192.168.85.100";
  ut_session_block_arp();
  int ret = 0;
  std::string text;
  std::thread update([&] {
    ret = mtl_session_update(s, &c);
    text = mtl_last_error();
  });
  while (!ut_session_arp_waits()) usleep(100);
  auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(mtl_session_free(s), 0) << mtl_last_error();
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
  update.join();
  s = nullptr;
  EXPECT_EQ(ret, -ECANCELED) << text;
  EXPECT_THAT(text, HasSubstr("Another thread frees the session"));
}

/* MTL would ask for it in vain. */
TEST_F(MtlSessionTest, AReceiverInNoNetworkOfThePort) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.leg[0].ip = "10.0.0.5";
  ut_session_set_mask(3, "0.0.0.0");
  ExpectRefused(c, -EINVAL,
                "leg[0].ip is \"10.0.0.5\", which is not in the network of port "
                "0000:af:01.0, 192.168.85.60/24, and the port has no gateway");
  EXPECT_EQ(ut_session_arps(), 0);
  ut_session_set_mask(3, "192.168.85.1");
  CreateGood(c);
}

/* Both legs together have the time of the config. */
TEST_F(MtlSessionTest, TwoReceiversShareTheTimeout) {
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  c.leg[0].ip = "192.168.85.99";
  c.leg[1].ip = "192.168.86.99";
  ut_session_set_arp(3000);
  EXPECT_EQ(Create(c), -ETIMEDOUT);
  EXPECT_THAT(mtl_last_error(), HasSubstr("leg[1].ip is \"192.168.86.99\""));
  ut_session_set_arp(2000);
  CreateGood(c);
  EXPECT_EQ(ut_session_arps(), 2);
}

/* A receiver sends only if it asks for lost packets. */
TEST_F(MtlSessionTest, AReceiverAsksOnlyWithRetransmit) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  c.leg[0].ip = "192.168.85.99";
  ut_session_set_arp(0);
  CreateGood(c);
  EXPECT_EQ(ut_session_arps(), 0);
  EXPECT_EQ(mtl_session_free(s), 0);
  c.flags = MTL_SESSION_FLAG_RETRANSMIT;
  CreateGood(c);
  EXPECT_EQ(ut_session_arps(), 1);
}

/* ---- fork ---- */

TEST_F(MtlSessionTest, AChildOfForkIsToldSo) {
  mtl_frame *f = nullptr, *g = nullptr;
  mtl_session_config c = VideoConfig(MTL_SESSION_TX);
  mtl_session_handle other = nullptr;
  mtl_session_status status = {};
  mtl_session_info info;
  CreateGood(c);
  ASSERT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  ut_session_fork(true);
  EXPECT_EQ(mtl_session_create(mt, &c, &other), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("This is a child of fork()"));
  EXPECT_EQ(mtl_frame_acquire(s, &g, MTL_FOREVER), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("This is a child of fork()"));
  EXPECT_EQ(mtl_frame_submit(s, f, 0), -EINVAL);
  EXPECT_EQ(mtl_frame_release(f), -EINVAL);
  EXPECT_EQ(mtl_session_stop(s), -EINVAL);
  EXPECT_EQ(mtl_session_resume(s), -EINVAL);
  EXPECT_EQ(mtl_session_drain(s, 0), -EINVAL);
  EXPECT_EQ(mtl_session_check(s, &status, sizeof(status)), -EINVAL);
  EXPECT_EQ(mtl_session_update(s, &c), -EINVAL);
  EXPECT_EQ(mtl_session_get_info(s, &info, sizeof(info)), -EINVAL);
  EXPECT_EQ(mtl_session_free(s), -EINVAL);
  ut_session_fork(false);
  EXPECT_EQ(mtl_frame_release(f), 0);
}

/* A real one: the parent does not notice it. */
TEST_F(MtlSessionTest, ForkInAProgramThatSends) {
  mtl_frame* f = nullptr;
  CreateGood(VideoConfig(MTL_SESSION_TX));
  pid_t child = fork();
  if (!child) _exit(mtl_frame_acquire(s, &f, MTL_FOREVER) == -EINVAL ? 0 : 1);
  int status = -1;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  EXPECT_EQ(status, 0);
  EXPECT_EQ(mtl_frame_acquire(s, &f, 0), 0);
  EXPECT_EQ(mtl_frame_release(f), 0);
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
  EXPECT_EQ(mtl_session_free(s), 0);
  s = second;
  EXPECT_EQ(st_session_count(mt, name, sizeof(name)), 1);
  EXPECT_STREQ(name, "camera 2");
  /* mtl_uninit() would take the memory from under it */
  EXPECT_EQ(mtl_uninit(mt), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("1 sessions are not freed, for example "
                                          "\"camera 2\""));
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
      f->opaque = this;
      ASSERT_EQ(mtl_frame_submit(s, f, 0), 0);
      ASSERT_EQ(mtl_frame_release(f), 0);
    }
    ut_pipe_done(8);
    ASSERT_EQ(mtl_session_free(s), 0);
    s = nullptr;
  }
}

/* ---- wake_fd ---- */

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
  EXPECT_EQ(mtl_session_stop(s), 0);
  EXPECT_EQ(Read(), 1u);
  EXPECT_EQ(mtl_session_resume(s), -EIO);
}

TEST_F(MtlSessionWakeTest, NoDescriptorIsFree) {
  mtl_session_config c = VideoConfig(MTL_SESSION_RX);
  rlimit old = {};
  c.wake_fd = fd;
  ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &old), 0);
  rlimit few = {1, old.rlim_max};
  int first = dup(0); /* so that 0 is in use */
  ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &few), 0);
  int ret = Create(c);
  std::string error = mtl_last_error();
  ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &old), 0);
  close(first);
  EXPECT_EQ(ret, -EIO);
  EXPECT_THAT(error, HasSubstr("wake_fd: Too many open files"));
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
    EXPECT_EQ(mtl_session_free(s), 0);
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
        EXPECT_TRUE(owner[Place(f)].compare_exchange_strong(nobody, t));
        if (i % 3) {
          EXPECT_EQ(mtl_frame_submit(s, f, 0), 0);
          sent++;
        }
        owner[Place(f)] = 0;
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
