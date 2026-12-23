/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * RX hdr split: the NIC splits after UDP, so the payload mbuf of each packet holds
 * the RTP header and the pixels, in its own slot of the frame memory.
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <vector>

#include "gpu/mt_gpu_harness.h"
#include "session/st20/st20_rx_test_base.h"
#include "st20_api.h"

/* 2 frames of 32 pkts exceed the 4 descriptors, rx_free_thresh 0, the 32 mbufs of the
 * rx_stage and a burst of 2 */
class St20RxSlottedFrameTest : public St20RxBaseTest {
 protected:
  static constexpr uint32_t kTs = 1000;
  static constexpr int kPkts = 32;
  static constexpr uint16_t kPayload = 40;

  int num_port() const override {
    return 1;
  }
  int pkts_per_frame() const override {
    return kPkts;
  }

  void SetUp() override {
    St20RxBaseTest::SetUp();
    ASSERT_EQ(ut20_ctx_hdr_split_init(ctx_, 4, 2), 0);
  }

  int Feed(int line) {
    return ut20_feed_slotted_pkt(ctx_, line, kTs, line, line == kPkts - 1);
  }
};

TEST_F(St20RxSlottedFrameTest, ReadsTheRtpHeaderFromThePayloadSegment) {
  for (int i = 0; i < kPkts; i++) EXPECT_EQ(Feed(i), 0);
  EXPECT_EQ(received(), (uint64_t)kPkts);
  EXPECT_EQ(ut20_frames_received(ctx_), 1);
}

TEST_F(St20RxSlottedFrameTest, FrameHoldsEachPacketInTheSlotOfItsLine) {
  for (int i = 0; i < kPkts; i++) Feed(i);
  ASSERT_EQ(ut20_frames_received(ctx_), 1);
  for (int i = 0; i < kPkts; i++) EXPECT_EQ(ut20_hdr_split_frame_row(ctx_, i), i);
}

TEST_F(St20RxSlottedFrameTest, PacketInTheSlotOfAnotherLineIsDropped) {
  ASSERT_EQ(Feed(0), 0);
  ut20_hdr_split_skip_slot(ctx_);
  EXPECT_LT(Feed(1), 0);
  EXPECT_EQ(ut20_stat_wrong_payload_hdr_split(ctx_), 1u);
}

TEST_F(St20RxSlottedFrameTest, MarkerInTheSlotOfAnotherLineIsCopiedToItsSlot) {
  for (int i = 0; i < kPkts - 1; i++) ASSERT_EQ(Feed(i), 0);
  ut20_hdr_split_skip_slot(ctx_);
  EXPECT_EQ(Feed(kPkts - 1), 0);
  EXPECT_EQ(ut20_stat_copy_hdr_split(ctx_), 1u);
  ASSERT_EQ(ut20_frames_received(ctx_), 1);
  EXPECT_EQ(ut20_hdr_split_frame_row(ctx_, kPkts - 1), kPkts - 1);
}

TEST_F(St20RxSlottedFrameTest, PacketShorterThanItsSrdLengthIsDropped) {
  /* a marker, whose length needs not be that of the others */
  EXPECT_EQ(ut20_feed_slotted_pkt_len(ctx_, 0, kTs, 0, true, 80), -EIO);
  EXPECT_EQ(ut20_stat_wrong_len(ctx_), 1u);
  EXPECT_EQ(ut20_feed_slotted_pkt_len(ctx_, 0, kTs, 0, true, 65535), -EIO);
  EXPECT_EQ(ut20_feed_slotted_pkt_len(ctx_, 0, kTs, 0, true, kPayload - 1), -EIO);
  EXPECT_EQ(ut20_frames_received(ctx_), 0);
}

/* the NIC writes a slot again also while the app holds its frame: two frames have one
 * address */
