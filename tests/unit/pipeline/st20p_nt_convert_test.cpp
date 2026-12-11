/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The non-temporal blocked st20p conversion. st_frame_convert_nt() converts 8 lines at a
 * time into a scratch and streams each block to the frame; it must write exactly the
 * bytes the stock st20_* converters write, and fall back to one stock call wherever it
 * cannot block: an unaligned destination, a short or missing scratch, or a v210 width
 * the kernels cannot take a line at a time. st_frame_nt_scratch_init() only allocates a
 * scratch where it can be used, and a conversion that finds it held converts without it;
 * a session takes one only with the Sapphire Rapids tuning, and picks the flags that
 * turn it off and the format that sizes it.
 * st20p_tx_convert_block() lets an app build a wire-format frame the same way from
 * blocks of its own source lines, through a scratch its first staged call allocates.
 *
 * Run:   ./build_unit/tests/unit/UnitTest
 *          --gtest_filter='*St20p*NtConvert*:*St20pTxConvertBlock*:*St20p*NtScratch*'
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <tuple>
#include <vector>

#include "common/ut_common.h"
#include "pipeline/st20p_harness.h"
#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st_convert_harness.h"
#include "session/stderr_capture.h"
#include "st_convert_api.h"

namespace {

constexpr enum st_frame_fmt kBe10 = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
constexpr enum st_frame_fmt kYuv = ST_FRAME_FMT_YUV422PLANAR10LE;
constexpr enum st_frame_fmt kV210 = ST_FRAME_FMT_V210;

/* Planes back to back, each line line_pad bytes past its least linesize, the first plane
 * offset bytes past a 64-byte boundary. A v210 width that is not a multiple of 3 has no
 * whole-byte lines, so it gets linesize 0 as st_frame_init_plane_single_src() gives it.
 */
class Frame {
 public:
  Frame(enum st_frame_fmt fmt, uint32_t width, uint32_t height, size_t offset = 0,
        size_t line_pad = 0, bool interlaced = false) {
    memset(&f_, 0, sizeof(f_));
    f_.fmt = fmt;
    f_.width = width;
    f_.height = height;
    f_.interlaced = interlaced;
    const uint32_t lines = st_frame_data_height(&f_);
    const uint8_t planes = st_frame_fmt_planes(fmt);
    for (uint8_t p = 0; p < planes; p++) {
      size_t least = st_frame_least_linesize(fmt, width, p);
      f_.linesize[p] = least ? least + line_pad : 0;
      size_ += f_.linesize[p] * lines;
    }
    if (!size_) size_ = st_frame_size(fmt, width, lines, false);
    mem_ = static_cast<uint8_t*>(ut_aligned_alloc(64, (offset + size_ + 63) / 64 * 64));
    uint8_t* addr = mem_ + offset;
    for (uint8_t p = 0; p < planes; p++) {
      f_.addr[p] = addr;
      addr += f_.linesize[p] * lines;
    }
    f_.buffer_size = f_.data_size = size_;
  }
  ~Frame() {
    ut_aligned_free(mem_);
  }
  Frame(const Frame&) = delete;
  Frame& operator=(const Frame&) = delete;

  struct st_frame* get() {
    return &f_;
  }
  uint8_t* data() {
    return static_cast<uint8_t*>(f_.addr[0]);
  }
  size_t size() const {
    return size_;
  }
  void Fill(uint8_t value) {
    memset(data(), value, size_);
  }
  /* xorshift samples, kept to the 10 bits per sample each format carries */
  void FillRandom(uint32_t seed) {
    uint32_t x = seed;
    auto next = [&x]() {
      x ^= x << 13;
      x ^= x >> 17;
      x ^= x << 5;
      return x;
    };
    if (f_.fmt == kYuv) {
      uint16_t* s = reinterpret_cast<uint16_t*>(data());
      for (size_t i = 0; i < size_ / 2; i++) s[i] = next() & 0x3ff;
    } else if (f_.fmt == kV210) {
      uint32_t* s = reinterpret_cast<uint32_t*>(data());
      for (size_t i = 0; i < size_ / 4; i++) s[i] = next() & 0x3fffffff;
    } else {
      for (size_t i = 0; i < size_; i++) data()[i] = next();
    }
  }

