/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Behaviour oracle of the ST 2110-20/-22 RX packet path.
 *
 * Whole streams go through rv_burst(), the burst entry the RX tasklet calls, in
 * bursts of 1, 7, 32 and 128 packets, and every burst size must give the same result:
 * the frame bytes and the frames delivered with their meta, the callbacks, and the
 * session's whole port_user_stats. A restructuring of the per packet path, or of its
 * dispatch, has to keep every expectation here unchanged.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "session/st20_harness.h"

namespace {

constexpr int kLine = 40; /* bytes of one line, and of one packet */
constexpr int kH = 8;     /* packets (lines) of a frame */
constexpr uint32_t kTsStep = 3003;

static_assert(sizeof(struct st20_rx_user_stats) == 58 * sizeof(uint64_t),
              "a stats field was added: name it below and pin it in the scenarios");

const char* const kStatNames[] = {
    "p.packets",
    "p.bytes",
    "p.frames",
    "p.err_packets",
    "p.lost_packets",
    "p.reordered_packets",
    "p.duplicates",
    "r.packets",
    "r.bytes",
    "r.frames",
    "r.err_packets",
    "r.lost_packets",
    "r.reordered",
    "r.duplicates",
    "pkts_received",
    "lost_packets",
    "pkts_unrecovered",
    "wrong_ssrc",
    "wrong_pt",
    "redundant",
    "frames_received",
    "frames_dropped",
    "frames_corrupted",
    "bytes_received",
    "slices_received",
    "idx_dropped",
    "offset_dropped",
    "idx_oo_bitmap",
    "rtp_ring_full",
    "no_slot",
    "wrong_interlace",
    "wrong_len",
    "enqueue_fallback",
    "dma",
    "slice_fail",
    "slice_merged",
    "multi_segments",
    "not_bpm",
    "wrong_payload_hdr_split",
    "mismatch_hdr_split_frame",
    "copy_hdr_split",
    "vsync_mismatch",
    "slot_get_frame_fail",
    "slot_query_ext_fail",
    "simulate_loss",
    "user_meta",
    "user_meta_err",
    "retransmit",
    "first_field",
    "second_field",
    "st22_boxes",
    "burst_pkts_max",
    "burst_succ_cnt",
    "burst_pkts_sum",
    "frames_incomplete",
    "partial_p",
    "partial_r",
    "wrong_kmod",
};
static_assert(sizeof(kStatNames) / sizeof(kStatNames[0]) == 58, "one name per field");

/* the non zero counters, in field order: "name=value name=value". reordered_packets
 * counts against the high water mark a recycled slot keeps from its last frame, and
 * frames_partial of the R port counts in a one port session; both are pinned as they are.
 */
std::string StatsOf(const ut20_test_ctx* ctx) {
  struct st20_rx_user_stats st;
  ut20_user_stats(ctx, &st);
  const uint64_t* v = reinterpret_cast<const uint64_t*>(&st);
  std::ostringstream os;
  for (size_t i = 0; i < sizeof(kStatNames) / sizeof(kStatNames[0]); i++) {
    if (!v[i]) continue;
    if (os.tellp() > 0) os << ' ';
    os << kStatNames[i] << '=' << v[i];
  }
  return os.str();
}

std::string Bytes(uint64_t pkts, uint64_t extra_hdrs = 0) {
  return std::to_string(pkts * (ut20_video_hdr_len() + kLine) +
                        extra_hdrs * sizeof(struct st20_rfc4175_extra_rtp_hdr));
}

std::string DeliveriesOf(const ut20_test_ctx* ctx) {
  std::ostringstream os;
  for (int i = 0; i < ut20_delivery_count(ctx); i++) {
    const ut20_delivery* d = ut20_delivery_get(ctx, i);
    os << "[rtp=" << d->rtp_timestamp << " status=" << d->status
       << " total=" << d->frame_total_size << " uframe=" << d->uframe_total_size
       << " recv=" << d->frame_recv_size << " f2=" << d->second_field
       << " pkts=" << d->pkts_total << "/" << d->pkts_recv[0] << "/" << d->pkts_recv[1]
       << " meta=" << d->user_meta_size << "]";
  }
  return os.str();
}

ut20_pkt Pkt(uint32_t frame, int idx, uint8_t port = MTL_SESSION_PORT_P) {
  ut20_pkt p = {};
  p.port = port;
  p.seq = frame * kH + idx;
  p.ts = 1000 + frame * kTsStep;
  p.row_number = idx;
  p.row_length = kLine;
  p.fill = (uint8_t)(frame * 16 + idx);
  return p;
}

/* the bytes of `p` as a frame buffer holds them, laid at `at` */
void Put(std::vector<uint8_t>& img, size_t at, const ut20_pkt& p, size_t from,
         size_t len) {
  for (size_t j = 0; j < len; j++) img[at + j] = (uint8_t)(p.fill + from + j);
}

/* a frame of kH one line packets, those of `have` laid in their lines */
std::vector<uint8_t> Image(uint32_t frame, const std::vector<int>& have,
                           size_t lines = kH, size_t stride = kLine) {
  std::vector<uint8_t> img(lines * stride, 0);
  for (int idx : have) Put(img, idx * stride, Pkt(frame, idx), 0, kLine);
  return img;
}

std::vector<int> All(int n = kH) {
  std::vector<int> v;
  for (int i = 0; i < n; i++) v.push_back(i);
  return v;
}

class St20RxOracleTest : public ::testing::TestWithParam<int> {
 protected:
  ut20_test_ctx* ctx_ = nullptr;

