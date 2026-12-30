/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <cstring>

#include "session_harness.hpp"

using namespace session_test;

namespace {

class SessionVideo : public SessionTest {};

using Config = mtl_session_config;

const std::vector<Mistake> kMistakes = {
    {"video.width", -EINVAL, [](Config& c) { c.video.width = 0; }},
    {"video.height", -EINVAL, [](Config& c) { c.video.height = 0; }},
    {"video.height", -EINVAL,
     [](Config& c) {
       c.video.interlaced = true;
       c.video.height = 361;
     }},
    {"video.width", -EINVAL, [](Config& c) { c.video.width = 641; }},
    {"video.linesize", -ENOTSUP,
     [](Config& c) {
       c.video.width = 480; /* 1200 bytes: too short for a gap */
       c.video.linesize = 1300;
     }},
    {"video.fps", -EINVAL, [](Config& c) { c.video.fps = ST_FPS_MAX; }},
    {"video.frame_fmt", -EINVAL,
     [](Config& c) { c.video.frame_fmt = ST_FRAME_FMT_JPEGXS_CODESTREAM; }},
    {"video.linesize", -EINVAL, [](Config& c) { c.video.linesize = 1599; }},
    {"frame_count", -EINVAL, [](Config& c) { c.frame_count = ST20_FB_MAX_COUNT + 1; }},
    {"codec.codestream_size", -EINVAL,
     [](Config& c) { c.codec.codestream_size = 100000; }},
    /* no converter does this */
    {"log", -EIO, [](Config& c) { c.video.wire_fmt = ST20_FMT_RGB_12BIT; }},
};

/* The format that the old tests convert, and what goes over the network. */
constexpr st_frame_fmt kPlanar10 = ST_FRAME_FMT_YUV422PLANAR10LE;
constexpr st_frame_fmt kWire10 = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
constexpr st20_fmt k10Bit = ST20_FMT_YUV_422_10BIT;

/* For a Relay: a frame fits into the buffer of a socket, so no other packet gets lost. */
Stream SmallVideo() {
  return Video(kWire10, k10Bit, 320, 180, ST_FPS_P25);
}

}  // namespace

/* 640 x 360, 5 bytes for 2 pixels */
SESSION_COMMON_CASES(SessionVideo, "st20p_tx,st20p_rx", Video(), 640 * 360 * 5 / 2,
                     kMistakes)
SESSION_SLOW_SENDER_CASE(SessionVideo, "st20p_tx,st20p_rx", Video())

MTL_MARK(SessionVideo, digest_no_convert_s2, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,NO_CONVERT", "integrity,fps",
         "Stream 1080p59.94 RFC4175 10-bit and RGB8 at the same time and check each "
         "byte and the frame rate.");
TEST_F(SessionVideo, digest_no_convert_s2) {
  Loop({Video(kWire10, k10Bit, 1920, 1080, ST_FPS_P59_94),
        Video(ST_FRAME_FMT_RGB8, ST20_FMT_RGB_8BIT, 1920, 1080, ST_FPS_P59_94)},
       100);
}

MTL_MARK(SessionVideo, digest_convert_s2, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,CONVERTER", "integrity,fps",
         "Stream 1080p50 YUV422P10LE and 1080p59.94 Y210 at the same time, on kernel:lo "
         "at half the rate, converted on both sides, and check each byte and the rate.");
TEST_F(SessionVideo, digest_convert_s2) {
  /* two conversions are too slow for more if other programs use the CPUs of kernel:lo */
  const bool kernel = mtl_test::is_kernel_loopback(st_test_ctx());
  Loop({Video(kPlanar10, k10Bit, 1920, 1080, kernel ? ST_FPS_P25 : ST_FPS_P50),
        Video(ST_FRAME_FMT_Y210, k10Bit, 1920, 1080,
              kernel ? ST_FPS_P29_97 : ST_FPS_P59_94)},
       100);
}

MTL_MARK(SessionVideo, digest_each_conversion, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,CONVERTER", "integrity",
         "Stream 960x540 in each frame format that MTL converts in both directions and "
         "check each byte.");