 private:
  struct st_frame f_;
  uint8_t* mem_ = nullptr;
  size_t size_ = 0;
};

class Scratch {
 public:
  explicit Scratch(size_t size)
      : addr_(size ? ut_aligned_alloc(64, (size + 63) / 64 * 64) : nullptr) {
  }
  ~Scratch() {
    ut_aligned_free(addr_);
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
  void* get() {
    return addr_;
  }

 private:
  void* addr_;
};

/* The public st20_* converter on the whole field or frame, or a line at a time for a
 * padded source. */
int StockConvert(struct st_frame* src, struct st_frame* dst, bool per_line = false) {
  const uint32_t w = dst->width, h = st_frame_data_height(dst);
  const uint32_t step = per_line ? 1 : h;
  for (uint32_t line = 0; line < h; line += step) {
    auto s = [&](int p) {
      return static_cast<uint8_t*>(src->addr[p]) + src->linesize[p] * line;
    };
    auto d = [&](int p) {
      return static_cast<uint8_t*>(dst->addr[p]) + dst->linesize[p] * line;
    };
    auto pg = [](uint8_t* addr) {
      return reinterpret_cast<struct st20_rfc4175_422_10_pg2_be*>(addr);
    };
    auto u16 = [](uint8_t* addr) { return reinterpret_cast<uint16_t*>(addr); };
    int ret;
    if (src->fmt == kBe10 && dst->fmt == kYuv)
      ret = st20_rfc4175_422be10_to_yuv422p10le(pg(s(0)), u16(d(0)), u16(d(1)), u16(d(2)),
                                                w, step);
    else if (src->fmt == kBe10 && dst->fmt == kV210)
      ret = st20_rfc4175_422be10_to_v210(pg(s(0)), d(0), w, step);
    else if (src->fmt == kYuv && dst->fmt == kBe10)
      ret = st20_yuv422p10le_to_rfc4175_422be10(u16(s(0)), u16(s(1)), u16(s(2)), pg(d(0)),
                                                w, step);
    else if (src->fmt == kV210 && dst->fmt == kBe10)
      ret = st20_v210_to_rfc4175_422be10(s(0), pg(d(0)), w, step);
    else
      ret = -ENOTSUP;
    if (ret < 0) return ret;
  }
  return 0;
}

int (*g_real_convert)(struct st_frame* src, struct st_frame* dst);
int g_convert_calls;

int CountingConvert(struct st_frame* src, struct st_frame* dst) {
  g_convert_calls++;
  return g_real_convert(src, dst);
}

/* st_frame_convert_nt() with the converter calls counted in g_convert_calls */
int NtConvert(struct st_frame* src, struct st_frame* dst, void* scratch,
              size_t scratch_size) {
  ut_nt_ctx* ctx = ut_nt_create(src->fmt, dst->fmt);
  if (!ctx) return -EINVAL;
  g_real_convert = ut_nt_set_convert_func(ctx, CountingConvert);
  g_convert_calls = 0;
  int ret = ut_nt_convert_buf(ctx, scratch, scratch_size, src, dst);
  ut_nt_destroy(ctx);
  return ret;
}

size_t BlockScratchSize(struct st_frame* dst) {
  return ut_nt_block_scratch_size(dst->fmt, dst->width);
}

/* the converter calls of the NT path: one per block of 8 lines */
int BlockCalls(struct st_frame* dst) {
  return (int)((st_frame_data_height(dst) + 7) / 8);
}

/* The NT path also needs every dst plane on a cache line; back to back, the Cr plane of
 * 720x486 yuv422p10le starts 32 bytes off one, so that frame takes one stock call. */
int CallsIfPlanesAligned(struct st_frame* dst) {
  for (uint8_t p = 0; p < st_frame_fmt_planes(dst->fmt); p++)
    if ((uintptr_t)dst->addr[p] % 64) return 1;
  return BlockCalls(dst);
}

void ExpectSameBytes(const uint8_t* got, const uint8_t* want, size_t n) {
  if (!memcmp(got, want, n)) return;
  size_t i = 0;
  while (got[i] == want[i]) i++;
  ADD_FAILURE() << "first different byte at offset " << i << " of " << n;
}

struct Direction {
  enum st_frame_fmt src;
  enum st_frame_fmt dst;
  const char* name;
};

const Direction kDirections[] = {
    {kBe10, kYuv, "Be10ToYuv422p10le"},
    {kBe10, kV210, "Be10ToV210"},
    {kYuv, kBe10, "Yuv422p10leToBe10"},
    {kV210, kBe10, "V210ToBe10"},
};

const Direction kV210Directions[] = {
    {kBe10, kV210, "Be10ToV210"},
    {kV210, kBe10, "V210ToBe10"},
};

/* The NT output against the stock output, each over a fill the other does not use, so a
 * byte the NT path skips shows up as a difference; calls is the converter runs expected.
 */
void ExpectNtMatchesStock(Frame& src, Frame& nt, size_t scratch_size, int calls,
                          bool per_line = false) {
  Frame stock(nt.get()->fmt, nt.get()->width, nt.get()->height, 0, 0,
              nt.get()->interlaced);
  Scratch scratch(scratch_size);
  src.FillRandom(0x1234567);
  nt.Fill(0xa5);
  stock.Fill(0x5a);

  ASSERT_EQ(StockConvert(src.get(), stock.get(), per_line), 0);
  ASSERT_EQ(NtConvert(src.get(), nt.get(), scratch.get(), scratch_size), 0);
  EXPECT_EQ(g_convert_calls, calls);
  ExpectSameBytes(nt.data(), stock.data(), stock.size());
}

class St20pNtConvertTest
    : public ::testing::TestWithParam<std::tuple<Direction, uint32_t, uint32_t>> {};

/* 540 and 486 leave a 4 and a 6 line tail block; 720 wide lines are not whole cache
 * lines. */
TEST_P(St20pNtConvertTest, MatchesStockConverter) {
  const Direction d = std::get<0>(GetParam());
  const uint32_t w = std::get<1>(GetParam()), h = std::get<2>(GetParam());
  Frame src(d.src, w, h);
  Frame nt(d.dst, w, h);

  ExpectNtMatchesStock(src, nt, BlockScratchSize(nt.get()),
                       CallsIfPlanesAligned(nt.get()));
}

INSTANTIATE_TEST_SUITE_P(
    AllDirections, St20pNtConvertTest,
    ::testing::Combine(::testing::ValuesIn(kDirections), ::testing::Values(720u, 1920u),
                       ::testing::Values(1080u, 540u, 486u)),
    [](const ::testing::TestParamInfo<St20pNtConvertTest::ParamType>& info) {
      return std::string(std::get<0>(info.param).name) + "_" +
             std::to_string(std::get<1>(info.param)) + "x" +
             std::to_string(std::get<2>(info.param));
    });

class St20pNtConvertV210WidthTest
    : public ::testing::TestWithParam<std::tuple<Direction, uint32_t>> {};

/* v210 blocks need lines of whole 12-pixel-group batches and 422be10 blocks of whole
 * cache lines, a width that is a multiple of 48: 1944 is one of 24, and 1280 and 2048
 * lines are not even whole bytes. The scratch would fit any block. */
TEST_P(St20pNtConvertV210WidthTest, WidthNotAMultipleOf48FallsBackToStock) {
  const Direction d = std::get<0>(GetParam());
  const uint32_t w = std::get<1>(GetParam());
  Frame src(d.src, w, 720);
  Frame nt(d.dst, w, 720);

  ExpectNtMatchesStock(src, nt, ut_nt_block_scratch_size(kBe10, w) * 4, 1);
}

INSTANTIATE_TEST_SUITE_P(
    V210Directions, St20pNtConvertV210WidthTest,
    ::testing::Combine(::testing::ValuesIn(kV210Directions),
                       ::testing::Values(1280u, 2048u, 1944u)),
    [](const ::testing::TestParamInfo<St20pNtConvertV210WidthTest::ParamType>& info) {
      return std::string(std::get<0>(info.param).name) + "_" +
             std::to_string(std::get<1>(info.param)) + "x720";
    });

class St20pNtConvertLayoutTest : public ::testing::TestWithParam<Direction> {
 protected:
  static constexpr uint32_t kW = 1920;
  static constexpr uint32_t kH = 1080;
};

TEST_P(St20pNtConvertLayoutTest, UnalignedDestinationFallsBackToStock) {
  Frame src(GetParam().src, kW, kH);
  Frame nt(GetParam().dst, kW, kH, 8);

  ExpectNtMatchesStock(src, nt, BlockScratchSize(nt.get()), 1);
}

TEST_P(St20pNtConvertLayoutTest, PaddedSourceLinesMatchStock) {
  Frame src(GetParam().src, kW, kH, 0, 128);
  Frame nt(GetParam().dst, kW, kH);

  ExpectNtMatchesStock(src, nt, BlockScratchSize(nt.get()), BlockCalls(nt.get()), true);
}

TEST_P(St20pNtConvertLayoutTest, ScratchShortOfABlockFallsBackToStock) {
  Frame src(GetParam().src, kW, kH);
  Frame nt(GetParam().dst, kW, kH);

  ExpectNtMatchesStock(src, nt, BlockScratchSize(nt.get()) - 64, 1);
}

TEST_P(St20pNtConvertLayoutTest, NoScratchFallsBackToStock) {
  Frame src(GetParam().src, kW, kH);
  Frame nt(GetParam().dst, kW, kH);

  ExpectNtMatchesStock(src, nt, 0, 1);
}

/* An interlaced frame holds one 540-line field: 68 blocks, the last of 4 lines. */
TEST_P(St20pNtConvertLayoutTest, InterlacedFieldMatchesStock) {
  Frame src(GetParam().src, kW, kH, 0, 0, true);
  Frame nt(GetParam().dst, kW, kH, 0, 0, true);

  ExpectNtMatchesStock(src, nt, BlockScratchSize(nt.get()), 68);
}

INSTANTIATE_TEST_SUITE_P(AllDirections, St20pNtConvertLayoutTest,
                         ::testing::ValuesIn(kDirections),
                         [](const ::testing::TestParamInfo<Direction>& info) {
                           return std::string(info.param.name);
                         });

/* -EIO from the third block, -EAGAIN from any later one: only the -EIO may come back */
int FailFromTheThirdBlock(struct st_frame* src, struct st_frame* dst) {
  (void)src;
  (void)dst;
  g_convert_calls++;
  if (g_convert_calls < 3) return 0;
  return g_convert_calls == 3 ? -EIO : -EAGAIN;
}

TEST(St20pNtConvertErrorTest, ReturnsTheFirstBlockError) {
  ut_nt_ctx* ctx = ut_nt_create(kBe10, kYuv);
  ASSERT_NE(ctx, nullptr);
  ut_nt_set_convert_func(ctx, FailFromTheThirdBlock);
  Frame src(kBe10, 1920, 1080);
  Frame dst(kYuv, 1920, 1080);
  Scratch scratch(BlockScratchSize(dst.get()));
  g_convert_calls = 0;

  EXPECT_EQ(ut_nt_convert_buf(ctx, scratch.get(), BlockScratchSize(dst.get()), src.get(),
                              dst.get()),
            -EIO);
  ut_nt_destroy(ctx);
}

constexpr uint32_t kWidth = 1920;
constexpr uint32_t kHeight = 1080;

/* one block of 8 output lines of 1920 wide yuv422p10le: 8 * (3840 + 1920 + 1920) bytes */
constexpr size_t kYuvBlockSize = 61440;
/* one block of 8 output lines of 1920 wide v210: 8 * 5120 bytes */
constexpr size_t kV210BlockSize = 40960;

/* The src to dst converter and a scratch not set up yet, as in a fresh session ctx. */
class NtCtx {
 public:
  NtCtx(enum st_frame_fmt src, enum st_frame_fmt dst) : ctx_(ut_nt_create(src, dst)) {
  }
  ~NtCtx() {
    ut_nt_destroy(ctx_);
  }
  NtCtx(const NtCtx&) = delete;
  NtCtx& operator=(const NtCtx&) = delete;
  ut_nt_ctx* get() {
    return ctx_;
  }