  int burst() const {
    return GetParam();
  }

  void Make(int num_port, int lines = kH) {
    ASSERT_EQ(ut20_init(), 0);
    ctx_ = ut20_ctx_create_geom(num_port, lines);
    ASSERT_NE(ctx_, nullptr);
    ut20_ctx_enable_delivery_log(ctx_);
  }

  void TearDown() override {
    if (ctx_) ut20_ctx_destroy(ctx_);
  }

  void Feed(const std::vector<ut20_pkt>& pkts) {
    ut20_feed_burst(ctx_, pkts.data(), (int)pkts.size(), burst());
  }

  std::vector<ut20_pkt> Frames(uint32_t first, uint32_t count) {
    std::vector<ut20_pkt> v;
    for (uint32_t f = first; f < first + count; f++)
      for (int i = 0; i < kH; i++) v.push_back(Pkt(f, i));
    return v;
  }

  void ExpectImage(int delivery, const std::vector<uint8_t>& img) {
    ASSERT_LT(delivery, ut20_delivery_count(ctx_));
    const ut20_delivery* d = ut20_delivery_get(ctx_, delivery);
    ASSERT_LE(img.size(), sizeof(d->bytes));
    EXPECT_EQ(std::vector<uint8_t>(d->bytes, d->bytes + img.size()), img)
        << "delivery " << delivery;
  }
};

INSTANTIATE_TEST_SUITE_P(Burst, St20RxOracleTest, ::testing::Values(1, 7, 32, 128));

/* the delivery `f` of a stream of complete frames, one line of kH packets each */
std::string Whole(uint32_t frame, const char* tail = "pkts=8/8/0 meta=0", int f2 = 0) {
  std::ostringstream os;
  os << "[rtp=" << 1000 + frame * kTsStep
     << " status=0 total=320 uframe=0 recv=320 f2=" << f2 << " " << tail << "]";
  return os.str();
}

/* a frame of 12 lines in 13 packets: line 0, line 1 up to byte 30, then every packet
 * carries the last 10 bytes of one line and the first 30 of the next, the last one the
 * 10 bytes left */
std::vector<ut20_pkt> Crossing(uint32_t frame) {
  std::vector<ut20_pkt> v;
  for (int k = 0; k < 13; k++) {
    ut20_pkt p = {};
    p.seq = frame * 13 + k;
    p.ts = 1000 + frame * kTsStep;
    p.fill = (uint8_t)(frame * 32 + k);
    if (k == 0) {
      p.row_number = 0, p.row_length = 40;
    } else if (k == 1) {
      p.row_number = 1, p.row_length = 30;
    } else if (k < 12) {
      p.row_number = k - 1, p.row_offset = 12 | ST20_SRD_OFFSET_CONTINUATION;
      p.row_length = 10, p.row2_length = 30;
    } else {
      p.row_number = 11, p.row_offset = 12, p.row_length = 10;
    }
    v.push_back(p);
  }
  return v;
}

std::vector<uint8_t> CrossingImage(uint32_t frame, size_t stride) {
  std::vector<uint8_t> img(12 * stride, 0);
  for (const ut20_pkt& p : Crossing(frame)) {
    const size_t line = p.row_number, at = p.row_offset & 0x7fff ? 30 : 0;
    Put(img, line * stride + at, p, 0, p.row_length);
    if (p.row_offset & ST20_SRD_OFFSET_CONTINUATION)
      Put(img, (line + 1) * stride, p, p.row_length, p.row2_length);
  }
  return img;
}

}  // namespace

