/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <mutex>

#include "session_harness.hpp"

using namespace session_test;

namespace {

class SessionCompressed : public SessionTest {};

using Config = mtl_session_config;

const std::vector<Mistake> kMistakes = {
    {"video.width", -EINVAL, [](Config& c) { c.video.width = 0; }},
    {"video.fps", -EINVAL, [](Config& c) { c.video.fps = ST_FPS_MAX; }},
    {"video.wire_fmt", -EINVAL,
     [](Config& c) { c.video.wire_fmt = ST20_FMT_YUV_422_8BIT; }},
    {"codec.codec", -EINVAL, [](Config& c) { c.codec.codec = ST22_CODEC_H264_CBR; }},
    {"codec.codestream_size", -EINVAL, [](Config& c) { c.codec.codestream_size = 0; }},
    {"codec.threads", -EINVAL, [](Config& c) { c.codec.threads = 2; }},
    {"frame_count", -EINVAL, [](Config& c) { c.frame_count = ST22_FB_MAX_COUNT + 1; }},
    {"flags", -EINVAL, [](Config& c) { c.flags = MTL_SESSION_FLAG_TIMING_PARSER; }},
    /* pixels, but no codec plugin is there */
    {"log", -EIO, [](Config& c) { c.video.frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE; }},
};

/* The bytes of a 1080p picture in YUV422P10LE, and in YUV422P8. */
constexpr size_t kPicture10 = size_t{1920} * 1080 * 4;
constexpr size_t kPicture8 = size_t{1920} * 1080 * 2;

}  // namespace

SESSION_COMMON_CASES(SessionCompressed, "st22p_tx,st22p_rx", Compressed(), 100000,
                     kMistakes)
SESSION_SLOW_SENDER_CASE(SessionCompressed, "st22p_tx,st22p_rx", Compressed())

MTL_MARK(
    SessionCompressed, digest_codestream_s2, "mtl_session,st22p_tx,st22p_rx",
    "SESSION_API,DERIVE", "integrity,fps",
    "Stream 1080p59.94 JPEG XS and 1080p50 H.264 codestreams whose size changes with "
    "each frame, and check each byte, the size and the frame rate.");
TEST_F(SessionCompressed, digest_codestream_s2) {
  Loop({Compressed(size_t{1920} * 1080 / 5, ST22_CODEC_JPEGXS, 1920, 1080, ST_FPS_P59_94),
        Compressed(size_t{1920} * 1080 / 8, ST22_CODEC_H264_CBR, 1920, 1080, ST_FPS_P50)},
       100);
}

MTL_MARK(SessionCompressed, digest_codestream_1080i, "mtl_session,st22p_tx,st22p_rx",
         "SESSION_API,DERIVE,INTERLACED,NO_BOXES", "integrity,fps",
         "Stream 1080i59.94 JPEG XS codestreams with and without the boxes of ST 2110-22 "
         "and check each byte, the size, second_field and the rate.");
TEST_F(SessionCompressed, digest_codestream_1080i) {
  for (bool no_boxes : {false, true}) {
    SCOPED_TRACE(no_boxes ? "without boxes" : "with boxes");
    Stream s = Compressed(200000, ST22_CODEC_JPEGXS, 1920, 1080, ST_FPS_P59_94, true);
    s.c.codec.no_boxes = no_boxes;
    Loop({s}, 60);
  }
}

MTL_MARK(SessionCompressed, second_field_after_a_release, "mtl_session,st22p_tx,st22p_rx",
         "SESSION_API,DERIVE,INTERLACED", "integrity,api_contract",
         "Release frames of a 1080i50 sender without a submit in between and check that "
         "each received frame has the second_field of its submit.");
TEST_F(SessionCompressed, second_field_after_a_release) {
  SecondFieldAfterARelease(
      Compressed(200000, ST22_CODEC_JPEGXS, 1920, 1080, ST_FPS_P50, true));
}

MTL_MARK(SessionCompressed, digest_plugin_s2, "mtl_session,st22p_tx,st22p_rx,st22_codec",
         "SESSION_API,CODEC_PLUGIN", "integrity,fps",
         "Stream 1080p59.94 and 1080p50 YUV422P10LE through a codec plugin that waits in "
         "the library, and check the bytes that it keeps and the frame rate.");
TEST_F(SessionCompressed, digest_plugin_s2) {
  PluginFaults faults;
  faults.block_get = true;
  CodecPlugin plugin(faults);
  std::vector<Stream> streams = {
      CompressedPixels(kPicture10 / 10, ST22_CODEC_JPEGXS, ST_FRAME_FMT_YUV422PLANAR10LE,
                       1920, 1080, ST_FPS_P59_94),
      CompressedPixels(kPicture10 / 16),
  };
  streams[0].c.ssrc = 778899;
  streams[0].c.codec.threads = 2;
  Loop(streams, 100);
}

MTL_MARK(SessionCompressed, digest_plugin_1080i,
         "mtl_session,st22p_tx,st22p_rx,st22_codec",
         "SESSION_API,CODEC_PLUGIN,INTERLACED", "integrity,fps",
         "Stream 1080i59.94 YUV422P10LE through a codec plugin and check the bytes that "
         "it keeps, second_field and the rate.");
TEST_F(SessionCompressed, digest_plugin_1080i) {
  CodecPlugin plugin;
  Loop({CompressedPixels(kPicture10 / 2 / 10, ST22_CODEC_JPEGXS,
                         ST_FRAME_FMT_YUV422PLANAR10LE, 1920, 1080, ST_FPS_P59_94, true)},
       100);
}

