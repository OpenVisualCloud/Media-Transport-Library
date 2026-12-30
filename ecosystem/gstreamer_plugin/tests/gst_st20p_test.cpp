/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "gst_st20p_harness.h"

/* Do not report what GLib keeps until the exit. Fill each new buffer, so that a byte that
 * nobody wrote is not 0 by luck. */
extern "C" const char* __asan_default_options() {
  return "detect_leaks=0:max_malloc_fill_size=1073741824";
}

struct Picture {
  GstVideoFormat fmt;
  int width;
  int height;
  bool interlaced = false;

  /* of one picture of the session: a field if interlaced */
  int lines() const {
    return interlaced ? height / 2 : height;
  }
  bool v210() const {
    return fmt == GST_VIDEO_FORMAT_v210;
  }
  size_t wireSize() const {
    return static_cast<size_t>(width) * lines() * 5 / 2;
  }
};

/* gtest prints it in the name of a case */
static void PrintTo(const Picture& p, std::ostream* os) {
  *os << gst_video_format_to_string(p.fmt) << "_" << p.width << "x" << p.height
      << (p.interlaced ? "i" : "");
}

/* sample n of a line in the order of the wire: Cb Y Cr Y */
static uint16_t sample(int line, int n) {
  return (line * 37 + n * 13 + n / 64) & 0x3ff;
}

static std::vector<uint8_t> wirePicture(const Picture& p) {
  std::vector<uint8_t> wire;
  for (int line = 0; line < p.lines(); line++) {
    for (int n = 0; n < p.width * 2; n += 4) {
      uint64_t pg = 0;
      for (int i = 0; i < 4; i++) pg = pg << 10 | sample(line, n + i);
      for (int shift = 32; shift >= 0; shift -= 8) wire.push_back(pg >> shift);
    }
  }
  return wire;
}

struct Layout {
  gsize offset[GST_VIDEO_MAX_PLANES] = {};
  gint stride[GST_VIDEO_MAX_PLANES] = {};
  gsize size = 0;
};

/* GStreamer's layout of a picture with this height, the lines padded by pad bytes more */
static Layout gstLayout(const Picture& p, int height, int pad = 0) {
  GstVideoInfo info;
  Layout l;
  gst_video_info_set_format(&info, p.fmt, p.width, height);
  for (guint plane = 0; plane < GST_VIDEO_INFO_N_PLANES(&info); plane++) {
    l.offset[plane] = l.size;
    l.stride[plane] = GST_VIDEO_INFO_PLANE_STRIDE(&info, plane) + pad;
    l.size += static_cast<gsize>(l.stride[plane]) * height;
  }
  return l;
}

/* where a sample is: v210 in a word with its shift, I422_10LE in 16 bits */
template <typename F>
static void forEachSample(const Picture& p, const Layout& l, F f) {
  for (int line = 0; line < p.lines(); line++) {
    for (int n = 0; n < p.width * 2; n++) {
      size_t i = n;
      int plane = p.v210() || n % 2 ? 0 : 1 + n / 2 % 2;
      size_t at = l.offset[plane] + static_cast<size_t>(l.stride[plane]) * line;
      if (p.v210())
        f(at + i / 3 * 4, n % 3 * 10, sample(line, n));
      else
        f(at + (plane ? i / 4 : i / 2) * 2, 0, sample(line, n));
    }
  }
}

static GstBuffer* pictureBuffer(const Picture& p, const Layout& l) {
  std::vector<uint8_t> data(l.size, 0xff);
  forEachSample(p, l, [&](size_t at, int shift, uint16_t value) {
    if (p.v210() && !shift) *reinterpret_cast<uint32_t*>(&data[at]) = 0;
    if (p.v210())
      *reinterpret_cast<uint32_t*>(&data[at]) |= static_cast<uint32_t>(value) << shift;
    else
      *reinterpret_cast<uint16_t*>(&data[at]) = value;
  });
  GstBuffer* buf = gst_buffer_new_allocate(nullptr, data.size(), nullptr);
  gst_buffer_fill(buf, 0, data.data(), data.size());
  return buf;
}

