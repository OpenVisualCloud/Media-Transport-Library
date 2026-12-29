/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * When an ST 2110-20 frame is complete: it has exactly its bytes and the packet with the
 * rtp marker. The exception for a sender without markers, and streams of another picture
 * size; St20OtherSenderTest sends the common ones with the production sender.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "session/st20/st20_rx_test_base.h"
#include "session/stderr_capture.h"

/* a 16x4 session, one packet a line */
class St20RxFrameCompleteTest : public St20RxBaseTest {
 protected:
  static constexpr int kWidth = 16;
  static constexpr int kLines = 4;

  int num_port() const override {
    return 1;
  }
  int pkts_per_frame() const override {
    return kLines;
  }

  /* the next frame of a sender, at most pixels in a packet, the marker on the last */
  std::vector<ut20_pkt> Picture(int width = kWidth, int height = kLines,
                                int pixels = kWidth) {
    std::vector<ut20_pkt> pkts;
    ts_ += 1000;
    for (int row = 0; row < height; row++) {
      for (int off = 0; off < width; off += pixels) {
        ut20_pkt p = {};
        p.seq = seq_++;
        p.ts = ts_;
        p.row_number = (uint16_t)row;
        p.row_offset = (uint16_t)off;
        p.row_length = (uint16_t)(std::min(pixels, width - off) * 5 / 2);
        p.marker = UT20_MARKER_OFF;
        pkts.push_back(p);
      }
    }
    pkts.back().marker = UT20_MARKER_ON;
    return pkts;
  }
  static std::vector<ut20_pkt> NoMarker(std::vector<ut20_pkt> pkts) {
    for (ut20_pkt& p : pkts) p.marker = UT20_MARKER_OFF;
    return pkts;
  }
  static std::vector<ut20_pkt> NoLast(std::vector<ut20_pkt> pkts) {
    pkts.pop_back();
    return pkts;
  }
  /* returns how many frames these packets complete */
  int Feed(std::vector<ut20_pkt> pkts, uint8_t port = MTL_SESSION_PORT_P) {
    const int before = frames_received();
    for (ut20_pkt& p : pkts) p.port = port;
    ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), 32);
    return frames_received() - before;
  }
  bool StatWarns() {
    return ut_session::capture_stderr([this] {
             ut20_invoke_rv_stat(ctx_);
           }).find("does not send 16x4p ST20_FMT_YUV_422_10BIT") != std::string::npos;
  }

  uint32_t seq_ = 100;
  uint32_t ts_ = 0;
};

class St20RxFrameCompleteTwoPortsTest : public St20RxFrameCompleteTest {
 protected:
  int num_port() const override {
    return 2;
  }
};

/* Packets that start in the picture and end right of it bring more bytes than it has. */
TEST_F(St20RxFrameCompleteTest, BiggerPictureGivesCorruptedFrames) {
  ut20_ctx_receive_incomplete_frames(ctx_);
  ut20_ctx_enable_delivery_log(ctx_);
  for (int i = 0; i < 4; i++) Feed(Picture(32, 8, 24));
  ASSERT_EQ(ut20_delivery_count(ctx_), 3) << "the last one is still open";
  for (int i = 0; i < 3; i++) {
    const struct ut20_delivery* d = ut20_delivery_get(ctx_, i);
    EXPECT_EQ(d->status, ST_FRAME_STATUS_CORRUPTED);
    EXPECT_LE(d->frame_recv_size, d->frame_total_size);
  }
}

/* With DMA copies, a full frame ends in the tasklet visit that finds them done. */
TEST_F(St20RxFrameCompleteTest, BiggerPictureByDmaIsNeverComplete) {
  ut20_ctx_enable_dma(ctx_);
  for (int i = 0; i < 3; i++) {
    for (const ut20_pkt& pkt : Picture(32, 8)) {
      Feed({pkt});
      ut20_session_visit(ctx_);
    }
  }
  EXPECT_EQ(ut20_dma_copies(ctx_), 3u * 4);
  EXPECT_EQ(frames_received(), 0);
  EXPECT_EQ(offset_dropped(), 3u * 12);
}