TEST_F(St20RxSlottedFrameTest, EachPutOfOneAddressFreesAnotherFrame) {
  ut20_split_st2110_hold(ctx_);
  for (int i = 0; i < kPkts; i++) ASSERT_EQ(Feed(i), 0);
  ASSERT_EQ(ut20_frames_received(ctx_), 1);
  void* frame = ut20_share_frame_addr(ctx_);

  EXPECT_EQ(ut20_put_framebuff(ctx_, frame), 0);
  EXPECT_EQ(ut20_put_framebuff(ctx_, frame), 0);
  EXPECT_EQ(ut20_split_st2110_refs(ctx_, 0), 0);
  EXPECT_EQ(ut20_split_st2110_refs(ctx_, 1), 0);
  EXPECT_LT(ut20_put_framebuff(ctx_, frame), 0) << "no frame is out";
}

class St20RxSlottedInitTest : public St20RxBaseTest {
 protected:
  int num_port() const override {
    return 1;
  }
  int pkts_per_frame() const override {
    return 32;
  }
};

TEST_F(St20RxSlottedInitTest, FailsWhenTheSlotsDoNotExceedThePmdMbufsAndBurst) {
  /* 30 descriptors, 32 rx_stage mbufs and 2 burst mbufs take all 64 slots */
  EXPECT_LT(ut20_ctx_hdr_split_init(ctx_, 30, 2), 0);
}

TEST_F(St20RxSlottedInitTest, FailsForGpmSlLinesWithAShorterLastPacket) {
  EXPECT_LT(ut20_ctx_hdr_split_init_width(ctx_, 1280), 0);
  EXPECT_LT(ut20_ctx_hdr_split_init_width(ctx_, 3840), 0);
}

TEST_F(St20RxSlottedInitTest, FailsWithDataPathOnly) {
  ut20_ctx_set_data_path_only(ctx_);
  EXPECT_LT(ut20_ctx_hdr_split_init(ctx_, 4, 2), 0);
}

TEST_F(St20RxSlottedFrameTest, FailedRxqPutKeepsTheSlots) {
  ut20_hdr_split_uinit_hw(ctx_, -EBUSY);
  EXPECT_TRUE(ut20_hdr_split_slots_kept(ctx_));
}

TEST_F(St20RxSlottedFrameTest, UpdateSourceFailsWhenTheSlotsAreKept) {
  ut20_hdr_split_uinit_hw(ctx_, -EBUSY);
  /* the old queue keeps the slots, a new one must not write the same frames */
  EXPECT_EQ(ut20_hdr_split_update_src(ctx_), -EADDRINUSE);
}

TEST_F(St20RxSlottedFrameTest, UinitKeepsTheFramesWhenTheSlotsAreKept) {
  ut20_hdr_split_uinit_hw(ctx_, -EBUSY);
  EXPECT_EQ(ut20_hdr_split_uinit(ctx_), -EADDRINUSE);
  EXPECT_TRUE(ut20_hdr_split_frames_allocated(ctx_));
}

TEST_F(St20RxSlottedInitTest, OpsCheckTakesHdrSplitAlone) {
  EXPECT_EQ(ut20_ops_check_hdr_split(0), 0);
}

TEST_F(St20RxSlottedInitTest, OpsCheckRejectsAutoDetect) {
  EXPECT_LT(ut20_ops_check_hdr_split(ST20_RX_FLAG_AUTO_DETECT), 0);
}

TEST_F(St20RxSlottedInitTest, OpsCheckRejectsTheTimingParserStat) {
  EXPECT_LT(ut20_ops_check_hdr_split(ST20_RX_FLAG_TIMING_PARSER_STAT), 0);
}

TEST_F(St20RxSlottedInitTest, OpsCheckRejectsTheTimingParserMeta) {
  EXPECT_LT(ut20_ops_check_hdr_split(ST20_RX_FLAG_TIMING_PARSER_META), 0);
}

/* MTL_HDR_SPLIT_ST2110: the NIC splits at 128 bytes, the frame memory holds only pixels
 */
class St20RxSplitSt2110Test : public St20RxBaseTest {
 protected:
  int num_port() const override {
    return 1;
  }
  int pkts_per_frame() const override {
    return 32;
  }

  /* feeds the packets first to last - 1 of a frame */
  int Feed(int frame, int first = 0, int last = UT20_SPLIT_PKTS) {
    int fails = 0;
    for (int i = first; i < last; i++)
      fails += ut20_feed_split_st2110(ctx_, frame * UT20_SPLIT_PKTS + i,
                                      1000 + frame * 3000, i) < 0;
    return fails;
  }
};