MTL_MARK(SessionCompressed, digest_plugin_4k, "mtl_session,st22p_tx,st22p_rx,st22_codec",
         "SESSION_API,CODEC_PLUGIN", "integrity,fps",
         "Stream 2160p59.94, on kernel:lo 2160p25, YUV422P10LE through a codec plugin "
         "and check the bytes that it keeps and the frame rate.");
TEST_F(SessionCompressed, digest_plugin_4k) {
  CodecPlugin plugin;
  /* the plugin is too slow for 59.94 fps if other programs use the CPUs of kernel:lo */
  const st_fps fps =
      mtl_test::is_kernel_loopback(st_test_ctx()) ? ST_FPS_P25 : ST_FPS_P59_94;
  Loop({CompressedPixels(kPicture10 * 4 / 20, ST22_CODEC_JPEGXS,
                         ST_FRAME_FMT_YUV422PLANAR10LE, 3840, 2160, fps)},
       100);
}

MTL_MARK(SessionCompressed, plugin_changes_the_size,
         "mtl_session,st22p_tx,st22p_rx,st22_codec", "SESSION_API,CODEC_PLUGIN,RAND_SIZE",
         "integrity,fps",
         "Stream 1080p50 YUV422P8 through an H.264 plugin that makes each codestream of "
         "another size, and check that the decoder gets each size.");
TEST_F(SessionCompressed, plugin_changes_the_size) {
  PluginFaults faults;
  faults.change_size = true;
  CodecPlugin plugin(faults);
  std::mutex lock;
  std::set<size_t> sizes;
  Loop({CompressedPixels(kPicture8 / 5, ST22_CODEC_H264_CBR, ST_FRAME_FMT_YUV422PLANAR8)},
       60, 0.9, [&](const mtl_frame* f, int64_t /*number*/) {
         std::lock_guard<std::mutex> guard(lock);
         sizes.insert(CodecPlugin::CodestreamSize(f));
       });
  EXPECT_EQ(sizes.size(), 7u);
}

MTL_MARK(SessionCompressed, plugin_fails, "mtl_session,st22p_tx,st22p_rx,st22_codec",
         "SESSION_API,CODEC_PLUGIN,FAULT_INJECTION", "integrity,fps",
         "Let each third frame of the encoder and each fourth of the decoder fail at "
         "1080p59.94 and check that the others arrive with the right bytes.");
TEST_F(SessionCompressed, plugin_fails) {
  PluginFaults faults;
  faults.fail_interval = 3;
  CodecPlugin plugin(faults);
  std::vector<Received> got;
  /* 2 of 3, then 3 of 4, is a half; a half of it for a busy computer */
  Loop({CompressedPixels(kPicture10 / 10, ST22_CODEC_JPEGXS,
                         ST_FRAME_FMT_YUV422PLANAR10LE, 1920, 1080, ST_FPS_P59_94)},
       50, 0.25, nullptr, &got);
  ASSERT_EQ(got.size(), 1u);
  EXPECT_GE(got[0].missing, 30) << "no frame failed";
}

MTL_MARK(SessionCompressed, plugin_is_late, "mtl_session,st22p_tx,st22p_rx,st22_codec",
         "SESSION_API,CODEC_PLUGIN,FAULT_INJECTION", "integrity,fps",
         "Let each third frame of a codec plugin take 20 ms longer at 1080p59.94 and "
         "check the bytes that it keeps.");
TEST_F(SessionCompressed, plugin_is_late) {
  PluginFaults faults;
  faults.timeout_interval = 3;
  faults.timeout_ms = 20;
  faults.block_get = true;
  CodecPlugin plugin(faults);
  std::vector<Received> got;
  Loop({CompressedPixels(kPicture10 / 10, ST22_CODEC_JPEGXS,
                         ST_FRAME_FMT_YUV422PLANAR10LE, 1920, 1080, ST_FPS_P59_94)},
       60, 0.33, nullptr, &got);
  ASSERT_EQ(got.size(), 1u);
  EXPECT_GE(got[0].longest_wait_ns, MTL_MS(25)) << "no frame was late";
}

MTL_MARK(SessionCompressed, plugin_late_frames,
         "mtl_session,st22p_tx,st22p_rx,st22_codec",
         "SESSION_API,CODEC_PLUGIN,USER_PACING,DROP_WHEN_LATE", "integrity,timing,stats",
         "The same as late_frames through a codec plugin at 720p25.");
TEST_F(SessionCompressed, plugin_late_frames) {
  CodecPlugin plugin;
  LateFrames(CompressedPixels(100000, ST22_CODEC_JPEGXS, ST_FRAME_FMT_YUV422PLANAR10LE,
                              1280, 720, ST_FPS_P25));
}

MTL_MARK(SessionCompressed, incomplete_frames, "mtl_session,st22p_tx,st22p_rx",
         "SESSION_API,DERIVE,RECEIVE_INCOMPLETE_FRAME", "integrity,api_contract",
         "Lose one packet of each fifth codestream on kernel:lo: with INCOMPLETE these "
         "frames come with their cause and all other bytes right, without it not.");
TEST_F(SessionCompressed, incomplete_frames) {
  SESSION_REQUIRE_RELAY();
  IncompleteFrames(Compressed());
}

MTL_MARK(SessionCompressed, retransmit, "mtl_session,st22p_tx,st22p_rx",
         "SESSION_API,DERIVE,RTCP", "integrity,rtcp",
         "Lose 1 of 50 packets on kernel:lo with RETRANSMIT on both sides and check that "
         "the sender sends them again and each frame is complete.");
TEST_F(SessionCompressed, retransmit) {
  SESSION_REQUIRE_RELAY();
  Retransmit(Compressed(200000));
}