TEST_P(St20RxOracleTest, ProgressiveInOrder) {
  Make(1);
  Feed(Frames(0, 20));

  std::string want;
  for (uint32_t f = 0; f < 20; f++) want += Whole(f);
  EXPECT_EQ(DeliveriesOf(ctx_), want);
  EXPECT_EQ(StatsOf(ctx_), "p.packets=160 p.bytes=" + Bytes(160) +
                               " p.frames=20 p.reordered_packets=114 pkts_received=160"
                               " bytes_received=" +
                               Bytes(160) + " partial_r=20");
  for (int f = 0; f < 20; f++) ExpectImage(f, Image(f, All()));
  EXPECT_EQ(ut20_frames_received(ctx_), 20);
}

TEST_P(St20RxOracleTest, PayloadTypeAndSsrcMismatchDropped) {
  Make(1);
  ut20_ctx_set_pt(ctx_, 96);
  ut20_ctx_set_ssrc(ctx_, 0xabcd);

  std::vector<ut20_pkt> v = Frames(0, 6);
  for (auto& p : v) {
    p.pt = 96;
    p.ssrc = 0xabcd;
  }
  v[1 * kH + 3].pt = 97;
  v[2 * kH + 5].ssrc = 0x1;
  v[3 * kH + 0].pt = 98; /* the pt is judged before the ssrc */
  v[3 * kH + 0].ssrc = 0x2;
  v[4 * kH + 7].pt = 0;
  Feed(v);

  EXPECT_EQ(DeliveriesOf(ctx_), Whole(0) + Whole(5));
  ExpectImage(0, Image(0, All()));
  ExpectImage(1, Image(5, All()));
  EXPECT_EQ(StatsOf(ctx_),
            "p.packets=44 p.bytes=" + Bytes(44) +
                " p.frames=2 p.err_packets=4 p.lost_packets=4 p.reordered_packets=27"
                " pkts_received=44 lost_packets=4 pkts_unrecovered=4 wrong_ssrc=1"
                " wrong_pt=3 bytes_received=" +
                Bytes(44) + " frames_incomplete=4 partial_r=2");
}

TEST_P(St20RxOracleTest, InterlacedFields) {
  Make(1);
  ut20_ctx_set_interlaced(ctx_, true);

  std::vector<ut20_pkt> v = Frames(0, 4);
  for (uint32_t f = 1; f < 4; f += 2)
    for (int i = 0; i < kH; i++) v[f * kH + i].row_number |= ST20_SECOND_FIELD;
  Feed(v);

  EXPECT_EQ(DeliveriesOf(ctx_), Whole(0) + Whole(1, "pkts=8/8/0 meta=0", 1) + Whole(2) +
                                    Whole(3, "pkts=8/8/0 meta=0", 1));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=32 p.bytes=" + Bytes(32) +
                               " p.frames=4 p.reordered_packets=18 pkts_received=32"
                               " bytes_received=" +
                               Bytes(32) + " first_field=2 second_field=2 partial_r=4");
  for (int f = 0; f < 4; f++) ExpectImage(f, Image(f, All()));
}

TEST_P(St20RxOracleTest, SecondFieldOfProgressiveDropped) {
  Make(1);

  std::vector<ut20_pkt> v = Frames(0, 3);
  for (int i = 0; i < kH; i++) v[1 * kH + i].row_number |= ST20_SECOND_FIELD;
  Feed(v);

  EXPECT_EQ(DeliveriesOf(ctx_), Whole(0) + Whole(2));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=16 p.bytes=" + Bytes(16) +
                               " p.frames=2 p.err_packets=8 p.reordered_packets=6"
                               " pkts_received=16 bytes_received=" +
                               Bytes(16) + " wrong_interlace=8 partial_r=2");
}