/* MTL's layout of a picture with this height: no padding, and a v210 line that starts in
 * the last pixel group of the line before. */
static GstBuffer* packedBuffer(const Picture& p, int height) {
  std::vector<uint32_t> data(p.v210() ? static_cast<size_t>(p.width) * height * 2 / 3
                                      : static_cast<size_t>(p.width) * height);
  uint16_t* data16 = reinterpret_cast<uint16_t*>(data.data());
  size_t luma = static_cast<size_t>(p.width) * height;
  for (int line = 0; line < p.lines(); line++) {
    for (int n = 0; n < p.width * 2; n++) {
      size_t at = static_cast<size_t>(line) * p.width * 2 + n;
      if (p.v210())
        data[at / 3] |= static_cast<uint32_t>(sample(line, n)) << at % 3 * 10;
      else if (n % 2)
        data16[at / 2] = sample(line, n);
      else
        data16[luma + n / 2 % 2 * luma / 2 + at / 4] = sample(line, n);
    }
  }
  GstBuffer* buf = gst_buffer_new_allocate(nullptr, data.size() * 4, nullptr);
  gst_buffer_fill(buf, 0, data.data(), data.size() * 4);
  return buf;
}

class GstSt20p : public ::testing::TestWithParam<Picture> {
 protected:
  void SetUp() override {
    gst_init(nullptr, nullptr);
  }

  static int send(const Picture& p, GstBuffer* buf, std::vector<uint8_t>& wire) {
    GstCaps* caps = gst_caps_new_simple(
        "video/x-raw", "format", G_TYPE_STRING, gst_video_format_to_string(p.fmt),
        "width", G_TYPE_INT, p.width, "height", G_TYPE_INT, p.height, "framerate",
        GST_TYPE_FRACTION, 25, 1, "interlace-mode", G_TYPE_STRING,
        p.interlaced ? "interleaved" : "progressive", nullptr);
    wire.assign(p.wireSize(), 0);
    int ret = ut_gst_st20p_tx(caps, buf, wire.data());
    gst_caps_unref(caps);
    return ret;
  }

  static void addMeta(const Picture& p, GstBuffer* buf, Layout l) {
    gst_buffer_add_video_meta_full(buf, GST_VIDEO_FRAME_FLAG_NONE, p.fmt, p.width,
                                   p.height, p.v210() ? 1 : 3, l.offset, l.stride);
  }

  std::vector<uint8_t> wire_;
};

class GstSt20pTx : public GstSt20p {};

TEST_P(GstSt20pTx, SendsTheDefaultLayout) {
  const Picture& p = GetParam();

  ASSERT_EQ(send(p, pictureBuffer(p, gstLayout(p, p.height)), wire_), 1);
  EXPECT_TRUE(wire_ == wirePicture(p));
}

TEST_P(GstSt20pTx, SendsAPictureWithoutPadding) {
  const Picture& p = GetParam();

  ASSERT_EQ(send(p, packedBuffer(p, p.height), wire_), 1);
  EXPECT_TRUE(wire_ == wirePicture(p));
}

/* the same as the case above if the picture is not interlaced */
TEST_P(GstSt20pTx, SendsAFieldWithoutPadding) {
  const Picture& p = GetParam();

  ASSERT_EQ(send(p, packedBuffer(p, p.lines()), wire_), 1);
  EXPECT_TRUE(wire_ == wirePicture(p));
}

/* what mtl_st20p_rx writes, read back from a file */
TEST_P(GstSt20pTx, SendsAFieldWithTheDefaultLayout) {
  const Picture& p = GetParam();

  ASSERT_EQ(send(p, pictureBuffer(p, gstLayout(p, p.lines())), wire_), 1);
  EXPECT_TRUE(wire_ == wirePicture(p));
}

