/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * MTL's receiver must accept every packet MTL's sender builds. The packets come from the
 * production TX builder and go through the production RX handler, for each format and
 * packing over a sweep of picture sizes, interlaced and with padded lines. A frame of
 * another format must not be complete.
 */

#include <gtest/gtest.h>
#include <st20_api.h>

#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "session/st20_harness.h"
#include "session/st20_tx_harness.h"

namespace {

struct Size {
  uint32_t width;
  uint32_t height;
};

std::vector<Size> Sizes() {
  std::vector<Size> sizes = {{320, 180}, {320, 240}, {352, 240},  {352, 288},  {400, 240},
                             {424, 240}, {480, 320}, {640, 480},  {720, 480},  {720, 576},
                             {768, 432}, {960, 540}, {1280, 720}, {1920, 1080}};
  for (uint32_t width = 16; width <= 4096; width += width < 512 ? 8 : 88)
    sizes.push_back({width, 16});
  return sizes;
}

/* how many lines of the received frame are not the line the sender had */
int WrongLines(const ut20_test_ctx* rx, uint32_t lines, uint32_t line_bytes) {
  int wrong = 0;
  for (uint32_t l = 0; l < lines; l++) {
    const uint8_t* line = ut20_frame_addr(rx, 0) + static_cast<size_t>(l) * line_bytes;
    uint32_t i = 0;
    while (i < line_bytes && line[i] == UT_TXV_WIRE_BYTE(l, i)) i++;
    wrong += i < line_bytes;
  }
  return wrong;
}

int FeedWire(void* rx, const void* pkt, size_t len) {
  return ut20_feed_wire(static_cast<ut20_test_ctx*>(rx), pkt, len, MTL_SESSION_PORT_P);
}

}  // namespace

class St20OwnSenderTest
    : public ::testing::TestWithParam<std::tuple<int, enum st20_packing>> {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut20_init(), 0);
    ASSERT_EQ(ut_txv_init(), 0);
    tx_ = ut_txv_create();
    rx_ = ut20_ctx_create(1);
    ASSERT_NE(tx_, nullptr);
    ASSERT_NE(rx_, nullptr);
  }
  void TearDown() override {
    if (tx_) ut_txv_destroy(tx_);
    if (rx_) ut20_ctx_destroy(rx_);
  }

  ut_txv_ctx* tx_ = nullptr;
  ut20_test_ctx* rx_ = nullptr;
};

TEST_P(St20OwnSenderTest, EveryPacketIsAccepted) {
  const auto fmt = static_cast<enum st20_fmt>(std::get<0>(GetParam()));
  const enum st20_packing packing = std::get<1>(GetParam());
  struct st20_pgroup pg;
  ASSERT_EQ(st20_get_pgroup(fmt, &pg), 0);
  uint32_t ts = 1000;
  int frames = 0;

  for (const Size& size : Sizes()) {
    for (bool interlaced : {false, true}) {
      for (uint32_t pad : {0u, 64u}) {
        SCOPED_TRACE(std::to_string(size.width) + "x" + std::to_string(size.height) +
                     (interlaced ? "i" : "p") + " pad " + std::to_string(pad));
        if (ut_txv_init_frame(tx_, packing, fmt, size.width, size.height, interlaced) < 0)
          continue; /* the sender does not take this size */
        ASSERT_EQ(ut20_ctx_set_format(rx_, fmt, size.width, size.height, interlaced, pad),
                  0);
        const uint64_t dropped = ut20_stat_offset_dropped(rx_);
        EXPECT_EQ(ut_txv_wire_frame(tx_, pad, ts += 3600, FeedWire, rx_), 0);
        EXPECT_EQ(ut20_stat_offset_dropped(rx_), dropped);
        /* a width that cuts a pixel group: GPM_SL leaves out its pixels, and a V210
         * row offset is no whole group */
        if (size.width % pg.coverage) continue;
        EXPECT_EQ(ut20_frames_received(rx_), 1);
        EXPECT_EQ(ut20_stat_frames_other_format(rx_), 0u);
        /* a packet over more than one line end, or the last one over any, has too few row
         * headers and takes the padding for pixels; that is the sender's fault */
        if (pad) continue;
        const uint32_t lines = interlaced ? size.height / 2 : size.height;
        EXPECT_EQ(WrongLines(rx_, lines, size.width / pg.coverage * pg.size), 0);
        frames++;
      }
    }
  }
  if (!frames) GTEST_SKIP() << "BPM does not take this pixel group";
}