TEST_F(SessionVideo, digest_each_conversion) {
  const struct {
    st_frame_fmt frame_fmt;
    st20_fmt wire_fmt;
  } cases[] = {
      {kPlanar10, k10Bit},
      {ST_FRAME_FMT_Y210, k10Bit},
      {ST_FRAME_FMT_V210, k10Bit},
      {ST_FRAME_FMT_YUV422PLANAR16LE, k10Bit},
      {ST_FRAME_FMT_YUV422PLANAR12LE, ST20_FMT_YUV_422_12BIT},
      {ST_FRAME_FMT_YUV444PLANAR10LE, ST20_FMT_YUV_444_10BIT},
      {ST_FRAME_FMT_YUV444PLANAR12LE, ST20_FMT_YUV_444_12BIT},
      {ST_FRAME_FMT_GBRPLANAR10LE, ST20_FMT_RGB_10BIT},
      {ST_FRAME_FMT_GBRPLANAR12LE, ST20_FMT_RGB_12BIT},
  };
  for (const auto& k : cases) {
    SCOPED_TRACE(st_frame_fmt_name(k.frame_fmt));
    const Stream s = Video(k.frame_fmt, k.wire_fmt, 960, 540, ST_FPS_P60);
    EXPECT_TRUE(Session(s, MTL_SESSION_RX).Info().converts);
    Loop({s}, 20);
  }
}

MTL_MARK(SessionVideo, digest_each_wire_format, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,NO_CONVERT", "integrity",
         "Stream 960x540 in each format that goes over the network as it is in memory "
         "and check each byte.");
TEST_F(SessionVideo, digest_each_wire_format) {
  int formats = 0;
  for (int i = 0; i < ST20_FMT_MAX; i++) {
    const auto wire_fmt = static_cast<st20_fmt>(i);
    const st_frame_fmt fmt = st_frame_fmt_from_transport(wire_fmt);
    /* planar: digest_planar_on_the_wire */
    if (fmt == ST_FRAME_FMT_MAX || fmt == kPlanar10) continue;
    SCOPED_TRACE(st_frame_fmt_name(fmt));
    Stream s = Video(fmt, wire_fmt, 960, 540, ST_FPS_P60);
    /* the 1260 bytes of a BPM packet must be whole pixel groups */
    st20_pgroup pg;
    ASSERT_EQ(st20_get_pgroup(wire_fmt, &pg), 0);
    if (1260 % pg.size) s.c.video.packing = ST20_PACKING_GPM;
    EXPECT_FALSE(Session(s, MTL_SESSION_RX).Info().converts);
    Loop({s}, 20);
    formats++;
  }
  EXPECT_GE(formats, 10);
}

MTL_MARK(SessionVideo, digest_planar_on_the_wire, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,NO_CONVERT", "integrity,fps",
         "Stream 1080p59.94 YUV422P10LE without conversion and check each byte and the "
         "frame rate.");
TEST_F(SessionVideo, digest_planar_on_the_wire) {
  const Stream s =
      Video(kPlanar10, ST20_FMT_YUV_422_PLANAR10LE, 1920, 1080, ST_FPS_P59_94);
  {
    Session tx(s, MTL_SESSION_TX);
    mtl_frame* f = nullptr;
    SESSION_OK(mtl_frame_acquire(tx.get(), &f, MTL_MS(1000)));
    ASSERT_NE(f, nullptr);
    const mtl_frame got = *f;
    SESSION_OK(mtl_frame_release(f));
    for (int plane = 0; plane < 3; plane++) {
      ASSERT_NE(got.addr[plane], nullptr) << "plane " << plane;
      ASSERT_EQ(got.linesize[plane], plane ? 1920u : 3840u) << "plane " << plane;
    }
  }
  Loop({s}, 100);
}

MTL_MARK(SessionVideo, digest_each_size, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,NO_CONVERT", "integrity",
         "Stream five picture sizes from 480i to 2160p and check each byte.");
TEST_F(SessionVideo, digest_each_size) {
  Loop({Video(kWire10, k10Bit, 720, 480, ST_FPS_P59_94, true)}, 20);
  Loop({Video(kWire10, k10Bit, 1280, 720, ST_FPS_P50)}, 20);
  Loop({Video(kWire10, k10Bit, 1998, 1080, ST_FPS_P24)}, 20);
  Loop({Video(kWire10, k10Bit, 2560, 1440, ST_FPS_P25)}, 20);
  Loop({Video(kWire10, k10Bit, 3840, 2160, ST_FPS_P25)}, 20);
}