TEST_P(St20RxOracleTest, LineCrossingPacketsContiguousLines) {
  Make(1, 12);
  std::vector<ut20_pkt> v;
  for (uint32_t f = 0; f < 6; f++) {
    std::vector<ut20_pkt> one = Crossing(f);
    v.insert(v.end(), one.begin(), one.end());
  }
  Feed(v);

  EXPECT_EQ(ut20_delivery_count(ctx_), 6);
  for (int f = 0; f < 6; f++) ExpectImage(f, CrossingImage(f, kLine));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=78 p.bytes=" +
                               std::to_string(78 * ut20_video_hdr_len() + 2880 + 60 * 6) +
                               " p.frames=6 p.reordered_packets=55 pkts_received=78"
                               " bytes_received=" +
                               std::to_string(78 * ut20_video_hdr_len() + 2880 + 60 * 6) +
                               " partial_r=6");
}

TEST_P(St20RxOracleTest, LineCrossingPacketsPaddedLines) {
  Make(1, 12);
  ut20_ctx_set_linesize(ctx_, 48);
  std::vector<ut20_pkt> v;
  for (uint32_t f = 0; f < 6; f++) {
    std::vector<ut20_pkt> one = Crossing(f);
    v.insert(v.end(), one.begin(), one.end());
  }
  Feed(v);

  EXPECT_EQ(ut20_delivery_count(ctx_), 6);
  for (int f = 0; f < 6; f++) ExpectImage(f, CrossingImage(f, 48));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=78 p.bytes=" +
                               std::to_string(78 * ut20_video_hdr_len() + 2880 + 60 * 6) +
                               " p.frames=6 p.reordered_packets=55 pkts_received=78"
                               " bytes_received=" +
                               std::to_string(78 * ut20_video_hdr_len() + 2880 + 60 * 6) +
                               " partial_r=6");
}

TEST_P(St20RxOracleTest, RetransmitBit) {
  Make(1);

  std::vector<ut20_pkt> v = Frames(0, 4);
  for (uint32_t f = 0; f < 4; f++) v[f * kH + 2 + f].row_length |= ST20_RETRANSMIT;
  v.insert(v.begin() + (ptrdiff_t)(3 * kH) + 8,
           v[3 * kH + 5]); /* a retransmit of a packet got */
  Feed(v);

  EXPECT_EQ(DeliveriesOf(ctx_), Whole(0) + Whole(1) + Whole(2) + Whole(3));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=33 p.bytes=" + Bytes(33) +
                               " p.frames=4 p.reordered_packets=18 pkts_received=32"
                               " redundant=1 bytes_received=" +
                               Bytes(33) + " retransmit=5 partial_r=4");
  for (int f = 0; f < 4; f++) ExpectImage(f, Image(f, All()));
}

TEST_P(St20RxOracleTest, UserMetaPackets) {
  Make(1);
  ut20_ctx_enable_user_meta(ctx_);

  auto meta = [](uint32_t frame, uint16_t len, uint16_t data_len, uint8_t fill) {
    ut20_pkt p = Pkt(frame, 0);
    p.row_length = len | UT20_ROW_LEN_USER_META;
    p.data_len = data_len;
    p.fill = fill;
    return p;
  };
  std::vector<ut20_pkt> v;
  v.push_back(meta(0, 5, 0, 0x50)); /* first of its frame */
  for (int i = 0; i < kH; i++) v.push_back(Pkt(0, i));
  for (int i = 0; i < kH - 1; i++) v.push_back(Pkt(1, i));
  v.push_back(meta(1, 9, 0, 0x60)); /* between the data */
  v.push_back(Pkt(1, kH - 1));
  for (int i = 0; i < kH - 1; i++) v.push_back(Pkt(2, i));
  v.push_back(meta(2, 1100, 0, 0x70)); /* more than the buffer holds */
  v.push_back(meta(2, 30, 10, 0x80));  /* more than the packet carries */
  v.push_back(Pkt(2, kH - 1));
  for (int i = 0; i < kH - 1; i++) v.push_back(Pkt(3, i));
  v.push_back(meta(3, 5, 0, 0x90));
  v.push_back(Pkt(3, kH - 1));
  v.push_back(meta(3, 7, 0, 0xa0)); /* after the frame is complete */
  Feed(v);

  EXPECT_EQ(DeliveriesOf(ctx_), Whole(0, "pkts=8/8/0 meta=5") +
                                    Whole(1, "pkts=8/8/0 meta=9") + Whole(2) +
                                    Whole(3, "pkts=8/8/0 meta=5"));
  EXPECT_EQ(StatsOf(ctx_),
            "p.packets=36 p.bytes=3538 p.frames=4 p.err_packets=2 p.reordered_packets=18"
            " pkts_received=32 redundant=1 bytes_received=3538 user_meta=3"
            " user_meta_err=2 partial_r=4");
  ASSERT_EQ(ut20_delivery_count(ctx_), 4);
  const uint8_t base[] = {0x50, 0x60, 0, 0x90};
  const int len[] = {5, 9, 0, 5};
  for (int f = 0; f < 4; f++)
    for (int j = 0; j < len[f]; j++)
      EXPECT_EQ(ut20_delivery_get(ctx_, f)->user_meta[j], (uint8_t)(base[f] + j));
  for (int f = 0; f < 4; f++) ExpectImage(f, Image(f, All()));
}