 private:
  ut_nt_ctx* ctx_;
};

/* Init returns 0 and leaves the scratch without a buffer. */
void ExpectInitGetsNone(NtCtx& c, bool use_converter, enum st_frame_fmt dst_fmt,
                        uint32_t width) {
  ASSERT_NE(c.get(), nullptr);
  EXPECT_EQ(ut_nt_scratch_init(c.get(), use_converter, dst_fmt, width), 0);
  EXPECT_EQ(ut_nt_scratch_buf(c.get()), nullptr);
  EXPECT_EQ(ut_nt_scratch_size(c.get()), 0u);
}

/* dst_fmt alone sizes it, here neither of the converter's formats */
TEST(St20pNtScratchTest, InitAllocatesOneBlockOfTheDstFmt) {
  NtCtx c(kBe10, kYuv);
  ASSERT_NE(c.get(), nullptr);

  ASSERT_EQ(ut_nt_scratch_init(c.get(), true, kV210, kWidth), 0);
  EXPECT_NE(ut_nt_scratch_buf(c.get()), nullptr);
  EXPECT_EQ(ut_nt_scratch_size(c.get()), kV210BlockSize);
}

TEST(St20pNtScratchTest, NoConverterGetsNone) {
  NtCtx c(kBe10, kYuv);
  ExpectInitGetsNone(c, false, kYuv, kWidth);
}

/* 1944 v210 lines are whole bytes, but no whole 12-pixel-group batches */
TEST(St20pNtScratchTest, V210WidthNotAMultipleOf48GetsNone) {
  NtCtx c(kBe10, kV210);
  ExpectInitGetsNone(c, true, kV210, 1944);
}

TEST(St20pNtScratchTest, ConverterWithoutNtGetsNone) {
  NtCtx c(ST_FRAME_FMT_Y210, kBe10);
  ExpectInitGetsNone(c, true, kBe10, kWidth);
}

/* the converter takes 1280, but 1280 wide v210 lines are not whole bytes */
TEST(St20pNtScratchTest, DstFmtWithoutABlockSizeGetsNone) {
  NtCtx c(kBe10, kYuv);
  ExpectInitGetsNone(c, true, kV210, 1280);
}

TEST(St20pNtScratchTest, UinitFreesAndIsIdempotent) {
  NtCtx c(kBe10, kYuv);
  ASSERT_NE(c.get(), nullptr);
  ASSERT_EQ(ut_nt_scratch_init(c.get(), true, kYuv, kWidth), 0);
  ASSERT_NE(ut_nt_scratch_buf(c.get()), nullptr);

  ut_nt_scratch_uinit(c.get());
  EXPECT_EQ(ut_nt_scratch_buf(c.get()), nullptr);
  EXPECT_EQ(ut_nt_scratch_size(c.get()), 0u);
  ut_nt_scratch_uinit(c.get());
  EXPECT_EQ(ut_nt_scratch_buf(c.get()), nullptr);
}

/* Converts random 1920x1080 422be10 to yuv422p10le through c, against stock */
void ExpectConvertMatchesStock(NtCtx& c) {
  Frame src(kBe10, kWidth, kHeight);
  Frame nt(kYuv, kWidth, kHeight);
  Frame stock(kYuv, kWidth, kHeight);
  src.FillRandom(0x2468ace);
  nt.Fill(0xa5);
  stock.Fill(0x5a);

  ASSERT_EQ(StockConvert(src.get(), stock.get()), 0);
  ASSERT_EQ(ut_nt_convert(c.get(), src.get(), nt.get()), 0);
  ExpectSameBytes(nt.data(), stock.data(), stock.size());
}

/* Sets up the scratch of c for 1920 wide yuv422p10le and fills it with 0x77 */
uint8_t* InitMarkedScratch(NtCtx& c) {
  if (!c.get() || ut_nt_scratch_init(c.get(), true, kYuv, kWidth) < 0) return nullptr;
  uint8_t* scratch = static_cast<uint8_t*>(ut_nt_scratch_buf(c.get()));
  if (scratch) memset(scratch, 0x77, ut_nt_scratch_size(c.get()));
  return scratch;
}

TEST(St20pNtScratchTest, ConvertUsesAFreeScratchAndReleasesIt) {
  NtCtx c(kBe10, kYuv);
  uint8_t* scratch = InitMarkedScratch(c);
  ASSERT_NE(scratch, nullptr);
  ASSERT_EQ(ut_nt_scratch_size(c.get()), kYuvBlockSize);

  ExpectConvertMatchesStock(c);
  EXPECT_LT(std::count(scratch, scratch + kYuvBlockSize, 0x77), (long)kYuvBlockSize);
  EXPECT_FALSE(ut_nt_scratch_held(c.get()));
}

/* as when another app thread converts: the scratch stays untouched and stays held */
TEST(St20pNtScratchTest, ConvertWithTheScratchHeldConvertsWithoutIt) {
  NtCtx c(kBe10, kYuv);
  uint8_t* scratch = InitMarkedScratch(c);
  ASSERT_NE(scratch, nullptr);
  ASSERT_EQ(ut_nt_scratch_size(c.get()), kYuvBlockSize);
  ut_nt_scratch_hold(c.get(), true);

  ExpectConvertMatchesStock(c);
  EXPECT_EQ(std::count(scratch, scratch + kYuvBlockSize, 0x77), (long)kYuvBlockSize);
  EXPECT_TRUE(ut_nt_scratch_held(c.get()));
}

struct st20p_tx_ops SessionOps(enum st_frame_fmt input_fmt, uint32_t flags,
                               uint32_t width = kWidth, uint32_t height = kHeight,
                               bool interlaced = false) {
  struct st20p_tx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.input_fmt = input_fmt;
  ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
  ops.width = width;
  ops.height = height;
  ops.interlaced = interlaced;
  ops.flags = flags;
  return ops;
}

/* one block of 8 output lines of 1920 wide 422be10: 8 * 4800 bytes */
constexpr size_t kBe10BlockSize = 38400;

size_t TxScratchSize(const struct st20p_tx_ops& ops, bool spr_tuning = true) {
  EXPECT_EQ(ut20p_tx_init(), 0);
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(2);
  EXPECT_NE(ctx, nullptr);
  if (!ctx) return SIZE_MAX;
  ut20p_tx_ctx_set_spr_tuning(ctx, spr_tuning);
  EXPECT_EQ(ut20p_tx_ctx_set_wire_frames(ctx, &ops), 0);
  size_t size = ut20p_tx_nt_scratch_size(ctx);
  ut20p_tx_ctx_destroy(ctx);
  return size;
}

TEST(St20pTxNtScratchTest, DeriveSessionGetsNone) {
  EXPECT_EQ(TxScratchSize(SessionOps(kBe10, 0)), 0u);
}

TEST(St20pTxNtScratchTest, DisableFlagGetsNone) {
  EXPECT_EQ(TxScratchSize(SessionOps(kYuv, ST20P_TX_FLAG_DISABLE_NT_CONVERT)), 0u);
}

TEST(St20pTxNtScratchTest, ConvertingSessionGetsTheOutputBlockOnly) {
  EXPECT_EQ(TxScratchSize(SessionOps(kYuv, 0)), kBe10BlockSize);
  EXPECT_EQ(TxScratchSize(SessionOps(kV210, 0)), kBe10BlockSize);
}

TEST(St20pTxNtScratchTest, ConvertingSessionWithoutSprTuningGetsNone) {
  EXPECT_EQ(TxScratchSize(SessionOps(kYuv, 0), false), 0u);
  EXPECT_EQ(TxScratchSize(SessionOps(kV210, 0), false), 0u);
}

TEST(St20pTxNtScratchTest, ConvertingSessionWhoseScratchFailsFailsCreate) {
  ASSERT_EQ(ut20p_tx_init(), 0);
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(2);
  ASSERT_NE(ctx, nullptr);
  const struct st20p_tx_ops ops = SessionOps(kYuv, 0);
  ut20p_tx_fail_next_nt_scratch();

  EXPECT_EQ(ut20p_tx_ctx_set_wire_frames(ctx, &ops), -ENOMEM);
  ut20p_tx_ctx_destroy(ctx);
}

/* A two-framebuffer st20p TX session holding one got frame. */
class Session {
 public:
  ~Session() {
    if (ctx_) ut20p_tx_ctx_destroy(ctx_);
  }
  void Open(const struct st20p_tx_ops& ops, bool spr_tuning = true) {
    ASSERT_EQ(ut20p_tx_init(), 0);
    ctx_ = ut20p_tx_ctx_create(2);
    ASSERT_NE(ctx_, nullptr);
    ut20p_tx_ctx_set_spr_tuning(ctx_, spr_tuning);
    ASSERT_EQ(ut20p_tx_ctx_set_wire_frames(ctx_, &ops), 0);
    frame_ = ut20p_tx_get_frame(ctx_);
    ASSERT_NE(frame_, nullptr);
  }
  void Open(enum st_frame_fmt input_fmt, uint32_t flags) {
    Open(SessionOps(input_fmt, flags));
  }
  st20p_tx_handle handle() {
    return ut20p_tx_handle(ctx_);
  }
  ut20p_tx_ctx* ctx() {
    return ctx_;
  }
  struct st_frame* frame() {
    return frame_;
  }