MTL_MARK(SessionVideo, digest_each_fps, "mtl_session,st20p_tx,st20p_rx", "SESSION_API",
         "integrity,fps",
         "Stream 640x360 at each rate of enum st_fps and check each byte and the rate.");
TEST_F(SessionVideo, digest_each_fps) {
  for (int fps = 0; fps < ST_FPS_MAX; fps++) {
    SCOPED_TRACE(st_frame_rate(static_cast<st_fps>(fps)));
    Loop({Video(kWire10, k10Bit, 640, 360, static_cast<st_fps>(fps))},
         static_cast<int>(st_frame_rate(static_cast<st_fps>(fps))));
  }
}

MTL_MARK(SessionVideo, digest_each_packing, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,PACKING", "integrity,wire_counters",
         "Stream 1080p50 with each packing and wide pacing and check each byte and the "
         "packets of a frame.");
TEST_F(SessionVideo, digest_each_packing) {
  /* 1080p has 4800 bytes in a line. BPM: 1260 bytes in each packet, over the ends of the
   * lines too. GPM: as many pixel groups as fit. GPM_SL: the same, from one line. */
  const struct {
    st20_packing packing;
    uint32_t least, most;
  } cases[] = {{ST20_PACKING_BPM, 4115, 4115},
               {ST20_PACKING_GPM, 3700, 4114},
               {ST20_PACKING_GPM_SL, 4320, 4320}};
  for (const auto& k : cases) {
    SCOPED_TRACE("packing " + std::to_string(k.packing));
    Stream s = Video(kWire10, k10Bit, 1920, 1080, ST_FPS_P50);
    s.c.video.packing = k.packing;
    s.c.video.pacing = ST21_PACING_WIDE;
    Loop({s}, 25, 0.9, [&](const mtl_frame* f, int64_t /*number*/) {
      EXPECT_GE(f->pkts_arrived, k.least);
      EXPECT_LE(f->pkts_arrived, k.most);
    });
  }
}

/* The timing itself depends on the load of the computer, so only the part of the verdict
 * that does not is checked. */
void CheckTiming(const mtl_frame* f, int64_t /*number*/) {
  const st20_rx_tp_meta* t = f->timing[0];
  ASSERT_NE(t, nullptr);
  EXPECT_GT(t->pkts_cnt, 0u);
  EXPECT_LE(t->pkts_cnt, f->pkts_arrived);
  if (t->compliant == ST_RX_TP_COMPLIANT_FAILED) {
    EXPECT_STRNE(t->failed_cause, "field parity off frame grid");
  }
}

MTL_MARK(SessionVideo, digest_1080i_s2, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,INTERLACED,CONVERTER", "integrity,fps",
         "Stream 1080i50 RFC4175 and YUV422P10LE at the same time and check each byte, "
         "second_field and the frame rate.");
TEST_F(SessionVideo, digest_1080i_s2) {
  Loop({Video(kWire10, k10Bit, 1920, 1080, ST_FPS_P50, true),
        Video(kPlanar10, k10Bit, 1920, 1080, ST_FPS_P50, true)},
       100);
}

MTL_MARK(SessionVideo, second_field_after_a_release, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,INTERLACED", "integrity,api_contract",
         "Release frames of a 1080i50 sender without a submit in between and check that "
         "each received frame has the second_field of its submit.");
TEST_F(SessionVideo, second_field_after_a_release) {
  SecondFieldAfterARelease(Video(kWire10, k10Bit, 1920, 1080, ST_FPS_P50, true));
}

MTL_MARK(
    SessionVideo, timing_parser, "mtl_session,st20p_tx,st20p_rx",
    "SESSION_API,TIMING_PARSER,INTERLACED", "integrity,timing",
    "Stream 720p59.94, then 1080i50, with TIMING_PARSER and check that each frame has "
    "its measurement and the right field parity.");
TEST_F(SessionVideo, timing_parser) {
  for (bool interlaced : {false, true}) {
    SCOPED_TRACE(interlaced ? "1080i50" : "720p59.94");
    Stream s = interlaced ? Video(kWire10, k10Bit, 1920, 1080, ST_FPS_P50, true)
                          : Video(kWire10, k10Bit, 1280, 720, ST_FPS_P59_94);
    s.rx_flags = MTL_SESSION_FLAG_TIMING_PARSER;
    Loop({s}, 60, 0.9, CheckTiming);
  }
}