TEST_P(St20RxOracleTest, OutOfOrderAndDuplicatePackets) {
  Make(1);

  std::vector<ut20_pkt> v;
  auto frame = [&](uint32_t f, const std::vector<int>& order) {
    for (int i : order) v.push_back(Pkt(f, i));
  };
  frame(0, {0, 2, 1, 3, 5, 4, 7, 6});          /* reordered within the frame */
  frame(1, {0, 1, 1, 2, 3, 3, 3, 4, 5, 6, 7}); /* duplicates on the same port */
  v.push_back(Pkt(1, 4));                      /* and one after the frame is complete */
  frame(2, {1, 0, 2, 3, 4, 5, 6, 7});          /* the first packet got is not the first */
  frame(3, {0, 1, 2, 3, 4, 5, 7});             /* one lost */
  frame(4, {7, 6, 5, 4, 3, 2, 1, 0});          /* all reversed */
  frame(5, {0, 1, 2, 3, 4, 5, 6, 7});
  v.push_back(Pkt(5, 3)); /* a late one: the slot has no frame any more */
  Feed(v);

  EXPECT_EQ(DeliveriesOf(ctx_),
            Whole(0) + Whole(1, "pkts=8/11/0 meta=0") + Whole(2) + Whole(4) + Whole(5));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=52 p.bytes=" + Bytes(52) +
                               " p.frames=5 p.lost_packets=1 p.reordered_packets=33"
                               " pkts_received=47 lost_packets=1 pkts_unrecovered=1"
                               " redundant=5 bytes_received=" +
                               Bytes(52) + " frames_incomplete=1 partial_r=5");
  EXPECT_EQ(ut20_redundant_error_cnt(ctx_, MTL_SESSION_PORT_P), 1u);
  const int delivered[] = {0, 1, 2, 4, 5};
  for (int i = 0; i < 5; i++) ExpectImage(i, Image(delivered[i], All()));
}