TEST_F(St20RxSplitSt2110Test, BpmFrameIsContiguous) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  EXPECT_EQ(Feed(0), 0);
  ASSERT_EQ(ut20_frames_received(ctx_), 1);
  EXPECT_EQ(ut20_split_st2110_wrong_bytes(ctx_), 0);
}

TEST_F(St20RxSplitSt2110Test, GpmSlFrameWithShorterLastPacketsIsContiguous) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, true), 0);
  EXPECT_EQ(Feed(0), 0);
  ASSERT_EQ(ut20_frames_received(ctx_), 1);
  EXPECT_EQ(ut20_split_st2110_wrong_bytes(ctx_), 0);
}

TEST_F(St20RxSplitSt2110Test, EachFrameTakesTheNextFrameMemory) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  for (int f = 0; f < 5; f++) {
    EXPECT_EQ(Feed(f), 0);
    ASSERT_EQ(ut20_frames_received(ctx_), f + 1);
    EXPECT_EQ(ut20_split_st2110_frame_pos(ctx_), f % UT20_SPLIT_FRAMES);
    EXPECT_EQ(ut20_split_st2110_wrong_bytes(ctx_), 0);
  }
}

TEST_F(St20RxSplitSt2110Test, PacketAfterALossIsDropped) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  ASSERT_EQ(Feed(0, 0, 5), 0);
  EXPECT_EQ(Feed(0, 6, 7), 1);
  EXPECT_EQ(ut20_stat_wrong_payload_hdr_split(ctx_), 1u);
}

TEST_F(St20RxSplitSt2110Test, NextFramesAreCompleteAfterALoss) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  Feed(0, 0, 5);
  Feed(0, 7);
  for (int f = 1; f < 4; f++) {
    EXPECT_EQ(Feed(f), 0) << "frame " << f;
    EXPECT_EQ(ut20_split_st2110_wrong_bytes(ctx_), 0);
  }
}

TEST_F(St20RxSplitSt2110Test, JoinInTheMiddleOfAFrameAligns) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  Feed(0, 20);
  EXPECT_EQ(Feed(1), 0);
  EXPECT_EQ(ut20_split_st2110_wrong_bytes(ctx_), 0);
}

TEST_F(St20RxSplitSt2110Test, NicGetsNoSlotOfAFrameTheAppHolds) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  ut20_split_st2110_hold(ctx_);
  for (int f = 0; f < UT20_SPLIT_FRAMES; f++) ASSERT_EQ(Feed(f), 0);
  EXPECT_EQ(ut20_feed_split_st2110(ctx_, 3 * UT20_SPLIT_PKTS, 10000, 0), -ENOBUFS);
  ut20_split_st2110_release(ctx_);
  EXPECT_EQ(Feed(3), 0);
  EXPECT_EQ(ut20_split_st2110_frame_pos(ctx_), 2);
}

/* one held and one current frame leave 60 slots: 26 descriptors, 32 rx_stage mbufs and a
 * burst of 2 */
TEST_F(St20RxSplitSt2110Test, InitTakesOneFreeFrameOfThePmdMbufsAndBurst) {
  EXPECT_EQ(ut20_ctx_split_st2110_init_desc(ctx_, false, 26), 0);
}

TEST_F(St20RxSplitSt2110Test, InitFailsWhenAHeldFrameLeavesTooFewSlots) {
  EXPECT_EQ(ut20_ctx_split_st2110_init_desc(ctx_, false, 27), -EINVAL);
}

TEST_F(St20RxSplitSt2110Test, NicBufferAtTheLastSlotEndsBeforeTheNextFrame) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, true), 0);
  EXPECT_GE(ut20_split_st2110_last_slot_room(ctx_), 0);
}