TEST_P(GstSt20pTx, SendsTheLayoutOfTheVideoMeta) {
  const Picture& p = GetParam();
  Layout l = gstLayout(p, p.height, 256);
  GstBuffer* buf = pictureBuffer(p, l);

  addMeta(p, buf, l);
  ASSERT_EQ(send(p, buf, wire_), 1);
  EXPECT_TRUE(wire_ == wirePicture(p));
}

TEST_P(GstSt20pTx, RefusesAVideoMetaThatLeavesTheBuffer) {
  const Picture& p = GetParam();
  Layout l = gstLayout(p, p.height);
  GstBuffer* buf = pictureBuffer(p, l);

  l.stride[0] = static_cast<gint>(l.size / p.lines()) + 128;
  addMeta(p, buf, l);
  gst_buffer_ref(buf);
  EXPECT_EQ(send(p, buf, wire_), -1);
  EXPECT_EQ(GST_MINI_OBJECT_REFCOUNT_VALUE(buf), 1);
  gst_buffer_unref(buf);
}

/* An offset so large that the end of the plane wraps to an address in the buffer. */
TEST_P(GstSt20pTx, RefusesAVideoMetaThatStartsBeforeTheBuffer) {
  const Picture& p = GetParam();

  for (int plane = 0; plane < (p.v210() ? 1 : 3); plane++) {
    Layout l = gstLayout(p, p.height);
    GstBuffer* buf = pictureBuffer(p, l);

    l.offset[plane] = static_cast<gsize>(-4096);
    addMeta(p, buf, l);
    EXPECT_EQ(send(p, buf, wire_), -1) << "plane " << plane;
  }
}

/* A buffer that is larger than its picture, as an application gives it that rounds up to
 * pages. Only GStreamer's own size means its padding. */
TEST_P(GstSt20pTx, SendsAPictureWithoutPaddingAndWithATail) {
  const Picture& p = GetParam();

  for (gsize unit : {8, 4096, 65536, 2 * 1024 * 1024}) {
    GstBuffer* buf = packedBuffer(p, p.height);
    gsize size = gst_buffer_get_size(buf);
    gsize tail = (size / unit + 1) * unit - size;
    if (size + tail == gstLayout(p, p.height).size) continue;

    GstMemory* mem = gst_allocator_alloc(nullptr, size + tail, nullptr);
    GstMapInfo map;
    ASSERT_TRUE(gst_memory_map(mem, &map, GST_MAP_WRITE));
    memset(map.data, 0xff, map.size);
    gst_buffer_extract(buf, 0, map.data, size);
    gst_memory_unmap(mem, &map);
    gst_buffer_replace_all_memory(buf, mem);
    ASSERT_EQ(send(p, buf, wire_), 1) << "tail " << tail;
    EXPECT_TRUE(wire_ == wirePicture(p)) << "tail " << tail;
  }
}

/* Each memory block of a buffer is a picture. The last but one here is too small, or does
 * not hold the layout of the meta. */