TEST_P(St20RxOracleTest, RedundantPorts) {
  Make(2);
  const uint8_t P = MTL_SESSION_PORT_P, R = MTL_SESSION_PORT_R;

  std::vector<ut20_pkt> v;
  /* frame 0: both ports carry all, interleaved in runs */
  for (int i = 0; i < 4; i++) v.push_back(Pkt(0, i, P));
  for (int i = 0; i < kH; i++) v.push_back(Pkt(0, i, R));
  for (int i = 4; i < kH; i++) v.push_back(Pkt(0, i, P));
  /* frame 1: P has the first half, R the second */
  for (int i = 0; i < 4; i++) v.push_back(Pkt(1, i, P));
  for (int i = 4; i < kH; i++) v.push_back(Pkt(1, i, R));
  /* frame 2: P alone */
  for (int i = 0; i < kH; i++) v.push_back(Pkt(2, i, P));
  /* frame 3: R alone */
  for (int i = 0; i < kH; i++) v.push_back(Pkt(3, i, R));
  /* frame 4: alternating packet by packet */
  for (int i = 0; i < kH; i++) v.push_back(Pkt(4, i, i % 2 ? R : P));
  for (int i = 0; i < kH; i++) v.push_back(Pkt(4, i, i % 2 ? P : R));
  Feed(v);

  EXPECT_EQ(DeliveriesOf(ctx_),
            Whole(0, "pkts=8/4/8 meta=0") +
                Whole(1, "pkts=8/4/4 meta=0")
                    .replace(Whole(1).find("status=0"), 8, "status=1") +
                Whole(2) + Whole(3, "pkts=8/0/8 meta=0") +
                Whole(4, "pkts=8/4/4 meta=0")
                    .replace(Whole(4).find("status=0"), 8, "status=1"));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=28 p.bytes=" + Bytes(28) +
                               " p.frames=1 p.lost_packets=4 p.reordered_packets=5"
                               " r.packets=28 r.bytes=" +
                               Bytes(28) +
                               " r.frames=2 r.lost_packets=12 r.reordered=9"
                               " pkts_received=40 lost_packets=16 redundant=16"
                               " bytes_received=" +
                               Bytes(56) + " partial_p=4 partial_r=3");
  EXPECT_EQ(ut20_redundant_error_cnt(ctx_, MTL_SESSION_PORT_P), 4u);
  EXPECT_EQ(ut20_redundant_error_cnt(ctx_, MTL_SESSION_PORT_R), 4u);
  for (int f = 0; f < 5; f++) ExpectImage(f, Image(f, All()));
}

TEST_P(St20RxOracleTest, SliceMode) {
  Make(1);
  ut20_ctx_enable_slice(ctx_, 2);

  std::vector<ut20_pkt> v = Frames(0, 2);
  const int order[] = {0, 1, 4, 5, 2, 3, 6, 7};
  for (int i = 0; i < kH; i++) v.push_back(Pkt(2, order[i]));
  Feed(v);

  EXPECT_EQ(DeliveriesOf(ctx_), Whole(0) + Whole(1) + Whole(2));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=24 p.bytes=" + Bytes(24) +
                               " p.frames=3 p.reordered_packets=12 pkts_received=24"
                               " bytes_received=" +
                               Bytes(24) +
                               " slices_received=11 slice_merged=1 partial_r=3");
  std::ostringstream os;
  for (int i = 0; i < ut20_slice_event_count(ctx_); i++) {
    const ut20_slice_event* e = ut20_slice_event_get(ctx_, i);
    os << "[" << e->timestamp << " " << e->frame_recv_size << " " << e->frame_recv_lines
       << "]";
  }
  EXPECT_EQ(os.str(),
            "[1000 80 2][1000 160 4][1000 240 6][1000 320 8]"
            "[4003 80 2][4003 160 4][4003 240 6][4003 320 8]"
            "[7006 80 2][7006 240 6][7006 320 8]");
}

TEST_P(St20RxOracleTest, UserFrameCallback) {
  Make(1, 12);
  ut20_ctx_enable_uframe(ctx_, 3);

  std::vector<ut20_pkt> v = Crossing(0);
  std::vector<ut20_pkt> w = Crossing(1);
  v.insert(v.end(), w.begin(), w.end());
  Feed(v);

  const std::string frame_tail =
      "total=480 uframe=480 recv=480 f2=0 pkts=13/13/0 meta=0]";
  EXPECT_EQ(DeliveriesOf(ctx_),
            "[rtp=1000 status=0 " + frame_tail + "[rtp=4003 status=0 " + frame_tail);
  const std::string total = std::to_string(26 * ut20_video_hdr_len() + 960 + 20 * 6);
  EXPECT_EQ(StatsOf(ctx_), "p.packets=26 p.bytes=" + total +
                               " p.frames=2 p.reordered_packets=11 pkts_received=26"
                               " bytes_received=" +
                               total + " partial_r=2");
  /* one call per line a packet carries, the payload of the line in it */
  std::ostringstream want, got;
  for (uint32_t f = 0; f < 2; f++) {
    for (const ut20_pkt& p : Crossing(f)) {
      const bool cont = p.row_offset & ST20_SRD_OFFSET_CONTINUATION;
      const uint16_t off = p.row_offset & 0x7fff;
      want << "[" << p.ts << " " << p.row_number << "," << off << "," << p.row_length
           << " pg" << p.row_length / 5 << " b" << (int)p.fill << "]";
      if (cont)
        want << "[" << p.ts << " " << p.row_number + 1 << ",0," << p.row2_length << " pg"
             << p.row2_length / 5 << " b" << (int)(uint8_t)(p.fill + p.row_length) << "]";
    }
  }
  for (int i = 0; i < ut20_uframe_event_count(ctx_); i++) {
    const ut20_uframe_event* e = ut20_uframe_event_get(ctx_, i);
    got << "[" << e->timestamp << " " << e->row_number << "," << e->row_offset << ","
        << e->row_length << " pg" << e->pg_cnt << " b" << (int)e->first_byte << "]";
  }
  EXPECT_EQ(got.str(), want.str());
  ExpectImage(
      0, std::vector<uint8_t>((size_t)(12 * kLine), 0)); /* the app took the payloads */
}