TEST_F(St20RxSplitSt2110Test, LaterFrameDoesNotTakeAFrameTheAppHolds) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  ut20_ctx_set_receive_incomplete(ctx_);
  ut20_split_st2110_hold(ctx_);
  /* an outage of one frame: the rest of frame 1 is in its slots behind frame 0 */
  ASSERT_EQ(Feed(0, 0, 30), 0);
  EXPECT_EQ(ut20_feed_split_st2110(ctx_, UT20_SPLIT_PKTS + 30, 4000, 30), -EIO);
  EXPECT_EQ(ut20_split_st2110_refs(ctx_, 0), 1);
  EXPECT_EQ(ut20_stat_no_slot(ctx_), 1u);
  EXPECT_EQ(ut20_stat_slot_get_frame_fail(ctx_), 1u);
  Feed(1, 31);
  ut20_split_st2110_release(ctx_);
  EXPECT_EQ(Feed(2), 0);
  EXPECT_EQ(ut20_split_st2110_refs(ctx_, 0), 0);
  EXPECT_EQ(ut20_split_st2110_wrong_bytes(ctx_), 0);
}

TEST_F(St20RxSplitSt2110Test, InitFailsWithFramesOfTheApp) {
  ut20_ctx_enable_query_ext_frame(ctx_, true, 0x1000);
  EXPECT_EQ(ut20_ctx_split_st2110_init(ctx_, false), -EINVAL);
}

TEST_F(St20RxSplitSt2110Test, PacketWithoutPixelsIsDropped) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  EXPECT_EQ(ut20_feed_split_st2110_empty(ctx_, 0, 1000, 0), -EIO);
  /* the end of the frame is no packet of it */
  EXPECT_EQ(ut20_feed_split_st2110_empty(ctx_, 1, 1000, UT20_SPLIT_PKTS), -EIO);
}

TEST_F(St20RxSplitSt2110Test, NoPcapDumpOfFramesInGpuMemory) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  EXPECT_EQ(ut20_start_pcap_gpu(ctx_), -ENOTSUP);
}

TEST_F(St20RxSplitSt2110Test, UpdateSourceFailsWhenTheFreeFramesDoNotFillTheRing) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  ut20_split_st2110_hold(ctx_);
  for (int f = 0; f < UT20_SPLIT_FRAMES; f++) ASSERT_EQ(Feed(f), 0);
  EXPECT_EQ(ut20_hdr_split_update_src(ctx_), -EBUSY);
  /* the old source goes on */
  EXPECT_FALSE(ut20_hdr_split_slots_kept(ctx_));
}

TEST_F(St20RxSplitSt2110Test, FailedRxqGetThatLeavesThePoolBoundKeepsTheSlots) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  EXPECT_LT(ut20_hdr_split_update_src(ctx_), 0);
  EXPECT_TRUE(ut20_hdr_split_slots_kept(ctx_));
  EXPECT_EQ(ut20_hdr_split_uinit(ctx_), -EADDRINUSE);
}

TEST_F(St20RxSplitSt2110Test, KeptSlotsDoNotAskTheSessionForItsFrames) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  ut20_split_st2110_hold(ctx_);
  for (int f = 0; f < UT20_SPLIT_FRAMES; f++) ASSERT_EQ(Feed(f), 0);
  ut20_hdr_split_uinit_hw(ctx_, -EBUSY);
  /* the session can be gone: the pool hands out slots, the handler drops the packet */
  EXPECT_EQ(ut20_feed_split_st2110(ctx_, 3 * UT20_SPLIT_PKTS, 10000, 0), -EIO);
}

TEST_F(St20RxSplitSt2110Test, InitFailsWithPaddedLines) {
  ut20_ctx_set_split_linesize(ctx_, 1801); /* a line of 720 pixels has 1800 bytes */
  EXPECT_EQ(ut20_ctx_split_st2110_init(ctx_, false), -EINVAL);
  ut20_ctx_set_split_linesize(ctx_, 1800);
  EXPECT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
}

TEST_F(St20RxSplitSt2110Test, SyncOfAFrameInHostMemoryDoesNothing) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  ASSERT_EQ(Feed(0), 0);
  EXPECT_EQ(ut20_split_sync(ctx_, 0), 0);
}