 private:
  ut20p_tx_ctx* ctx_ = nullptr;
  struct st_frame* frame_ = nullptr;
};

/* Puts the got frame filled at random, then checks its wire frame against stock */
void ExpectPutFrameMatchesStock(Session& s) {
  Frame src(s.frame()->fmt, kWidth, kHeight);
  Frame stock(kBe10, kWidth, kHeight);
  struct st_frame* wire = ut20p_tx_wire_frame(s.ctx(), ut20p_tx_frame_idx(s.frame()));
  src.FillRandom(0x13579bd);
  stock.Fill(0x5a);
  ASSERT_EQ(StockConvert(src.get(), stock.get()), 0);
  memcpy(s.frame()->addr[0], src.data(), src.size());
  memset(wire->addr[0], 0xa5, stock.size());

  ASSERT_EQ(ut20p_tx_put_frame(s.ctx(), s.frame()), 0);
  ExpectSameBytes(static_cast<uint8_t*>(wire->addr[0]), stock.data(), stock.size());
}

TEST(St20pTxNtConvertTest, PutFrameUsesTheScratch) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kYuv, 0));
  const size_t size = ut20p_tx_nt_scratch_size(s.ctx());
  ASSERT_EQ(size, kBe10BlockSize);
  uint8_t* scratch = static_cast<uint8_t*>(ut20p_tx_nt_scratch(s.ctx()));
  memset(scratch, 0x77, size);

  ExpectPutFrameMatchesStock(s);
  EXPECT_LT(std::count(scratch, scratch + size, 0x77), (long)size);
}

