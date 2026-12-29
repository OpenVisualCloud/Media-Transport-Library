/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * ST 2110-20 RX in header split mode, through rv_burst() and the header split
 * burst: the nic writes each payload in place into the frame buffer, the handler checks
 * that it landed where its index says, copies a misplaced marker packet, and counts the
 * frame complete once every packet arrived.
 */

#include <gtest/gtest.h>

#include <string>

#include "session/st20_harness.h"
#include "session/stderr_capture.h"

namespace {

constexpr uint16_t kBpm = 1260; /* ST_VIDEO_BPM_SIZE, the one payload size of a split */
constexpr uint16_t kPgPerPkt = kBpm / 5 * 2; /* row_offset step: pixels of one packet */
constexpr uint32_t kTs = 1000;

ut20_pkt Pkt(int idx, int pkts_per_frame) {
  ut20_pkt p = {};
  p.port = MTL_SESSION_PORT_P;
  p.seq = (uint32_t)idx;
  p.ts = kTs;
  p.row_number = 0;
  p.row_offset = (uint16_t)(idx * kPgPerPkt);
  p.row_length = kBpm;
  p.marker = idx == pkts_per_frame - 1;
  p.fill = (uint8_t)(0x10 * (idx + 1));
  return p;
}

class St20RxHdrSplitTest : public ::testing::Test {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  void Create(int pkts_per_frame, bool pool_ready = true) {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create(1);
    ASSERT_NE(ctx_, nullptr);
    ASSERT_EQ(ut20_ctx_enable_hdr_split(ctx_, pkts_per_frame, pool_ready), 0);
    ut20_ctx_enable_delivery_log(ctx_);
  }
  void TearDown() override {
    ut20_ctx_destroy(ctx_);
  }

  /* feed p with its payload at place `place` of the header split buffer */
  int Feed(const ut20_pkt& p, int place) {
    return ut20_feed_hdr_split_pkt(ctx_, &p, place);
  }

  struct st20_rx_user_stats Stats() {
    struct st20_rx_user_stats us;
    ut20_user_stats(ctx_, &us);
    return us;
  }

  void ExpectOneCompleteFrame(int pkts_per_frame, int pkts_recv) {
    ASSERT_EQ(ut20_delivery_count(ctx_), 1);
    const ut20_delivery* d = ut20_delivery_get(ctx_, 0);
    EXPECT_EQ(d->status, ST_FRAME_STATUS_COMPLETE);
    EXPECT_EQ(d->frame_recv_size, (size_t)pkts_per_frame * kBpm);
    EXPECT_EQ(d->pkts_recv[MTL_SESSION_PORT_P], (uint32_t)pkts_recv);
  }

  /* the delivered frame holds each packet's payload at its place: the log has the first
   * UT20_DELIVERY_BYTES, the buffer the rest (the log zeroes what it copied) */
  void ExpectFrameBytes(int pkts_per_frame) {
    const ut20_delivery* d = ut20_delivery_get(ctx_, 0);
    for (int k = 0; k < pkts_per_frame; k++) {
      const uint8_t* payload = ut20_hdr_split_payload(ctx_, k);
      for (int j = 0; j < kBpm; j++) {
        size_t at = (size_t)k * kBpm + j;
        uint8_t got = at < UT20_DELIVERY_BYTES ? d->bytes[at] : payload[j];
        ASSERT_EQ(got, (uint8_t)(0x10 * (k + 1) + j)) << "pkt " << k << " byte " << j;
      }
    }
  }
};

TEST_F(St20RxHdrSplitTest, SessionTakesTheHeaderSplitBurst) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  EXPECT_EQ(Feed(Pkt(0, 4), 0), 0);
  EXPECT_STREQ(ut20_handle_burst(ctx_), "hdr_split");
}

TEST_F(St20RxHdrSplitTest, FrameInPlaceIsDeliveredComplete) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  for (int i = 0; i < 4; i++) EXPECT_EQ(Feed(Pkt(i, 4), i), 0) << "pkt " << i;

  ASSERT_NO_FATAL_FAILURE(ExpectOneCompleteFrame(4, 4));
  ExpectFrameBytes(4);
  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.common.stat_pkts_received, 4u);
  EXPECT_EQ(us.common.stat_pkts_redundant, 0u);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].packets, 4u);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].err_packets, 0u);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].reordered_packets, 0u);
  EXPECT_EQ(us.stat_pkts_copy_hdr_split, 0u);
  EXPECT_EQ(us.stat_mismatch_hdr_split_frame, 0u);
  EXPECT_EQ(ut20_stat_frames_other_format(ctx_), 0u);
}