TEST_P(St20RxOracleTest, SimulatedLossAll) {
  Make(1);
  ut20_ctx_enable_sim_loss(ctx_, 1.0f, 1, 1);
  Feed(Frames(0, 5));

  EXPECT_EQ(DeliveriesOf(ctx_), "");
  EXPECT_EQ(StatsOf(ctx_), "simulate_loss=40");
}

TEST_P(St20RxOracleTest, SimulatedLossNone) {
  Make(1);
  ut20_ctx_enable_sim_loss(ctx_, 0.0f, 4, 1);
  Feed(Frames(0, 5));

  std::string want;
  for (uint32_t f = 0; f < 5; f++) want += Whole(f);
  EXPECT_EQ(DeliveriesOf(ctx_), want);
  EXPECT_EQ(StatsOf(ctx_).find("simulate_loss"), std::string::npos);
}

/* the drops follow the RNG, one roll per packet, so they do not depend on the burst */
TEST_P(St20RxOracleTest, SimulatedLossSeededSameForEveryBurst) {
  auto run = [&](int burst_size) {
    ut20_test_ctx* c = ut20_ctx_create_geom(1, kH);
    ut20_ctx_enable_delivery_log(c);
    ut20_ctx_enable_sim_loss(c, 0.2f, 3, 12345);
    std::vector<ut20_pkt> v = Frames(0, 40);
    ut20_feed_burst(c, v.data(), (int)v.size(), burst_size);
    std::string out = StatsOf(c) + " " + DeliveriesOf(c);
    ut20_ctx_destroy(c);
    return out;
  };
  ASSERT_EQ(ut20_init(), 0);
  const std::string base = run(1);
  EXPECT_EQ(run(burst()), base);
  EXPECT_NE(base.find("simulate_loss="), std::string::npos);
}

TEST_P(St20RxOracleTest, RtcpRxSeesEveryPacketBeforeTheHandler) {
  Make(1);
  ut20_ctx_set_pt(ctx_, 96);
  ASSERT_EQ(ut20_ctx_enable_rtcp_rx(ctx_, MTL_SESSION_PORT_P), 0);

  std::vector<ut20_pkt> v = Frames(0, 3);
  for (auto& p : v) p.pt = 96, p.ssrc = 0x1234;
  v[kH + 5].pt = 97; /* the handler drops it, the RTCP RX counts it */
  v.erase(v.begin() + (ptrdiff_t)(2 * kH) + 3); /* never on the wire */
  Feed(v);

  struct ut20_rtcp_rx_stats rtcp;
  ut20_rtcp_rx_stats(ctx_, MTL_SESSION_PORT_P, &rtcp);
  EXPECT_EQ(rtcp.ssrc, 0x1234u);
  EXPECT_EQ(rtcp.rtp_received, 23u);
  EXPECT_EQ(rtcp.last_seq, 2 * kH + 7);
  EXPECT_EQ(rtcp.last_cont, 2 * kH + 2);
  EXPECT_EQ(DeliveriesOf(ctx_), Whole(0));
  EXPECT_EQ(StatsOf(ctx_), "p.packets=22 p.bytes=" + Bytes(22) +
                               " p.frames=1 p.err_packets=1 p.lost_packets=1"
                               " p.reordered_packets=10 pkts_received=22 lost_packets=1"
                               " pkts_unrecovered=1 wrong_pt=1 bytes_received=" +
                               Bytes(22) + " frames_incomplete=1 partial_r=1");
  ut20_ctx_disable_rtcp_rx(ctx_, MTL_SESSION_PORT_P);
}