/* With padded lines, the end of a line that is too long lands in the padding. */
TEST_F(St20RxFrameCompleteTest, WiderPictureOnPaddedLinesIsNeverComplete) {
  ut20_ctx_set_linesize(ctx_, 80);
  for (int i = 0; i < 3; i++) EXPECT_EQ(Feed(Picture(24)), 0);
  EXPECT_EQ(offset_dropped(), 3u * 4);
}

/* When the marker packet is lost, the packets outside or the bytes show the picture. */
TEST_F(St20RxFrameCompleteTest, BiggerPictureWithALostMarkerIsNoException) {
  for (int i = 0; i < 3; i++) {
    EXPECT_EQ(Feed(NoLast(Picture(kWidth, 6))), 0);
    EXPECT_EQ(Feed(Picture(kWidth, 6)), 0);
    EXPECT_EQ(Feed(NoLast(Picture(24, kLines, 12))), 0);
    EXPECT_EQ(Feed(Picture(24, kLines, 12)), 0);
  }
}

/* A wider picture fills each line of a slice, but with the wrong pixels. */
TEST_F(St20RxFrameCompleteTest, WiderPictureGivesNoSlice) {
  ut20_ctx_enable_slice(ctx_, 2);
  Feed(Picture(32, 8));
  EXPECT_EQ(ut20_slice_event_count(ctx_), 0);
  EXPECT_EQ(Feed(Picture()), 1);
  EXPECT_EQ(ut20_slice_event_count(ctx_), 2);
}

/* A frame can have all its bytes and still not be complete: only the status tells. */
TEST_F(St20RxFrameCompleteTest, OnlyTheStatusTells) {
  ut20_ctx_receive_incomplete_frames(ctx_);
  ut20_ctx_enable_delivery_log(ctx_);
  Feed(NoMarker(Picture()));
  Feed(Picture());
  ASSERT_EQ(ut20_delivery_count(ctx_), 2);
  const struct ut20_delivery* d = ut20_delivery_get(ctx_, 0);
  EXPECT_EQ(d->status, ST_FRAME_STATUS_CORRUPTED);
  EXPECT_EQ(d->frame_recv_size, d->frame_total_size);
}

/* The periodic stats name another picture when at least 3 frames, and more than half of
 * the incomplete ones, show it. */
TEST_F(St20RxFrameCompleteTest, StatsNameAnotherPicture) {
  const int sizes[][2] = {{32, 8}, {24, 4}, {16, 5}, {8, 4}, {16, 3}, {14, 4}};
  for (const auto& size : sizes) {
    SCOPED_TRACE(std::to_string(size[0]) + "x" + std::to_string(size[1]));
    TearDown();
    SetUp();
    for (int i = 0; i < 2; i++) Feed(Picture(size[0], size[1]));
    Feed({Picture()[0]}); /* ends the frame before it */
    EXPECT_FALSE(StatWarns()) << "2 frames";
    for (int i = 0; i < 3; i++) Feed(Picture(size[0], size[1]));
    EXPECT_TRUE(StatWarns()) << "3 of 3 or 4";
    EXPECT_FALSE(StatWarns()) << "nothing new";
    for (int i = 0; i < 5; i++) Feed(Picture(size[0], size[1]));
    EXPECT_EQ(Feed(Picture()), 1);
    EXPECT_FALSE(StatWarns()) << "a frame was complete";
  }
}

/* Loss does not hide it, also when each frame lost packets. */
TEST_F(St20RxFrameCompleteTest, StatsNameAnotherPictureWithLoss) {
  for (int width : {32, 8}) {
    for (int i = 0; i < 20; i++) {
      std::vector<ut20_pkt> pkts = Picture(width, width / 4 + 2 * (width < 16));
      pkts.erase(pkts.begin() + i % (int)pkts.size());
      Feed(pkts);
    }
    EXPECT_TRUE(StatWarns()) << width;
  }
}