int ConvertLines(Session& s, Frame& src, uint32_t line, uint32_t nb_lines) {
  struct st_frame block = *src.get();
  for (uint8_t p = 0; p < st_frame_fmt_planes(block.fmt); p++)
    block.addr[p] = static_cast<uint8_t*>(block.addr[p]) + block.linesize[p] * line;
  return st20p_tx_convert_block(s.handle(), s.frame(), &block, line, nb_lines);
}

/* Converts the whole frame or field in a 3-line first block, 8-line blocks and what is
 * left, then compares it, line padding included, with the stock conversion. */
void ExpectBlocksMatchStock(Session& s, Frame& src) {
  struct st_frame* f = s.frame();
  const size_t pad = f->linesize[0] - st_frame_least_linesize(kBe10, f->width, 0);
  Frame stock(kBe10, f->width, f->height, 0, pad, f->interlaced);
  const uint32_t h = st_frame_data_height(f);
  src.FillRandom(0x7654321);
  stock.Fill(0xa5);
  memset(f->addr[0], 0xa5, stock.size());
  ASSERT_EQ(StockConvert(src.get(), stock.get(), pad != 0), 0);

  for (uint32_t line = 0, nb_lines; line < h; line += nb_lines) {
    nb_lines = line ? std::min(8u, h - line) : 3;
    ASSERT_EQ(ConvertLines(s, src, line, nb_lines), 0) << "line " << line;
  }
  ExpectSameBytes(static_cast<uint8_t*>(s.frame()->addr[0]), stock.data(), stock.size());
}

class St20pTxConvertBlockTest
    : public ::testing::TestWithParam<std::tuple<enum st_frame_fmt, uint32_t>> {};

/* 3 + 134 * 8 + 5 = 1080 lines */
TEST_P(St20pTxConvertBlockTest, BlockByBlockMatchesWholeFrame) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, std::get<1>(GetParam())));
  Frame src(std::get<0>(GetParam()), kWidth, kHeight);

  ExpectBlocksMatchStock(s, src);
}

/* lines padded by a cache line stay on cache lines, but the block is not contiguous */
TEST_P(St20pTxConvertBlockTest, PaddedLinesMatchStockWithoutTheScratch) {
  struct st20p_tx_ops ops = SessionOps(kBe10, std::get<1>(GetParam()));
  ops.transport_linesize = st_frame_least_linesize(kBe10, kWidth, 0) + 64;
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(ops));
  Frame src(std::get<0>(GetParam()), kWidth, kHeight);
  ExpectBlocksMatchStock(s, src);
  uint8_t* scratch = static_cast<uint8_t*>(ut20p_tx_nt_scratch(s.ctx()));
  const size_t size = ut20p_tx_nt_scratch_size(s.ctx());
  if (size) memset(scratch, 0x77, size);

  ExpectBlocksMatchStock(s, src);
  EXPECT_EQ(std::count(scratch, scratch + size, 0x77), (long)size);
}

/* A 720 wide 422be10 line is 1800 bytes: a block starts on a cache line only at a
 * multiple of 8 lines, and any other one converts with ordinary stores. */