TEST_P(GstSt20pTx, ReleasesABufferWithABlockThatItRefuses) {
  const Picture& p = GetParam();
  GstBuffer* packed_buf = packedBuffer(p, p.lines());
  gsize packed = gst_buffer_get_size(packed_buf);
  Layout l = gstLayout(p, p.lines());

  gst_buffer_unref(packed_buf);
  for (bool meta : {false, true}) {
    gsize size = meta ? packed : packed - 4;
    if (meta && l.size == packed) continue;
    auto good = [&] { return meta ? pictureBuffer(p, l) : packedBuffer(p, p.lines()); };
    for (int good_blocks : {0, 1, 2}) {
      for (int late : {0, 1}) {
        GstBuffer* buf = gst_buffer_new();
        for (int i = 0; i < good_blocks; i++) buf = gst_buffer_append(buf, good());
        gst_buffer_append_memory(buf, gst_allocator_alloc(nullptr, size, nullptr));
        buf = gst_buffer_append(buf, good());
        ASSERT_EQ(gst_buffer_n_memory(buf), static_cast<guint>(good_blocks + 2));
        if (meta) addMeta(p, buf, l);

        gst_buffer_ref(buf);
        ut_gst_st20p_tx_set_late_done(late);
        EXPECT_EQ(send(p, buf, wire_), -1);
        ut_gst_st20p_tx_set_late_done(0);
        EXPECT_EQ(GST_MINI_OBJECT_REFCOUNT_VALUE(buf), 1)
            << "size " << size << " good blocks " << good_blocks << " late " << late;
        gst_buffer_unref(buf);
      }
    }
  }
}

TEST_P(GstSt20pTx, ReleasesTheBufferWithoutAFrame) {
  const Picture& p = GetParam();
  GstBuffer* buf = packedBuffer(p, p.height);

  gst_buffer_ref(buf);
  ut_gst_st20p_tx_set_no_frame(1);
  EXPECT_EQ(send(p, buf, wire_), -1);
  ut_gst_st20p_tx_set_no_frame(0);
  EXPECT_EQ(GST_MINI_OBJECT_REFCOUNT_VALUE(buf), 1);
  gst_buffer_unref(buf);
}

TEST_P(GstSt20pTx, ReleasesTheBufferWithoutHeapMemory) {
  const Picture& p = GetParam();

  for (int call : {1, 2}) {
    GstBuffer* buf = packedBuffer(p, p.height);
    gst_buffer_ref(buf);
    ut_gst_st20p_tx_fail_malloc(call);
    int ret = send(p, buf, wire_);
    /* the copy path of v210 allocates nothing */
    bool copies = ut_gst_st20p_tx_fail_malloc(0);
    EXPECT_EQ(ret, copies ? 1 : -1) << "call " << call;
    EXPECT_EQ(GST_MINI_OBJECT_REFCOUNT_VALUE(buf), 1) << "call " << call;
    gst_buffer_unref(buf);
  }
}

class GstSt20pRx : public GstSt20p {};

TEST_P(GstSt20pRx, FillsTheDefaultLayout) {
  const Picture& p = GetParam();
  std::vector<uint8_t> wire = wirePicture(p);
  Layout l = gstLayout(p, p.lines());
  GstMapInfo map;
  size_t wrong = 0;

  GstBuffer* buf = ut_gst_st20p_rx(p.v210() ? "v210" : "YUV422PLANAR10LE", p.width,
                                   p.height, p.interlaced, wire.data());
  ASSERT_NE(buf, nullptr);
  ASSERT_TRUE(gst_buffer_map(buf, &map, GST_MAP_READ));
  EXPECT_EQ(map.size, l.size);
  if (map.size == l.size)
    forEachSample(p, l, [&](size_t at, int shift, uint16_t value) {
      uint32_t word = p.v210() ? *reinterpret_cast<uint32_t*>(map.data + at)
                               : *reinterpret_cast<uint16_t*>(map.data + at);
      wrong += (word >> shift & (p.v210() ? 0x3ff : 0xffff)) != value;
    });
  EXPECT_EQ(wrong, 0u);

  /* the padding of each line */
  size_t dirty = 0;
  for (guint plane = 0; map.size == l.size && plane < (p.v210() ? 1u : 3u); plane++) {
    int used = p.v210() ? (p.width * 2 + 2) / 3 * 4 : p.width * (plane ? 1 : 2);
    for (int line = 0; line < p.lines(); line++) {
      const uint8_t* start =
          map.data + l.offset[plane] + static_cast<size_t>(line) * l.stride[plane];
      for (int i = used; i < l.stride[plane]; i++) dirty += start[i] != 0;
    }
  }
  EXPECT_EQ(dirty, 0u);
  gst_buffer_unmap(buf, &map);
  gst_buffer_unref(buf);
}