/* A sender of the right picture has damaged packets now and then and no complete frame,
 * as there is loss in each frame, or as it stops. */
TEST_F(St20RxFrameCompleteTest, StatsDoNotNameThePictureForDamagedPackets) {
  for (int damaged : {1, 2, 9, 10}) {
    SCOPED_TRACE(damaged);
    TearDown();
    SetUp();
    const int frames = damaged < 3 ? damaged : 20;
    for (int i = 0; i < frames; i++) {
      std::vector<ut20_pkt> pkts = Picture();
      pkts.erase(pkts.begin() + 1);
      if (i < damaged) pkts[1].row_offset = 640;
      Feed(pkts);
    }
    Feed(NoLast(Picture()));
    EXPECT_FALSE(StatWarns());
  }
}

/* A frame counts once, however many of its packets show another format. */
TEST_F(St20RxFrameCompleteTest, StatsCountAFrameOnce) {
  std::vector<ut20_pkt> pkts = Picture(24, 3, 12); /* refused ones, and a wrong marker */
  pkts[0].marker = pkts[2].marker = UT20_MARKER_ON;
  pkts[4].marker = UT20_MARKER_ON;
  Feed(pkts);
  EXPECT_EQ(ut20_stat_frames_other_format(ctx_), 1u) << "wrong markers";
  pkts = Picture(32, 3);
  pkts[4].marker = UT20_MARKER_ON;
  Feed(pkts);
  EXPECT_EQ(ut20_stat_frames_other_format(ctx_), 2u) << "refused, then a wrong marker";
  Feed({Picture()[0]}); /* ends the frame before it */
  EXPECT_FALSE(StatWarns()) << "2 frames";
}

/* The frames before a reset of the statistics do not count after it. */
TEST_F(St20RxFrameCompleteTest, StatsResetClearsTheOtherPicture) {
  for (int i = 0; i < 20; i++) {
    std::vector<ut20_pkt> pkts = Picture();
    if (i % 4 == 1) pkts[1].row_offset = 640;
    Feed(pkts);
  }
  ASSERT_EQ(ut20_reset_session_stats(ctx_), 0);
  EXPECT_FALSE(StatWarns());
}

/* A new source, or a session that starts again, must show again that it sets no marker.
 */
TEST_F(St20RxFrameCompleteTest, NewSourceEndsTheNoMarkerException) {
  EXPECT_EQ(Feed(NoMarker(Picture())), 0);
  EXPECT_EQ(Feed(NoMarker(Picture())), 1);
  ASSERT_EQ(ut20_update_src(ctx_), 0);
  EXPECT_EQ(Feed(NoMarker(Picture())), 0);
  EXPECT_EQ(Feed(NoMarker(Picture())), 1);
  ASSERT_EQ(ut20_ctx_set_format(ctx_, ST20_FMT_YUV_422_10BIT, kWidth, kLines, false, 0),
            0);
  EXPECT_EQ(Feed(NoMarker(Picture())), 0);
}

/* A marker on any packet of the frame will do, also when that packet comes first. */
TEST_F(St20RxFrameCompleteTest, MarkerMayComeAtAnyPlace) {
  for (int i = 0; i < kLines; i++) {
    std::vector<ut20_pkt> turned = Picture();
    std::rotate(turned.begin(), turned.begin() + i, turned.end());
    EXPECT_EQ(Feed(turned), 1);
    std::vector<ut20_pkt> odd = NoMarker(Picture());
    odd[i].marker = UT20_MARKER_ON;
    EXPECT_EQ(Feed(odd), 1);
  }
}

/* A sender without markers loses the frame that shows it. When its picture gets bigger,
 * or one that sets markers takes over, one wrong frame can pass, none if it is wider.
 * With DMA, the last packets come while the frame waits for its copies. */