TEST_P(St20pTxConvertBlockTest, BlocksOffACacheLineMatchStockWithoutTheScratch) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(SessionOps(kBe10, std::get<1>(GetParam()), 720, 480)));
  Frame src(std::get<0>(GetParam()), 720, 480);

  ExpectBlocksMatchStock(s, src);
  uint8_t* scratch = static_cast<uint8_t*>(ut20p_tx_nt_scratch(s.ctx()));
  const size_t size = ut20p_tx_nt_scratch_size(s.ctx());
  if (size) memset(scratch, 0x77, size);
  ASSERT_EQ(ConvertLines(s, src, 2, 8), 0);
  EXPECT_EQ(std::count(scratch, scratch + size, 0x77), (long)size);
  ASSERT_EQ(ConvertLines(s, src, 8, 8), 0);
  if (size) {
    EXPECT_LT(std::count(scratch, scratch + size, 0x77), (long)size);
  }
}

INSTANTIATE_TEST_SUITE_P(
    SourceFormats, St20pTxConvertBlockTest,
    ::testing::Combine(::testing::Values(kYuv, kV210),
                       ::testing::Values(0u, (uint32_t)ST20P_TX_FLAG_DISABLE_NT_CONVERT)),
    [](const ::testing::TestParamInfo<St20pTxConvertBlockTest::ParamType>& info) {
      return std::string(std::get<0>(info.param) == kYuv ? "Yuv422p10le" : "V210") +
             (std::get<1>(info.param) ? "_NtDisabled" : "_Nt");
    });

/* An interlaced frame is one 540-line field: 3 + 67 * 8 + 1 = 540 lines. */
TEST(St20pTxConvertBlockFieldTest, FieldLinesBlockByBlockMatchStock) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(SessionOps(kBe10, 0, kWidth, kHeight, true)));
  Frame src(kYuv, kWidth, kHeight, 0, 0, true);

  ExpectBlocksMatchStock(s, src);
}

TEST(St20pTxConvertBlockFieldTest, RejectsLinesPastTheFieldWithEinval) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(SessionOps(kBe10, 0, kWidth, kHeight, true)));
  Frame src(kYuv, kWidth, kHeight, 0, 0, true);

  EXPECT_EQ(ConvertLines(s, src, kHeight / 2 - 4, 8), -EINVAL);
}

TEST(St20pTxConvertBlockScratchTest, FirstCallAllocatesTheScratch) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  ASSERT_EQ(ut20p_tx_nt_scratch_size(s.ctx()), 0u);
  Frame src(kYuv, kWidth, kHeight);
  src.FillRandom(0x2468ace);

  ASSERT_EQ(ConvertLines(s, src, 0, 8), 0);
  EXPECT_EQ(ut20p_tx_nt_scratch_size(s.ctx()), kBe10BlockSize);
  EXPECT_FALSE(ut20p_tx_nt_scratch_held(s.ctx()));
}

/* the NT path stages a block in the scratch, then gives the scratch back */
TEST(St20pTxConvertBlockScratchTest, UsesTheScratchAndReleasesIt) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  Frame src(kYuv, kWidth, kHeight);
  src.FillRandom(0x2468ace);
  ASSERT_EQ(ConvertLines(s, src, 0, 8), 0);
  const size_t size = ut20p_tx_nt_scratch_size(s.ctx());
  ASSERT_GT(size, 0u);
  uint8_t* scratch = static_cast<uint8_t*>(ut20p_tx_nt_scratch(s.ctx()));
  memset(scratch, 0x77, size);

  ASSERT_EQ(ConvertLines(s, src, 8, 8), 0);
  EXPECT_LT(std::count(scratch, scratch + size, 0x77), (long)size);
  EXPECT_FALSE(ut20p_tx_nt_scratch_held(s.ctx()));
}

/* the harness fails one allocation only, so a retry would get a scratch */
TEST(St20pTxConvertBlockScratchTest, FailedAllocationConvertsWithoutRetrying) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  Frame src(kYuv, kWidth, kHeight);
  ut20p_tx_fail_next_nt_scratch();

  std::string log = ut_session::capture_stderr([&] { ExpectBlocksMatchStock(s, src); });
  EXPECT_EQ(ut20p_tx_nt_scratch_size(s.ctx()), 0u);
  const size_t first = log.find("no NT scratch");
  EXPECT_NE(first, std::string::npos) << log;
  EXPECT_EQ(log.find("no NT scratch", first + 1), std::string::npos) << log;
}

TEST(St20pTxConvertBlockScratchTest, NeverAllocatesWithoutSprTuning) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(SessionOps(kBe10, 0), false));
  Frame src(kYuv, kWidth, kHeight);

  ExpectBlocksMatchStock(s, src);
  EXPECT_EQ(ut20p_tx_nt_scratch_size(s.ctx()), 0u);
}

TEST(St20pTxConvertBlockScratchTest, NeverAllocatesWithTheDisableFlag) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, ST20P_TX_FLAG_DISABLE_NT_CONVERT));
  Frame src(kYuv, kWidth, kHeight);

  ExpectBlocksMatchStock(s, src);
  EXPECT_EQ(ut20p_tx_nt_scratch_size(s.ctx()), 0u);
}

/* only the holder of the scratch claim allocates it */
TEST(St20pTxConvertBlockHeldScratchTest, AllocatesOnlyOnceTheScratchIsFree) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  Frame src(kYuv, kWidth, kHeight);
  ut20p_tx_hold_nt_scratch(s.ctx(), true);

  ExpectBlocksMatchStock(s, src);
  EXPECT_EQ(ut20p_tx_nt_scratch_size(s.ctx()), 0u);
  ut20p_tx_hold_nt_scratch(s.ctx(), false);
  ASSERT_EQ(ConvertLines(s, src, 0, 8), 0);
  EXPECT_EQ(ut20p_tx_nt_scratch_size(s.ctx()), kBe10BlockSize);
}