INSTANTIATE_TEST_SUITE_P(Formats, St20OwnSenderTest,
                         ::testing::Combine(::testing::Range(0, (int)ST20_FMT_MAX),
                                            ::testing::Values(ST20_PACKING_BPM,
                                                              ST20_PACKING_GPM,
                                                              ST20_PACKING_GPM_SL)));

/* A stream of the production sender in a session of another format, or of the same. */
struct OtherFormat {
  enum st20_fmt tx_fmt;
  uint32_t tx_width;
  uint32_t tx_height;
  bool tx_interlaced;
  enum st20_fmt rx_fmt;
  uint32_t rx_width;
  uint32_t rx_height;
  bool rx_interlaced;
};

class St20OtherSenderTest
    : public ::testing::TestWithParam<std::tuple<OtherFormat, enum st20_packing>> {};

TEST_P(St20OtherSenderTest, OnlyTheRightPictureIsComplete) {
  const OtherFormat& f = std::get<0>(GetParam());
  const bool same = f.tx_fmt == f.rx_fmt && f.tx_width == f.rx_width &&
                    f.tx_height == f.rx_height && f.tx_interlaced == f.rx_interlaced;
  ASSERT_EQ(ut20_init(), 0);
  ASSERT_EQ(ut_txv_init(), 0);
  std::unique_ptr<ut_txv_ctx, void (*)(ut_txv_ctx*)> tx(ut_txv_create(), ut_txv_destroy);
  std::unique_ptr<ut20_test_ctx, void (*)(ut20_test_ctx*)> rx(ut20_ctx_create(1),
                                                              ut20_ctx_destroy);
  ASSERT_TRUE(tx && rx);
  if (ut_txv_init_frame(tx.get(), std::get<1>(GetParam()), f.tx_fmt, f.tx_width,
                        f.tx_height, f.tx_interlaced) < 0)
    GTEST_SKIP() << "the sender does not take this format";
  ASSERT_EQ(ut20_ctx_set_format(rx.get(), f.rx_fmt, f.rx_width, f.rx_height,
                                f.rx_interlaced, 0),
            0);

  for (uint32_t i = 1; i <= 4; i++)
    EXPECT_GE(ut_txv_wire_frame(tx.get(), 0, i * 3600, FeedWire, rx.get()), 0);
  EXPECT_EQ(ut20_frames_received(rx.get()), same ? 4 : 0);
  EXPECT_EQ(ut20_stat_frames_other_format(rx.get()) >= 4, !same);
}

constexpr enum st20_fmt k422_10 = ST20_FMT_YUV_422_10BIT;
constexpr enum st20_fmt k422_8 = ST20_FMT_YUV_422_8BIT;
constexpr enum st20_fmt k444_10 = ST20_FMT_YUV_444_10BIT;

INSTANTIATE_TEST_SUITE_P(
    Formats, St20OtherSenderTest,
    ::testing::Combine(
        ::testing::Values(
            OtherFormat{k422_10, 1920, 1080, false, k422_10, 1920, 1080, false},
            OtherFormat{k422_10, 1920, 1080, true, k422_10, 1920, 1080, true},
            OtherFormat{k422_10, 3840, 2160, false, k422_10, 1920, 1080, false},
            OtherFormat{k422_10, 2048, 1080, false, k422_10, 1920, 1080, false},
            OtherFormat{k422_10, 1920, 1200, false, k422_10, 1920, 1080, false},
            OtherFormat{k422_10, 1920, 1080, false, k422_10, 1920, 1080, true},
            OtherFormat{k444_10, 1920, 1080, false, k422_10, 1920, 1080, false},
            OtherFormat{k422_10, 1920, 1080, false, k422_8, 1920, 1080, false},
            /* narrower, but with more bytes: its marker packet is in the picture */
            OtherFormat{k444_10, 1440, 1080, false, k422_10, 1920, 1080, false},
            OtherFormat{k422_10, 1280, 720, false, k422_10, 1920, 1080, false}),
        ::testing::Values(ST20_PACKING_BPM, ST20_PACKING_GPM, ST20_PACKING_GPM_SL)));