TEST_F(St20RxFrameCompleteTest, NoMarkerThenABiggerPicture) {
  const int sizes[][3] = {{16, 6, 16}, {32, 4, 16}, {32, 8, 16}, {24, 4, 12}};
  for (const auto& size : sizes) {
    for (int mode = 0; mode < 4; mode++) {
      const bool marker = mode & 1, dma = mode & 2;
      SCOPED_TRACE(std::to_string(size[0]) + "x" + std::to_string(size[1]) +
                   (marker ? " with markers" : "") + (dma ? " by dma" : ""));
      TearDown();
      SetUp();
      if (dma) ut20_ctx_enable_dma(ctx_);
      auto feed = [&](const std::vector<ut20_pkt>& pkts) {
        const int before = frames_received();
        Feed(pkts);
        if (dma) ut20_session_visit(ctx_);
        return frames_received() - before;
      };
      for (int i = 0; i < 5; i++)
        EXPECT_EQ(feed(NoMarker(Picture())), i > 0) << "each at its last packet";
      int wrong = 0;
      for (int i = 0; i < 20; i++) {
        std::vector<ut20_pkt> pkts = Picture(size[0], size[1], size[2]);
        wrong += feed(marker ? pkts : NoMarker(pkts));
      }
      EXPECT_LE(wrong, size[0] > kWidth ? 0 : 1);
      EXPECT_EQ(feed(Picture()), 1) << "the right picture is back";
    }
  }
}

/* One marker for the two fields of a frame costs one field, also when the field with the
 * marker finds no buffer later. */
TEST_F(St20RxFrameCompleteTest, MarkerOnlyOnTheSecondField) {
  ut20_ctx_set_interlaced(ctx_, true);
  auto field = [this](int second) {
    std::vector<ut20_pkt> pkts = second ? Picture() : NoMarker(Picture());
    for (ut20_pkt& p : pkts) p.row_number |= second ? 0x8000 : 0;
    return Feed(pkts);
  };
  for (int i = 0; i < 8; i++) EXPECT_EQ(field(i % 2), i > 0) << i;

  ut20_ctx_take_all_frames(ctx_, true);
  EXPECT_EQ(field(0), 0);
  EXPECT_EQ(field(1), 0);
  ut20_ctx_take_all_frames(ctx_, false);
  for (int i = 0; i < 8; i++) EXPECT_EQ(field(i % 2), 1) << i;
}

/* The marker on an extra packet with no payload is no marker of the frame, wherever its
 * header points. */
TEST_F(St20RxFrameCompleteTest, MarkerOnAnEmptyPacket) {
  for (uint16_t offset : {0, kWidth}) {
    TearDown();
    SetUp();
    for (int i = 0; i < 20; i++) {
      std::vector<ut20_pkt> pkts = NoMarker(Picture());
      ut20_pkt empty = pkts.back();
      empty.seq = seq_++;
      empty.row_offset = offset;
      empty.row_length = 0;
      empty.marker = UT20_MARKER_ON;
      pkts.push_back(empty);
      EXPECT_EQ(Feed(pkts), i > 0) << i;
    }
  }
}

/* In ST 2110-20 a 4:2:0 pixel group covers two lines, so a row header carries up to twice
 * the bytes of an MTL line. The app of a user frame session places them itself. */
TEST_F(St20RxFrameCompleteTest, Standard420RowPairIsAccepted) {
  ASSERT_EQ(ut20_ctx_set_format(ctx_, ST20_FMT_YUV_420_8BIT, 32, 16, false, 0), 0);
  ut20_ctx_enable_uframe(ctx_, -1);
  std::vector<ut20_pkt> pkts = Picture(32, 8);
  for (ut20_pkt& p : pkts) {
    p.row_number *= 2;
    p.row_length = 16 / 2 * 6; /* 16 pixels of both lines */
  }
  EXPECT_EQ(Feed(pkts), 1);
  EXPECT_EQ(offset_dropped(), 0u);
  EXPECT_EQ(ut20_uframe_event_count(ctx_), 16);
}