/* as when another app thread converts: the scratch stays untouched and stays held */
TEST(St20pTxConvertBlockHeldScratchTest, ConvertsWithoutTheScratchAndLeavesItHeld) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  Frame src(kYuv, kWidth, kHeight);
  ASSERT_EQ(ConvertLines(s, src, 0, 8), 0);
  const size_t size = ut20p_tx_nt_scratch_size(s.ctx());
  ASSERT_GT(size, 0u);
  uint8_t* scratch = static_cast<uint8_t*>(ut20p_tx_nt_scratch(s.ctx()));
  memset(scratch, 0x77, size);
  ut20p_tx_hold_nt_scratch(s.ctx(), true);

  ExpectBlocksMatchStock(s, src);
  EXPECT_TRUE(ut20p_tx_nt_scratch_held(s.ctx()));
  EXPECT_EQ(std::count(scratch, scratch + size, 0x77), (long)size);
}

TEST(St20pTxConvertBlockErrorTest, RejectsBadArgumentsWithEinval) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  Frame src(kYuv, kWidth, kHeight);
  Frame narrow(kYuv, kWidth / 2, kHeight);
  struct st_frame* f = s.frame();
  struct st_frame no_plane = *src.get();
  no_plane.addr[1] = nullptr;
  struct st_frame short_lines = *src.get();
  short_lines.linesize[2] -= 2;

  EXPECT_EQ(st20p_tx_convert_block(s.handle(), nullptr, src.get(), 0, 8), -EINVAL);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), f, nullptr, 0, 8), -EINVAL);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), f, src.get(), 0, 0), -EINVAL);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), f, src.get(), kHeight - 4, 8), -EINVAL);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), f, src.get(), UINT32_MAX, 8), -EINVAL);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), f, narrow.get(), 0, 8), -EINVAL);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), f, &no_plane, 0, 8), -EINVAL);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), f, &short_lines, 0, 8), -EINVAL);
}

TEST(St20pTxConvertBlockErrorTest, RejectsAFrameOfAnotherSessionWithEinval) {
  Session s, other;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  ASSERT_NO_FATAL_FAILURE(other.Open(kBe10, 0));
  Frame src(kYuv, kWidth, kHeight);

  EXPECT_EQ(st20p_tx_convert_block(s.handle(), other.frame(), src.get(), 0, 8), -EINVAL);
}

/* only priv of the frame counts: a copy that points elsewhere and claims more lines
 * still writes the session's frame, within its height */
TEST(St20pTxConvertBlockErrorTest, ACopyOfTheFrameWritesOnlyTheSessionFrame) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  Frame src(kYuv, kWidth, kHeight);
  Frame stock(kBe10, kWidth, kHeight);
  Frame decoy(kBe10, kWidth, kHeight * 2);
  src.FillRandom(0x1234567);
  ASSERT_EQ(StockConvert(src.get(), stock.get()), 0);
  decoy.Fill(0x3c);
  struct st_frame copy = *s.frame();
  copy.addr[0] = decoy.data();
  copy.height = kHeight * 2;

  EXPECT_EQ(st20p_tx_convert_block(s.handle(), &copy, src.get(), kHeight, 8), -EINVAL);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), &copy, src.get(), 0, 8), 0);
  EXPECT_EQ(std::count(decoy.data(), decoy.data() + decoy.size(), 0x3c),
            (long)decoy.size());
  ExpectSameBytes(static_cast<uint8_t*>(s.frame()->addr[0]), stock.data(),
                  s.frame()->linesize[0] * 8);
}

/* The app owns the struct st_frame it got: whatever it rewrites there, a block lands at
 * line * linesize of the session's own frame and lines past its height are refused. */
void ExpectRewrittenFrameStaysInTheSessionFrame(
    const std::function<void(struct st_frame*, Frame&)>& rewrite) {
  constexpr uint8_t kFill = 0x3c;
  constexpr size_t kGuard = 4096;
  constexpr uint32_t kFirst = 8, kLast = kHeight - 8, kLines = 8;
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  ASSERT_EQ(ut20p_tx_frame_idx(s.frame()), 0);
  Frame src(kYuv, kWidth, kHeight);
  Frame stock(kBe10, kWidth, kHeight);
  Frame decoy(kBe10, kWidth, kHeight * 2);
  src.FillRandom(0x2468ace);
  ASSERT_EQ(StockConvert(src.get(), stock.get()), 0);
  const size_t ls = s.frame()->linesize[0];
  ASSERT_EQ(ls, stock.get()->linesize[0]);
  uint8_t* wire = static_cast<uint8_t*>(s.frame()->addr[0]);
  memset(wire, kFill, ls * kHeight + kGuard);
  decoy.Fill(kFill);

  rewrite(s.frame(), decoy);

  EXPECT_EQ(ConvertLines(s, src, kHeight - 4, kLines), -EINVAL);
  ASSERT_EQ(ConvertLines(s, src, kFirst, kLines), 0);
  ASSERT_EQ(ConvertLines(s, src, kLast, kLines), 0);

  std::vector<uint8_t> want(ls * kHeight + kGuard, kFill);
  for (uint32_t line : {kFirst, kLast})
    memcpy(want.data() + ls * line, stock.data() + ls * line, ls * kLines);
  ExpectSameBytes(wire, want.data(), want.size());
  EXPECT_EQ(std::count(decoy.data(), decoy.data() + decoy.size(), kFill),
            (long)decoy.size());
}

TEST(St20pTxConvertBlockRewriteTest, LargerHeightKeepsTheSessionRange) {
  ExpectRewrittenFrameStaysInTheSessionFrame(
      [](struct st_frame* f, Frame&) { f->height = kHeight * 2; });
}

TEST(St20pTxConvertBlockRewriteTest, FlippedInterlacedKeepsTheSessionRange) {
  ExpectRewrittenFrameStaysInTheSessionFrame(
      [](struct st_frame* f, Frame&) { f->interlaced = !f->interlaced; });
}

TEST(St20pTxConvertBlockRewriteTest, LargerLinesizeKeepsTheSessionLinesize) {
  ExpectRewrittenFrameStaysInTheSessionFrame(
      [](struct st_frame* f, Frame&) { f->linesize[0] += 64; });
}

TEST(St20pTxConvertBlockRewriteTest, OtherAddressKeepsTheSessionFrame) {
  ExpectRewrittenFrameStaysInTheSessionFrame(
      [](struct st_frame* f, Frame& decoy) { f->addr[0] = decoy.data(); });
}