TEST_F(St20RxHdrSplitTest, PacketOfADeliveredFrameIsRedundant) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  for (int i = 0; i < 4; i++) EXPECT_EQ(Feed(Pkt(i, 4), i), 0) << "pkt " << i;
  ASSERT_EQ(ut20_delivery_count(ctx_), 1);
  EXPECT_EQ(Feed(Pkt(2, 4), 2), 0) << "the slot of this timestamp has no frame now";

  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.common.stat_pkts_redundant, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 4u);
  EXPECT_EQ(ut20_redundant_error_cnt(ctx_, MTL_SESSION_PORT_P), 1u);
  EXPECT_EQ(ut20_delivery_count(ctx_), 1);
}

TEST_F(St20RxHdrSplitTest, PacketOfAnOlderFrameHasNoSlot) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  ut20_pkt newer = Pkt(0, 4);
  newer.ts = kTs + 3003;
  EXPECT_EQ(Feed(newer, 0), 0);
  EXPECT_EQ(Feed(Pkt(0, 4), 0), -EIO);

  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.stat_pkts_no_slot, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 1u);
}

TEST_F(St20RxHdrSplitTest, FirstPacketOffTheFrameStartDrops) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  EXPECT_EQ(Feed(Pkt(1, 4), 1), -EIO) << "line 0 offset 0 must come first";

  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.stat_pkts_idx_dropped, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 0u);
}

TEST_F(St20RxHdrSplitTest, FrameStartOffAFrameBoundaryIsCounted) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  EXPECT_EQ(Feed(Pkt(0, 4), 1), 0) << "the buffer holds frames from place 0, 4, ...";

  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.stat_mismatch_hdr_split_frame, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 1u);
}

TEST_F(St20RxHdrSplitTest, RepeatedPacketCountsAsRedundant) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  EXPECT_EQ(Feed(Pkt(0, 4), 0), 0);
  EXPECT_EQ(Feed(Pkt(1, 4), 1), 0);
  EXPECT_EQ(Feed(Pkt(1, 4), 1), 0) << "the redundant packet";
  EXPECT_EQ(Feed(Pkt(2, 4), 2), 0);
  EXPECT_EQ(Feed(Pkt(3, 4), 3), 0);

  /* the frame reports the redundant packet among the ones its port received */
  ASSERT_NO_FATAL_FAILURE(ExpectOneCompleteFrame(4, 5));
  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.common.stat_pkts_redundant, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 4u);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].packets, 5u);
}

TEST_F(St20RxHdrSplitTest, ReorderedPacketIsCounted) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  for (int i : {0, 2, 1, 3}) EXPECT_EQ(Feed(Pkt(i, 4), i), 0) << "pkt " << i;

  ASSERT_NO_FATAL_FAILURE(ExpectOneCompleteFrame(4, 4));
  ExpectFrameBytes(4);
  EXPECT_EQ(Stats().common.port[MTL_SESSION_PORT_P].reordered_packets, 1u);
}

TEST_F(St20RxHdrSplitTest, PacketOutOfTheBitmapDrops) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  EXPECT_EQ(Feed(Pkt(0, 4), 0), 0);
  ut20_pkt p = Pkt(1, 4);
  p.seq = 8; /* the 4 packet frame has an 8 bit bitmap */
  EXPECT_EQ(Feed(p, 1), -EIO);

  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.stat_pkts_idx_oo_bitmap, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 1u);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].err_packets, 1u);
  EXPECT_EQ(ut20_delivery_count(ctx_), 0);
}

TEST_F(St20RxHdrSplitTest, PayloadBeyondTheFrameDrops) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  EXPECT_EQ(Feed(Pkt(0, 4), 0), 0);
  ut20_pkt p = Pkt(1, 4);
  p.row_offset = 4 * kPgPerPkt; /* starts at the end of the frame */
  EXPECT_EQ(Feed(p, 1), -EIO);

  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.stat_pkts_offset_dropped, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 1u);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].err_packets, 1u);
}