TEST_P(GstSt20pRx, ReleasesTheBufferWithoutAFrame) {
  const Picture& p = GetParam();
  std::vector<uint8_t> wire = wirePicture(p);
  int live = ut_gst_st20p_rx_live_buffers();

  ut_gst_st20p_rx_set_no_frame(1);
  EXPECT_EQ(ut_gst_st20p_rx(p.v210() ? "v210" : "YUV422PLANAR10LE", p.width, p.height,
                            p.interlaced, wire.data()),
            nullptr);
  ut_gst_st20p_rx_set_no_frame(0);
  EXPECT_EQ(ut_gst_st20p_rx_live_buffers(), live);
}

/* 1920 has no padding, 1290 padding only, 1280 and 2048 also lines that end in a group */
static const Picture pictures[] = {
    {GST_VIDEO_FORMAT_v210, 1920, 1080},
    {GST_VIDEO_FORMAT_v210, 1280, 720},
    {GST_VIDEO_FORMAT_v210, 1290, 720},
    {GST_VIDEO_FORMAT_v210, 2048, 1080},
    {GST_VIDEO_FORMAT_v210, 1920, 1080, true},
    {GST_VIDEO_FORMAT_v210, 1280, 1080, true},
    {GST_VIDEO_FORMAT_I422_10LE, 1280, 720},
    {GST_VIDEO_FORMAT_I422_10LE, 1282, 720},
    {GST_VIDEO_FORMAT_I422_10LE, 1286, 720},
    {GST_VIDEO_FORMAT_I422_10LE, 1920, 1080, true},
    {GST_VIDEO_FORMAT_I422_10LE, 1282, 1080, true},
};

INSTANTIATE_TEST_SUITE_P(Pictures, GstSt20pTx, ::testing::ValuesIn(pictures),
                         ::testing::PrintToStringParamName());
INSTANTIATE_TEST_SUITE_P(Pictures, GstSt20pRx, ::testing::ValuesIn(pictures),
                         ::testing::PrintToStringParamName());

TEST_F(GstSt20p, TxHasTheFrameSizeBeforeTheSessionIsReady) {
  const Picture p = {GST_VIDEO_FORMAT_v210, 1920, 1080};

  ASSERT_EQ(send(p, packedBuffer(p, p.height), wire_), 1);
  EXPECT_FALSE(ut_gst_st20p_tx_ready_before_size());
}

/* DPDK starts only once in a process, so MTL has to outlive a pipeline. */
TEST(GstMtlCommon, ASecondPipelineGetsARunningMtl) {
  mtl_handle first = ut_gst_common_init();
  mtl_handle both = ut_gst_common_init();

  ASSERT_NE(first, nullptr);
  EXPECT_EQ(both, first);
  EXPECT_EQ(ut_gst_common_deinit(both), 0);
  EXPECT_TRUE(ut_gst_common_runs());
  EXPECT_EQ(ut_gst_common_deinit(first), 0);
  EXPECT_FALSE(ut_gst_common_runs());

  mtl_handle second = ut_gst_common_init();
  ASSERT_NE(second, nullptr);
  EXPECT_TRUE(ut_gst_common_runs());
  EXPECT_EQ(ut_gst_common_deinit(second), 0);
  EXPECT_FALSE(ut_gst_common_runs());
}

/* The child has the memory of MTL but not its threads. */
TEST(GstMtlCommon, AChildOfForkGetsNoMtl) {
  mtl_handle handle = ut_gst_common_init();
  ASSERT_NE(handle, nullptr);

  pid_t child = fork();
  ASSERT_GE(child, 0);
  if (!child) _exit(ut_gst_common_init() ? 1 : 0);
  int status = -1;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  EXPECT_EQ(ut_gst_common_deinit(handle), 0);
}