TEST(St20pTxConvertBlockRewriteTest, OtherWidthAndFormatKeepTheSessionWire) {
  ExpectRewrittenFrameStaysInTheSessionFrame([](struct st_frame* f, Frame&) {
    f->width = kWidth / 2;
    f->fmt = kYuv;
  });
}

TEST(St20pTxConvertBlockErrorTest, RejectsAFrameAlreadyPutWithEio) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  Frame src(kYuv, kWidth, kHeight);
  ASSERT_EQ(ut20p_tx_put_frame(s.ctx(), s.frame()), 0);

  EXPECT_EQ(st20p_tx_convert_block(s.handle(), s.frame(), src.get(), 0, 8), -EIO);
}

TEST(St20pTxConvertBlockErrorTest, RejectsASessionThatConvertsWithEio) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kYuv, 0));
  Frame src(kYuv, kWidth, kHeight);

  EXPECT_EQ(st20p_tx_convert_block(s.handle(), s.frame(), src.get(), 0, 8), -EIO);
}

TEST(St20pTxConvertBlockErrorTest, RejectsAnExtFrameSessionWithEio) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, ST20P_TX_FLAG_EXT_FRAME));
  Frame src(kYuv, kWidth, kHeight);

  EXPECT_EQ(st20p_tx_convert_block(s.handle(), s.frame(), src.get(), 0, 8), -EIO);
}

TEST(St20pTxConvertBlockErrorTest, RejectsAnUnsupportedSourceFormatWithEnotsup) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kBe10, 0));
  Frame y210(ST_FRAME_FMT_Y210, kWidth, kHeight);
  Frame be10(kBe10, kWidth, kHeight);

  EXPECT_EQ(st20p_tx_convert_block(s.handle(), s.frame(), y210.get(), 0, 8), -ENOTSUP);
  EXPECT_EQ(st20p_tx_convert_block(s.handle(), s.frame(), be10.get(), 0, 8), -ENOTSUP);
}

TEST(St20pTxConvertBlockErrorTest, RejectsV210AtAWidthNotAMultipleOf48WithEnotsup) {
  Session s;
  ASSERT_NO_FATAL_FAILURE(s.Open(SessionOps(kBe10, 0, 1280, 720)));
  Frame v210(kV210, 1280, 720);

  EXPECT_EQ(st20p_tx_convert_block(s.handle(), s.frame(), v210.get(), 0, 8), -ENOTSUP);
}

/* A two-framebuffer st20p RX session converting the transport to output_fmt. */
class RxSession {
 public:
  ~RxSession() {
    if (ctx_) ut20p_ctx_destroy(ctx_);
  }
  void Open(enum st_frame_fmt output_fmt, uint32_t flags, bool spr_tuning = true) {
    ASSERT_EQ(ut20p_init(), 0);
    ctx_ = ut20p_ctx_create(2);
    ASSERT_NE(ctx_, nullptr);
    ut20p_ctx_set_spr_tuning(ctx_, spr_tuning);
    ASSERT_EQ(ut20p_ctx_set_converting_frames(ctx_, output_fmt, kWidth, kHeight, flags),
              0);
  }
  ut20p_ctx* ctx() {
    return ctx_;
  }

 private:
  ut20p_ctx* ctx_ = nullptr;
};

int RxScratch(enum st_frame_fmt output_fmt, uint32_t flags, size_t* size,
              bool spr_tuning = true) {
  RxSession s;
  s.Open(output_fmt, flags, spr_tuning);
  if (::testing::Test::HasFatalFailure()) return -EIO;
  *size = ut20p_nt_scratch_size(s.ctx());
  return 0;
}

TEST(St20pRxNtScratchTest, NtConverterGetsAnOutputBlock) {
  size_t size = SIZE_MAX;
  ASSERT_EQ(RxScratch(kYuv, 0, &size), 0);
  EXPECT_EQ(size, kYuvBlockSize);
}

TEST(St20pRxNtScratchTest, DisableFlagGetsNone) {
  size_t size = SIZE_MAX;
  ASSERT_EQ(RxScratch(kYuv, ST20P_RX_FLAG_DISABLE_NT_CONVERT, &size), 0);
  EXPECT_EQ(size, 0u);
}

TEST(St20pRxNtScratchTest, NtConverterWithoutSprTuningGetsNone) {
  size_t size = SIZE_MAX;
  ASSERT_EQ(RxScratch(kYuv, 0, &size, false), 0);
  EXPECT_EQ(size, 0u);
}

TEST(St20pRxNtScratchTest, AutoDetectGetsNone) {
  size_t size = SIZE_MAX;
  ASSERT_EQ(RxScratch(kYuv, ST20P_RX_FLAG_AUTO_DETECT, &size), 0);
  EXPECT_EQ(size, 0u);
}

/* get_frame converts with the real 422be10 to yuv422p10le converter through the scratch
 */
TEST(St20pRxNtConvertTest, GetFrameUsesTheScratch) {
  RxSession s;
  ASSERT_NO_FATAL_FAILURE(s.Open(kYuv, 0));
  const size_t size = ut20p_nt_scratch_size(s.ctx());
  ASSERT_EQ(size, kYuvBlockSize);
  uint8_t* scratch = static_cast<uint8_t*>(ut20p_nt_scratch(s.ctx()));
  memset(scratch, 0x77, size);
  Frame src(kBe10, kWidth, kHeight);
  Frame stock(kYuv, kWidth, kHeight);
  src.FillRandom(0x13579bd);
  stock.Fill(0x5a);
  ASSERT_EQ(StockConvert(src.get(), stock.get()), 0);
  memcpy(ut20p_wire_frame(s.ctx(), 0)->addr[0], src.data(), src.size());
  ut20p_set_frame_ready(s.ctx(), 0);

  struct st_frame* frame = ut20p_get_frame(s.ctx());
  ASSERT_NE(frame, nullptr);
  ExpectSameBytes(static_cast<uint8_t*>(frame->addr[0]), stock.data(), stock.size());
  EXPECT_LT(std::count(scratch, scratch + size, 0x77), (long)size);
  EXPECT_EQ(ut20p_put_frame(s.ctx(), frame), 0);
}

}  // namespace