/* 32 packets of 40 bytes: what the packing gives as pixel bytes per packet */
TEST_F(St20RxSlottedInitTest, GpmTakesTheWholePgroupPairsOfTheSuggestedPacket) {
  /* 14 bytes of RTP and SRD header, 6 of a second SRD header, 2 * 5 bytes a pair */
  EXPECT_EQ(ut20_ctx_split_packing(ctx_, ST20_PACKING_GPM, 14 + 6 + 40 + 9), 40);
}

TEST_F(St20RxSlottedInitTest, UnknownPackingFails) {
  EXPECT_EQ(ut20_ctx_split_packing(ctx_, ST20_PACKING_MAX, 1460), -EINVAL);
}

TEST_F(St20RxSlottedInitTest, FailsWhenThePacketExceedsTheNicBuffer) {
  /* the payload mbuf of the pool has 2048 bytes less the headroom */
  EXPECT_EQ(ut20_ctx_split_packing(ctx_, ST20_PACKING_GPM, 4000), -EINVAL);
}

TEST_F(St20RxSlottedInitTest, FramesOfTheAppTakeTheSlots) {
  std::vector<uint8_t> mem(1 << 20);

  ut20_ctx_set_split_ext_frame(ctx_, mem.data(), 0x1000, mem.size());
  ASSERT_EQ(ut20_ctx_hdr_split_init(ctx_, 4, 2), 0);
  EXPECT_EQ(ut20_split_frames(ctx_), mem.data());
}

TEST_F(St20RxSlottedInitTest, FailsWithAppFramesOfNoAddressOrTooSmall) {
  std::vector<uint8_t> mem(1 << 20);

  ut20_ctx_set_split_ext_frame(ctx_, nullptr, 0x1000, mem.size());
  EXPECT_EQ(ut20_ctx_hdr_split_init(ctx_, 4, 2), -EIO);
  ut20_ctx_set_split_ext_frame(ctx_, mem.data(), 0, mem.size());
  EXPECT_EQ(ut20_ctx_hdr_split_init(ctx_, 4, 2), -EIO);
  ut20_ctx_set_split_ext_frame(ctx_, mem.data(), 0x1000, 100);
  EXPECT_EQ(ut20_ctx_hdr_split_init(ctx_, 4, 2), -EIO);
}

TEST_F(St20RxSlottedInitTest, GpuFramesNeedTheSt2110Split) {
  ASSERT_EQ(ut20_ctx_use_gpu(ctx_), 0);
  EXPECT_EQ(ut20_ctx_hdr_split_init(ctx_, 4, 2), -EINVAL);
}

TEST_F(St20RxSlottedFrameTest, PacketTheNicDidNotSplitIsDropped) {
  uint64_t wrong = 0;
  for (auto bad : {UT20_BAD_SPLIT_UNSPLIT, UT20_BAD_SPLIT_SCRATCH, UT20_BAD_SPLIT_SHORT,
                   UT20_BAD_SPLIT_LONG}) {
    EXPECT_EQ(ut20_feed_bad_split(ctx_, bad), -EINVAL) << bad;
    EXPECT_EQ(ut20_stat_wrong_payload_hdr_split(ctx_), ++wrong) << bad;
  }
}

TEST_F(St20RxSplitSt2110Test, PacketTheNicDidNotSplitIsDropped) {
  uint64_t wrong = 0;
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  for (auto bad :
       {UT20_BAD_SPLIT_UNSPLIT, UT20_BAD_SPLIT_SCRATCH, UT20_BAD_SPLIT_NO_HDR_ROOM}) {
    EXPECT_EQ(ut20_feed_bad_split(ctx_, bad), -EINVAL) << bad;
    EXPECT_EQ(ut20_stat_wrong_payload_hdr_split(ctx_), ++wrong) << bad;
  }
}

/* the app does not wait for the frame before: its packets lie before the frame memory */
TEST_F(St20RxSlottedFrameTest, FrameThatStartsBeforeTheFirstSlotIsDropped) {
  EXPECT_LT(Feed(3), 0);
  EXPECT_EQ(ut20_stat_wrong_payload_hdr_split(ctx_), 1u);
}

/* MTL_HDR_SPLIT_ST2110 with the frames in GPU memory: the NIC writes the pixels behind
 * the split, the GPU moves the first pixels from the host table */