/* One leg brings a packet with a damaged offset, the other the good copy: ST 2022-7. */
TEST_F(St20RxFrameCompleteTwoPortsTest, PacketDamagedOnOnePort) {
  for (int damaged = 0; damaged < kLines; damaged++) {
    for (int bad_port : {MTL_SESSION_PORT_P, MTL_SESSION_PORT_R}) {
      int frames = 0;
      std::vector<ut20_pkt> good = Picture();
      for (int i = 0; i < kLines; i++) {
        for (int port : {MTL_SESSION_PORT_P, MTL_SESSION_PORT_R}) {
          ut20_pkt pkt = good[i];
          if (i == damaged && port == bad_port) pkt.row_offset = 640;
          frames += Feed({pkt}, port);
        }
      }
      EXPECT_EQ(frames, 1) << "packet " << damaged << " port " << bad_port;
    }
  }
  EXPECT_EQ(frames_incomplete(), 0u);
}

/* The last packet of a frame comes while the DMA copies of the next one run, so nothing
 * ends the frame before a third one takes its slot. It is complete, and its marker does
 * not start the exception. */
TEST_F(St20RxFrameCompleteTwoPortsTest, LastPacketDuringTheCopiesOfTheNextFrame) {
  ut20_ctx_enable_dma(ctx_);
  std::vector<ut20_pkt> first = Picture();
  EXPECT_EQ(Feed(NoLast(first)), 0);
  ut20_session_visit(ctx_);
  std::vector<ut20_pkt> second = Picture();
  EXPECT_EQ(Feed({second[0]}), 0);
  EXPECT_EQ(Feed({first.back()}), 0);
  EXPECT_EQ(Feed({Picture()[0]}), 1);
  EXPECT_EQ(frames_incomplete(), 0u);

  EXPECT_EQ(Feed(NoMarker(Picture())), 0);
  ut20_session_visit(ctx_);
  EXPECT_EQ(frames_received(), 1);
}

/* The marker packet is lost on one path, then on both, which loses its pixels too. */
TEST_F(St20RxFrameCompleteTwoPortsTest, MarkerFromEitherPort) {
  for (int i = 0; i < 6; i++) {
    std::vector<ut20_pkt> all = Picture();
    int frames = Feed(i % 2 ? NoLast(all) : all, MTL_SESSION_PORT_P);
    frames += Feed(i % 2 ? all : NoLast(all), MTL_SESSION_PORT_R);
    EXPECT_EQ(frames, 1);
  }
  std::vector<ut20_pkt> cut = NoLast(Picture());
  EXPECT_EQ(Feed(cut, MTL_SESSION_PORT_P) + Feed(cut, MTL_SESSION_PORT_R), 0);
  for (int i = 0; i < 3; i++) EXPECT_EQ(Feed(Picture()), 1);
  EXPECT_EQ(frames_incomplete(), 1u);
}

/* No marker on both legs, or on the first one only: the two frames that are open when it
 * shows are lost, and no frame comes after a newer one. */
TEST_F(St20RxFrameCompleteTwoPortsTest, NoMarkerOnTheFirstLeg) {
  for (bool marker_on_r : {false, true}) {
    TearDown();
    SetUp();
    ut20_ctx_enable_delivery_log(ctx_);
    for (int i = 0; i < 30; i++) {
      std::vector<ut20_pkt> pkts = Picture();
      EXPECT_EQ(Feed(NoMarker(pkts), MTL_SESSION_PORT_P), i > 1) << i;
      EXPECT_EQ(Feed(marker_on_r ? pkts : NoMarker(pkts), MTL_SESSION_PORT_R), 0);
    }
    ASSERT_EQ(ut20_delivery_count(ctx_), 28);
    for (int i = 1; i < 28; i++)
      EXPECT_GT(ut20_delivery_get(ctx_, i)->timestamp,
                ut20_delivery_get(ctx_, i - 1)->timestamp);
  }
}