TEST_P(St20RxOracleTest, SimulatedLossHidesPacketsFromRtcpRx) {
  Make(1);
  ASSERT_EQ(ut20_ctx_enable_rtcp_rx(ctx_, MTL_SESSION_PORT_P), 0);
  ut20_ctx_enable_sim_loss(ctx_, 1.0f, 1, 1);
  std::vector<ut20_pkt> v = Frames(0, 2);
  for (auto& p : v) p.ssrc = 0x99;
  Feed(v);

  struct ut20_rtcp_rx_stats rtcp;
  ut20_rtcp_rx_stats(ctx_, MTL_SESSION_PORT_P, &rtcp);
  EXPECT_EQ(rtcp.rtp_received, 0u);
  EXPECT_EQ(StatsOf(ctx_), "simulate_loss=16");
  ut20_ctx_disable_rtcp_rx(ctx_, MTL_SESSION_PORT_P);
}

/* a burst goes to the ring whole or not at all (a ring of 32 slots holds 31); the
 * packets of a burst it could not take are handled at once, off the control thread, and
 * with no base sequence number yet every one of them is refused */
TEST_P(St20RxOracleTest, PacketLcoreRingTakesWholeBurstsWhileItHasRoom) {
  Make(1);
  ASSERT_EQ(ut20_ctx_enable_pkt_ring(ctx_, 32), 0);
  Feed(Frames(0, 5)); /* 40 packets */

  int queued = 0, fallback = 0;
  std::set<int> frames_handled;
  for (int at = 0; at < 40; at += burst()) {
    const int n = std::min(burst(), 40 - at);
    if (queued + n <= 31) {
      queued += n;
    } else {
      fallback += n;
      for (int i = at; i < at + n; i++) frames_handled.insert(i / kH);
    }
  }
  EXPECT_EQ(ut20_pkt_ring_count(ctx_), queued);
  EXPECT_EQ(DeliveriesOf(ctx_), "");
  std::ostringstream stats;
  if (fallback)
    stats << "p.err_packets=" << fallback << " idx_dropped=" << fallback
          << " enqueue_fallback=" << fallback << " ";
  stats << "frames_incomplete=" << frames_handled.size() - 1;
  EXPECT_EQ(StatsOf(ctx_), fallback ? stats.str() : "");
  EXPECT_EQ(ut20_pkt_ring_drain(ctx_), (uint32_t)queued);
}

TEST_P(St20RxOracleTest, RtpLevelSession) {
  Make(1);
  ut20_ctx_enable_rtp(ctx_);
  ut20_ctx_set_pt(ctx_, 96);

  std::vector<ut20_pkt> v = Frames(0, 3);
  for (auto& p : v) p.pt = 96;
  v[5].pt = 1;
  Feed(v);

  EXPECT_EQ(StatsOf(ctx_), "p.packets=23 p.bytes=" + Bytes(23) +
                               " p.frames=3 p.err_packets=1 p.lost_packets=1"
                               " p.reordered_packets=6 pkts_received=23 lost_packets=1"
                               " wrong_pt=1 bytes_received=" +
                               Bytes(23));
}

TEST_P(St20RxOracleTest, St22Frames) {
  Make(1);
  ASSERT_EQ(ut20_ctx_attach_st22(ctx_, false, 4096), 0);

  ut20_feed_st22_burst(ctx_, 100, 1000, 12, 3, 1000, burst());

  std::vector<uint8_t> last(3000);
  for (int k = 0; k < 3; k++)
    for (int j = 0; j < 1000; j++) last[k * 1000 + j] = (uint8_t)(11 * 3 + k + j);
  EXPECT_EQ(ut20_st22_frames_ready(ctx_), 12u);
  EXPECT_EQ(ut20_st22_last_frame_size(ctx_), 3000u);
  EXPECT_EQ(ut20_st22_last_frame_hash(ctx_), ut20_fnv1a_hash(last.data(), last.size()));
  EXPECT_EQ(StatsOf(ctx_),
            "p.packets=36 p.bytes=38088 p.frames=12 p.reordered_packets=11"
            " pkts_received=36 bytes_received=38088");
}