class St20RxSplitGpuTest : public St20RxSplitSt2110Test {
 protected:
  void SetUp() override {
    St20RxSplitSt2110Test::SetUp();
    ASSERT_EQ(ut20_ctx_use_gpu(ctx_), 0);
    live_ = ut_ze_live();
  }
  int live_ = 0;
};

TEST_F(St20RxSplitGpuTest, SyncMakesTheFrameComplete) {
  for (bool single_line : {false, true}) {
    SCOPED_TRACE(single_line);
    if (single_line) {
      ut20_ctx_destroy(ctx_);
      St20RxSplitGpuTest::SetUp();
    }
    ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, single_line), 0);
    for (int f = 0; f < 5; f++) {
      ASSERT_EQ(Feed(f), 0);
      ASSERT_EQ(ut20_frames_received(ctx_), f + 1);
      if (f < UT20_SPLIT_FRAMES) {
        EXPECT_GT(ut20_split_st2110_wrong_bytes(ctx_), 0) << "the CPU wrote the frame";
      }
      EXPECT_EQ(ut20_split_sync(ctx_, 0), 0);
      EXPECT_EQ(ut20_split_st2110_wrong_bytes(ctx_), 0) << "frame " << f;
    }
  }
}

TEST_F(St20RxSplitGpuTest, SyncRejectsAnAddressThatIsNoFrame) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  EXPECT_EQ(ut20_split_sync(ctx_, 1), -EINVAL);
  EXPECT_EQ(ut20_split_sync(ctx_, -4096), -EINVAL);
  EXPECT_EQ(ut20_split_sync(ctx_, 1L << 30), -EINVAL);
}

TEST_F(St20RxSplitGpuTest, PutLetsTheNicWriteTheFrameAgain) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  ut20_split_st2110_hold(ctx_);
  ASSERT_EQ(Feed(0), 0);
  EXPECT_EQ(ut20_split_sync(ctx_, 0), 0);
  EXPECT_EQ(ut20_split_put_frame(ctx_), 0);
  EXPECT_EQ(ut20_split_st2110_refs(ctx_, 0), 0);
  /* put() armed the check of the frame: with no new packet there is no error */
  EXPECT_EQ(ut20_split_sync(ctx_, 0), 0);
}

TEST_F(St20RxSplitGpuTest, TaskletLeavesAGapBetweenPollsAndKeepsTheGpuAwake) {
  uint64_t first = 0, second = 0;
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  ASSERT_TRUE(ut20_split_gpu_poll(ctx_, &first));
  EXPECT_NE(first, 0u);
  while (!ut20_split_gpu_poll(ctx_, &second)) EXPECT_EQ(second, first);
  EXPECT_GT(second, first);
}

TEST_F(St20RxSplitGpuTest, FailedInitLeavesNothing) {
  ut_ze_fail("zeMemAllocDevice", 1);
  EXPECT_EQ(ut20_ctx_split_st2110_init(ctx_, false), -ENOMEM);
  EXPECT_EQ(ut_ze_live(), live_);
  ut20_dma_map_fail(true);
  EXPECT_EQ(ut20_ctx_split_st2110_init(ctx_, false), -EIO);
  ut20_dma_map_fail(false);
  EXPECT_EQ(ut_ze_live(), live_);
  ut_ze_fail("zeModuleCreate", 1);
  EXPECT_EQ(ut20_ctx_split_st2110_init(ctx_, false), -EIO);
  EXPECT_EQ(ut_ze_live(), live_);
  EXPECT_EQ(ut20_dma_mapped(), 0);
}

TEST_F(St20RxSplitGpuTest, UinitUnmapsAndFreesTheFrames) {
  ASSERT_EQ(ut20_ctx_split_st2110_init(ctx_, false), 0);
  EXPECT_GT(ut_ze_live(), live_);
  EXPECT_EQ(ut20_dma_mapped(), 1);
  EXPECT_EQ(ut20_hdr_split_uinit(ctx_), 0);
  EXPECT_EQ(ut_ze_live(), live_);
  EXPECT_EQ(ut20_dma_mapped(), 0);
}