MTL_KNOWN_BUG(SessionVideo, timing_parser_after_an_early_loss,
              "no ticket yet: a packet that is lost while the timing parser counts the "
              "packets of the first frames stops the receiver for ever, with no error");
MTL_MARK(SessionVideo, timing_parser_after_an_early_loss, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,TIMING_PARSER", "integrity,negative",
         "Lose one packet of each second one of the first 8 frames on kernel:lo with "
         "TIMING_PARSER and check that the later frames arrive.");
TEST_F(SessionVideo, timing_parser_after_an_early_loss) {
  SESSION_REQUIRE_RELAY();
  Stream s = Video(kWire10, k10Bit, 1280, 720, ST_FPS_P25);
  s.rx_flags = MTL_SESSION_FLAG_TIMING_PARSER;
  Relay relay(&s, [](int frame, int pkt, uint8_t* /*rtp*/) {
    return frame >= 8 || frame % 2 || pkt != 100;
  });
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  Sender sender(tx, s);
  EXPECT_EQ(Receiver(rx, s).Get(10).complete, 10);
}

MTL_MARK(SessionVideo, digest_line_gap, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,LINE_PADDING,NO_CONVERT", "integrity,fps",
         "Stream 1080p59.94 with 1024 bytes between the lines in memory on both sides, "
         "then on one side only, and check each byte of the lines.");
TEST_F(SessionVideo, digest_line_gap) {
  static constexpr size_t kGap = 4800 + 1024;
  Loop({Video(kWire10, k10Bit, 1920, 1080, ST_FPS_P59_94, false, kGap)}, 60, 0.9,
       [](const mtl_frame* f, int64_t /*number*/) { EXPECT_EQ(f->linesize[0], kGap); });

  const Stream gap = Video(kWire10, k10Bit, 1920, 1080, ST_FPS_P59_94, false, kGap);
  Stream none = gap;
  none.c.video.linesize = 0;
  Session rx(none, MTL_SESSION_RX);
  Session tx(gap, MTL_SESSION_TX);
  Sender sender(tx, gap);
  EXPECT_EQ(Receiver(rx, none).Get(20).complete, 20);
}

MTL_MARK(
    SessionVideo, one_programme_of_all_media,
    "mtl_session,st20p_tx,st20p_rx,st22p_tx,st22p_rx,st30p_tx,st30p_rx,st40p_tx,"
    "st40p_rx",
    "SESSION_API,USER_PACING,USER_TIMESTAMP,INTERLACED", "integrity,pacing,timing,stats",
    "Send video, compressed video, ANC and audio at 59.94 fps and 50 fields with times "
    "from one start: each frame arrives with its time, and frames of one moment have "
    "the same RTP time.");
TEST_F(SessionVideo, one_programme_of_all_media) {
  MediaTimes({Video(kWire10, k10Bit, 640, 360, ST_FPS_P59_94),
              Compressed(100000, ST22_CODEC_JPEGXS, 1920, 1080, ST_FPS_P59_94),
              Anc(ST_FPS_P59_94), Audio()},
             0);
  /* 1080i is too much for kernel:lo if other programs use its CPUs */
  const bool kernel = mtl_test::is_kernel_loopback(st_test_ctx());
  MediaTimes(
      {Video(kWire10, k10Bit, kernel ? 640 : 1920, kernel ? 360 : 1080, ST_FPS_P50, true),
       Compressed(100000, ST22_CODEC_JPEGXS, 1920, 1080, ST_FPS_P50, true),
       Anc(ST_FPS_P50, true), Audio()},
      MTL_MS(40));
}

MTL_MARK(SessionVideo, converter_plugin_fails, "mtl_session,st20p_tx,st20p_rx,st_plugin",
         "SESSION_API,CONVERTER,PLUGIN_FAULT", "integrity,fps",
         "Let each third frame of a converter plugin fail on both sides at 720p25 and "
         "check that the others arrive with each byte right.");
