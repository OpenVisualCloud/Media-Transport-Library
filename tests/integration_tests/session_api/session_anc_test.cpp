/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session_harness.hpp"

using namespace session_test;

namespace {

class SessionAnc : public SessionTest {};

using Config = mtl_session_config;

const std::vector<Mistake> kMistakes = {
    {"anc.fps", -EINVAL, [](Config& c) { c.anc.fps = {23, 1}; }},
    {"anc.max_size", -EINVAL, [](Config& c) { c.anc.max_size = 65536; }},
    {"video.width", -EINVAL, [](Config& c) { c.video.width = 1920; }},
    {"interlaced counts fields: 1080i50 is 50/1", -EINVAL,
     [](Config& c) {
       c.anc.fps = {25, 1};
       c.anc.interlaced = true;
     }},
    {"flags", -EINVAL, [](Config& c) { c.flags = MTL_SESSION_FLAG_RETRANSMIT; }},
};

}  // namespace

SESSION_COMMON_CASES(SessionAnc, "st40p_tx,st40p_rx", Anc(), 8192, kMistakes)
SESSION_SLOW_SENDER_CASE(SessionAnc, "st40p_tx,st40p_rx", Anc())

MTL_MARK(SessionAnc, digest, "mtl_session,st40p_tx,st40p_rx", "SESSION_API",
         "integrity,fps",
         "Stream 59.94 fps ANC with 1 to 5 packets of data in a frame and check each "
         "field of st40_meta, each byte and the frame rate.");
TEST_F(SessionAnc, digest) {
  Stream s = Anc();
  s.c.anc.max_size = 1536;
  Loop({s}, 120);
}

MTL_MARK(SessionAnc, digest_interlaced, "mtl_session,st40p_tx,st40p_rx",
         "SESSION_API,INTERLACED", "integrity,fps",
         "Stream ANC of 50 fields each second and check each byte and second_field.");
TEST_F(SessionAnc, digest_interlaced) {
  Loop({Anc(ST_FPS_P50, true)}, 100);
}

MTL_MARK(SessionAnc, frames_without_data, "mtl_session,st40p_tx,st40p_rx", "SESSION_API",
         "integrity,api_contract",
         "Submit frames without data: each arrives as a complete frame with no data.");
TEST_F(SessionAnc, frames_without_data) {
  const Stream s = Anc();
  Session rx(s, MTL_SESSION_RX);
  Session tx(s, MTL_SESSION_TX);
  mtl_frame* f = nullptr;
  for (int i = 0; i < 10; i++) {
    SESSION_OK(mtl_frame_acquire(tx.get(), &f, MTL_MS(8000)));
    ASSERT_NE(f, nullptr);
    SESSION_OK(mtl_frame_submit(tx.get(), f, 0));
    SESSION_OK(mtl_frame_release(f));
    const int ret = mtl_frame_acquire(rx.get(), &f, MTL_MS(1000));
    EXPECT_EQ(ret, 0) << "frame " << i;
    if (ret) continue;
    EXPECT_EQ(f->cause, MTL_CAUSE_NONE);
    EXPECT_EQ(f->anc_meta_num, 0u);
    EXPECT_EQ(f->data_size, 0u);
    EXPECT_EQ(f->pkts_missing, 0u);
    SESSION_OK(mtl_frame_release(f));
  }
}

/* MTL sends a frame as one packet, so a lost packet is a lost frame. But a sender that
 * does not mark the end is a case of its own. */
MTL_MARK(SessionAnc, frames_without_an_end, "mtl_session,st40p_tx,st40p_rx",
         "SESSION_API,RECEIVE_INCOMPLETE_FRAME", "integrity,api_contract",
         "Take the marker bit from each fifth frame on kernel:lo: the frame comes with "
         "the cause PACKET_LOSS and all of its data, also without INCOMPLETE.");
TEST_F(SessionAnc, frames_without_an_end) {
  SESSION_REQUIRE_RELAY();
  for (uint32_t flags : {0u, MTL_SESSION_FLAG_INCOMPLETE}) {
    SCOPED_TRACE(flags ? "with INCOMPLETE" : "without INCOMPLETE");
    Stream s = Anc();
    s.rx_flags = flags;
    Relay relay(&s, [](int frame, int /*pkt*/, uint8_t* rtp) {
      if (frame % 5 == 2) rtp[1] &= 0x7f;
      return true;
    });
    Session rx(s, MTL_SESSION_RX);
    Session tx(s, MTL_SESSION_TX);
    Sender sender(tx, s);
    const Received got = Receiver(rx, s).Get(50);
    EXPECT_EQ(got.incomplete, 10);
    EXPECT_EQ(got.complete, 40);
    EXPECT_EQ(got.missing, 0);
  }
}