/* A stream of twice the width: the second half of its line is not the next line. */
TEST_F(St20RxHdrSplitTest, WiderPictureIsNeverComplete) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  ut20_ctx_set_hdr_split_lines(ctx_, 2);
  for (int i = 0; i < 8; i++) {
    ut20_pkt p = Pkt(i % 4, 8);
    p.seq = (uint32_t)i;
    p.row_number = (uint16_t)(i / 4);
    p.marker = i == 7 ? UT20_MARKER_ON : UT20_MARKER_OFF;
    EXPECT_EQ(Feed(p, i), i % 4 < 2 ? 0 : -EIO) << "pkt " << i;
  }
  ut20_pkt next = Pkt(0, 8);
  next.seq = 8;
  next.ts += 3600;
  EXPECT_EQ(Feed(next, 8), 0);

  EXPECT_EQ(ut20_delivery_count(ctx_), 0);
  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.stat_pkts_offset_dropped, 4u);
  EXPECT_EQ(us.stat_frames_incomplete, 1u);
  EXPECT_EQ(us.common.stat_pkts_unrecovered, 0u);
}

/* A sender without markers loses the frame that shows it. Its last packet is full, as
 * only a marker packet may be short here. */
TEST_F(St20RxHdrSplitTest, NoMarkerCostsTheFirstFrame) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  for (int frame = 0; frame < 4; frame++) {
    for (int i = 0; i < 4; i++) {
      ut20_pkt p = Pkt(i, 4);
      p.seq = (uint32_t)(frame * 4 + i);
      p.ts += (uint32_t)frame * 3600;
      p.marker = UT20_MARKER_OFF;
      EXPECT_EQ(Feed(p, i), 0);
    }
    EXPECT_EQ(ut20_delivery_count(ctx_), frame);
  }
}

/* The marker shows a smaller picture here too: 3 packets, or a line end too early. */
TEST_F(St20RxHdrSplitTest, StatsNameASmallerPicture) {
  for (int pkts : {3, 4}) {
    ut20_ctx_destroy(ctx_);
    ctx_ = nullptr;
    ASSERT_NO_FATAL_FAILURE(Create(4));
    for (int frame = 0; frame < 4; frame++) {
      for (int i = 0; i < pkts; i++) {
        ut20_pkt p = Pkt(i, pkts);
        p.seq = (uint32_t)(frame * pkts + i);
        p.ts += (uint32_t)frame * 3600;
        p.marker = i == pkts - 1 ? UT20_MARKER_ON : UT20_MARKER_OFF;
        if (i == 3) p.row_length = kBpm / 2;
        EXPECT_EQ(Feed(p, i), 0);
      }
    }
    std::string log = ut_session::capture_stderr([this] { ut20_invoke_rv_stat(ctx_); });
    EXPECT_NE(log.find("no complete frame"), std::string::npos) << pkts;
  }
}

/* A packet dropped for its row is not marked as received, so its good copy is taken. */
TEST_F(St20RxHdrSplitTest, GoodCopyAfterARowBelowThePictureCompletes) {
  for (bool interlaced : {false, true}) {
    SCOPED_TRACE(interlaced ? "second field" : "progressive");
    ut20_ctx_destroy(ctx_);
    ctx_ = nullptr;
    ASSERT_NO_FATAL_FAILURE(Create(4));
    ut20_ctx_set_hdr_split_lines(ctx_, 2);
    ut20_ctx_set_interlaced(ctx_, interlaced);
    const uint16_t field = interlaced ? 0x8000 : 0;
    for (int i = 0; i < 4; i++) {
      ut20_pkt p = Pkt(i, 4);
      p.row_offset = (uint16_t)(i % 2 * kPgPerPkt);
      if (i == 2) {
        p.row_number = 2 | field;
        EXPECT_EQ(Feed(p, i), -EIO);
      }
      p.row_number = (uint16_t)(i / 2) | field;
      EXPECT_EQ(Feed(p, i), 0) << "pkt " << i;
    }

    ExpectOneCompleteFrame(4, 4);
    EXPECT_EQ(Stats().stat_pkts_offset_dropped, 1u);
  }
}

TEST_F(St20RxHdrSplitTest, ShortPacketBeforeTheMarkerDrops) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  EXPECT_EQ(Feed(Pkt(0, 4), 0), 0);
  ut20_pkt p = Pkt(1, 4);
  p.row_length = kBpm / 2;
  EXPECT_EQ(Feed(p, 1), -EIO);
  EXPECT_EQ(Stats().stat_pkts_not_bpm, 1u);
}

/* a pkt whose payload is not as long as its header declares; it would complete the frame
 * with bytes the nic never wrote */
struct WrongLen {
  const char* name;
  bool continuation; /* two rows of half the payload each */
  int off;           /* bytes the payload is longer than declared */
};
class St20RxHdrSplitLenTest : public St20RxHdrSplitTest,
                              public ::testing::WithParamInterface<WrongLen> {};