TEST_F(SessionVideo, converter_plugin_fails) {
  PluginFaults faults;
  faults.fail_interval = 3;
  ConverterPlugin plugin(faults);
  /* 2 of 3 on each side is 4 of 9; the half of it for a busy computer */
  std::vector<Received> got;
  Loop({Video(kPlanar10, k10Bit, 1280, 720, ST_FPS_P25)}, 20, 0.22, nullptr, &got);
  ASSERT_EQ(got.size(), 1u);
  EXPECT_GE(got[0].missing, 15) << "no frame failed";
  EXPECT_GE(ConverterPlugin::frames(), 40) << "MTL did not use the plugin";
}

MTL_MARK(SessionVideo, converter_plugin_is_late,
         "mtl_session,st20p_tx,st20p_rx,st_plugin", "SESSION_API,CONVERTER,PLUGIN_FAULT",
         "integrity,fps",
         "Let each third frame of a converter plugin take 20 ms longer at 1080p59.94 and "
         "check each byte.");
TEST_F(SessionVideo, converter_plugin_is_late) {
  PluginFaults faults;
  faults.timeout_interval = 3;
  faults.timeout_ms = 20;
  ConverterPlugin plugin(faults);
  std::vector<Received> got;
  Loop({Video(kPlanar10, k10Bit, 1920, 1080, ST_FPS_P59_94)}, 60, 0.33, nullptr, &got);
  ASSERT_EQ(got.size(), 1u);
  EXPECT_GE(got[0].longest_wait_ns, MTL_MS(25)) << "no frame was late";
  EXPECT_GE(ConverterPlugin::frames(), 120) << "MTL did not use the plugin";
}

MTL_MARK(SessionVideo, incomplete_frames, "mtl_session,st20p_tx,st20p_rx",
         "SESSION_API,RECEIVE_INCOMPLETE_FRAME", "integrity,api_contract",
         "Lose one packet of each fifth frame on kernel:lo: with INCOMPLETE these frames "
         "come with their cause and all other bytes right, without it they do not come.");
TEST_F(SessionVideo, incomplete_frames) {
  SESSION_REQUIRE_RELAY();
  IncompleteFrames(SmallVideo());
}

/* Works on each port, as nothing is lost: the sender has fewer lines. */
MTL_MARK(
    SessionVideo, half_a_picture_is_incomplete, "mtl_session,st20p_tx,st20p_rx",
    "SESSION_API,RECEIVE_INCOMPLETE_FRAME", "integrity,api_contract",
    "Send 640x180 to a receiver of 640x360: with INCOMPLETE each frame has the cause "
    "PACKET_LOSS and the lines that were sent, without it nothing comes.");
TEST_F(SessionVideo, half_a_picture_is_incomplete) {
  const Stream half = Video(kWire10, k10Bit, 640, 180);
  Stream full = half;
  full.c.video.height = 360;
  Session tx(half, MTL_SESSION_TX);
  Sender sender(tx, half);
  mtl_frame* f = nullptr;
  {
    Session rx(full, MTL_SESSION_RX);
    EXPECT_EQ(mtl_frame_acquire(rx.get(), &f, MTL_MS(500)), -ETIMEDOUT);
    if (f) {
      SESSION_OK(mtl_frame_release(f));
    }
  }
  full.rx_flags = MTL_SESSION_FLAG_INCOMPLETE;
  Session rx(full, MTL_SESSION_RX);
  for (int i = 0; i < 20; i++) {
    SESSION_OK(mtl_frame_acquire(rx.get(), &f, MTL_MS(8000)));
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(f->cause, MTL_CAUSE_PACKET_LOSS);
    EXPECT_EQ(f->data_size, 640u * 360 * 5 / 2);
    mtl_frame sent = *f;
    sent.data_size = sent.buffer_size = 640 * 180 * 5 / 2;
    /* the receiver can start in the middle of the first one */
    if (i) {
      EXPECT_GE(half.content->Read(&sent), 0);
    }
    SESSION_OK(mtl_frame_release(f));
  }
}

MTL_MARK(SessionVideo, retransmit, "mtl_session,st20p_tx,st20p_rx", "SESSION_API,RTCP",
         "integrity,rtcp",
         "Lose 1 of 50 packets on kernel:lo with RETRANSMIT on both sides and check that "
         "the sender sends them again and each frame is complete.");
TEST_F(SessionVideo, retransmit) {
  SESSION_REQUIRE_RELAY();
  Retransmit(SmallVideo());
}
