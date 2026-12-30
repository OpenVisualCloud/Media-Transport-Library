/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <algorithm>

#include "session_harness.hpp"

using namespace session_test;

namespace {

class SessionAudio : public SessionTest {};

using Config = mtl_session_config;

const std::vector<Mistake> kMistakes = {
    {"audio.channels", -EINVAL, [](Config& c) { c.audio.channels = 0; }},
    /* 8 channels of 16 bit and 48 samples are 768 bytes, 16 are too many */
    {"audio.channels", -EINVAL, [](Config& c) { c.audio.channels = 16; }},
    {"audio.fmt", -EINVAL, [](Config& c) { c.audio.fmt = ST30_FMT_MAX; }},
    {"audio.ptime", -EINVAL, [](Config& c) { c.audio.ptime = ST31_PTIME_1_09MS; }},
    {"audio.sampling", -EINVAL, [](Config& c) { c.audio.sampling = ST31_SAMPLING_44K; }},
    {"audio.frame_samples", -EINVAL, [](Config& c) { c.audio.frame_samples = 47; }},
    {"anc.max_size", -EINVAL, [](Config& c) { c.anc.max_size = 100; }},
    {"flags", -EINVAL, [](Config& c) { c.flags = MTL_SESSION_FLAG_RETRANSMIT; }},
};

}  // namespace

/* 10 ms of 48 kHz, 2 channels of 2 bytes */
SESSION_COMMON_CASES(SessionAudio, "st30p_tx,st30p_rx", Audio(), size_t{480} * 2 * 2,
                     kMistakes)

MTL_MARK(
    SessionAudio, digest_s6, "mtl_session,st30p_tx,st30p_rx",
    "SESSION_API,ST30_SUB_MS_PTIME,ST31_AM824", "integrity,fps",
    "Stream PCM8, PCM16, PCM24 and AM824 at 44.1, 48 and 96 kHz with 2 to 8 channels "
    "and check each sample; then PCM24 alone and its rate.");
TEST_F(SessionAudio, digest_s6) {
  Loop({Audio(ST30_FMT_PCM8, 8, ST30_SAMPLING_96K, ST30_PTIME_1MS),
        Audio(ST30_FMT_PCM16, 2, ST30_SAMPLING_48K, ST30_PTIME_1MS),
        Audio(ST30_FMT_PCM24, 4, ST30_SAMPLING_48K, ST30_PTIME_125US)},
       150);
  Loop({Audio(ST31_FMT_AM824, 4, ST31_SAMPLING_44K, ST31_PTIME_1_09MS),
        Audio(ST30_FMT_PCM16, 5, ST30_SAMPLING_96K, ST30_PTIME_1MS),
        Audio(ST30_FMT_PCM24, 7, ST30_SAMPLING_48K, ST30_PTIME_125US)},
       150);
  Loop({Audio(ST30_FMT_PCM24, 8, ST30_SAMPLING_48K, ST30_PTIME_125US)}, 150);
}

MTL_MARK(SessionAudio, digest_each_format, "mtl_session,st30p_tx,st30p_rx",
         "SESSION_API,ST30_SUB_MS_PTIME,ST31_AM824", "integrity",
         "Stream each combination of format, sampling rate and packet time with the most "
         "channels of a packet and check each sample.");
TEST_F(SessionAudio, digest_each_format) {
  int good = 0;
  for (int fmt = 0; fmt < ST30_FMT_MAX; fmt++)
    for (int sampling = 0; sampling < ST30_SAMPLING_MAX; sampling++)
      for (int ptime = 0; ptime < ST30_PTIME_MAX; ptime++) {
        const auto f = static_cast<st30_fmt>(fmt);
        const auto r = static_cast<st30_sampling>(sampling);
        const auto p = static_cast<st30_ptime>(ptime);
        if ((r == ST31_SAMPLING_44K) != (p >= ST31_PTIME_1_09MS)) continue;
        const int channels = std::min(1440 / st30_get_packet_size(f, p, r, 1), 64);
        if (!channels) continue;
        SCOPED_TRACE("fmt " + std::to_string(fmt) + " sampling " +
                     std::to_string(sampling) + " ptime " + std::to_string(ptime) +
                     " channels " + std::to_string(channels));
        const Stream s = Audio(f, static_cast<uint16_t>(channels), r, p, 40);
        Session rx(s, MTL_SESSION_RX);
        Session tx(s, MTL_SESSION_TX);
        Sender sender(tx, s);
        const Received got = Receiver(rx, s).Get(10);
        EXPECT_EQ(got.complete, 10);
        EXPECT_LE(got.missing, 1);
        good++;
      }
  EXPECT_GE(good, 59);
}

/* The pipeline waits at least 50 ms by itself, so short frames do not show whether the
 * session waits. */
MTL_MARK(SessionAudio, free_waits_for_long_frames, "mtl_session,st30p_tx,st30p_rx",
         "SESSION_API,BASE", "integrity,lifecycle",
         "Send 5 audio frames of 200 ms, free the sender at once, and check that each of "
         "them arrives. Repeat it 5 times.");
TEST_F(SessionAudio, free_waits_for_long_frames) {
  FreeWaitsForTheFrames(
      Audio(ST30_FMT_PCM16, 2, ST30_SAMPLING_48K, ST30_PTIME_1MS, 20, 200));
}

MTL_MARK(SessionAudio, incomplete_frames, "mtl_session,st30p_tx,st30p_rx",
         "SESSION_API,RECEIVE_INCOMPLETE_FRAME", "integrity,api_contract",
         "Lose one packet of each fifth frame on kernel:lo: with INCOMPLETE the frame "
         "comes with its "
         "cause and silence for the packet, without it the frame does not come.");
TEST_F(SessionAudio, incomplete_frames) {
  SESSION_REQUIRE_RELAY();
  IncompleteFrames(Audio());
}