TEST_P(St20RxHdrSplitLenTest, OnlyAPayloadOfTheDeclaredLengthCompletesTheFrame) {
  ASSERT_NO_FATAL_FAILURE(Create(2));
  EXPECT_EQ(Feed(Pkt(0, 2), 0), 0);
  ut20_pkt p = Pkt(1, 2);
  if (GetParam().continuation) {
    p.row_offset |= 0x8000; /* the continuation bit */
    p.row_length = kBpm / 2;
    p.row2_length = kBpm / 2;
  }

  p.data_len = (uint16_t)(kBpm + GetParam().off);
  EXPECT_EQ(Feed(p, 1), -EIO);
  EXPECT_EQ(Stats().stat_pkts_wrong_len_dropped, 1u);
  EXPECT_EQ(ut20_delivery_count(ctx_), 0);

  /* the dropped pkt took no index: a good copy of it completes the frame */
  p.data_len = kBpm;
  EXPECT_EQ(Feed(p, 1), 0);
  EXPECT_EQ(Stats().stat_pkts_wrong_len_dropped, 1u);
  ASSERT_NO_FATAL_FAILURE(ExpectOneCompleteFrame(2, 2));
  ExpectFrameBytes(2);
}

INSTANTIATE_TEST_SUITE_P(Lengths, St20RxHdrSplitLenTest,
                         ::testing::Values(WrongLen{"Short", false, -100},
                                           WrongLen{"Long", false, 1},
                                           WrongLen{"ShortContinuation", true, -100},
                                           WrongLen{"LongContinuation", true, 1}),
                         [](const ::testing::TestParamInfo<WrongLen>& info) {
                           return info.param.name;
                         });

/* header split does not strip the flags of a row length, so they count as length */
TEST_F(St20RxHdrSplitTest, ARowLengthWithAFlagIsAWrongLength) {
  constexpr uint16_t kRetransmit = 0x1 << 14, kUserMeta = 0x1 << 15;
  ASSERT_NO_FATAL_FAILURE(Create(2));
  EXPECT_EQ(Feed(Pkt(0, 2), 0), 0);
  uint64_t dropped = 0;
  for (uint16_t flag : {kRetransmit, kUserMeta}) {
    for (bool second_row : {false, true}) {
      ut20_pkt p = Pkt(1, 2);
      p.data_len = kBpm;
      if (second_row) {
        p.row_offset |= 0x8000; /* the continuation bit */
        p.row_length = kBpm / 2;
        p.row2_length = kBpm / 2;
      }
      (second_row ? p.row2_length : p.row_length) |= flag;

      EXPECT_EQ(Feed(p, 1), -EIO) << "flag " << flag << " second row " << second_row;
      EXPECT_EQ(Stats().stat_pkts_wrong_len_dropped, ++dropped);
    }
  }
}

TEST_F(St20RxHdrSplitTest, MisplacedMarkerPacketIsCopied) {
  ASSERT_NO_FATAL_FAILURE(Create(2));
  EXPECT_EQ(Feed(Pkt(0, 2), 0), 0);
  EXPECT_EQ(Feed(Pkt(1, 2), 5), 0) << "the marker packet landed at place 5";

  ASSERT_NO_FATAL_FAILURE(ExpectOneCompleteFrame(2, 2));
  ExpectFrameBytes(2);
  EXPECT_EQ(Stats().stat_pkts_copy_hdr_split, 1u);
}

TEST_F(St20RxHdrSplitTest, MisplacedPacketDrops) {
  ASSERT_NO_FATAL_FAILURE(Create(4));
  EXPECT_EQ(Feed(Pkt(0, 4), 0), 0);
  EXPECT_EQ(Feed(Pkt(1, 4), 5), -EIO);

  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.stat_pkts_wrong_payload_hdr_split, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 1u);
}

TEST_F(St20RxHdrSplitTest, PoolNotReadyDrops) {
  ASSERT_NO_FATAL_FAILURE(Create(4, false));
  EXPECT_EQ(Feed(Pkt(0, 4), 0), -EINVAL);

  struct st20_rx_user_stats us = Stats();
  EXPECT_EQ(us.stat_pkts_no_slot, 1u);
  EXPECT_EQ(us.common.stat_pkts_received, 0u);
  EXPECT_EQ(us.common.port[MTL_SESSION_PORT_P].err_packets, 1u);
}

}  // namespace
