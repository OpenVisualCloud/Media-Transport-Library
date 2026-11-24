/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The AVX-512 path of st20_yuv422p12le_to_rfc4175_422be12_simd() against its scalar
 * path. On random 16-bit samples, the bits above 12 included, it must convert, write
 * exactly the bytes the scalar path writes and none past them, for runs short of, at and
 * past its 16-pgroup batch and for every pgroup count left after the last batch. The
 * dispatcher must run it at the levels from AVX512 up, never below them, and never on a
 * CPU without AVX-512, which only such a CPU checks and where the comparison skips. Both
 * cases skip with a libmtl that has no such kernel.
 *
 * Run:   ./build_unit/tests/unit/UnitTest --gtest_filter='St20ConvertSimd*'
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "pipeline/st20_convert_simd_harness.h"
#include "st_convert_api.h"

namespace {

/* A 64-byte store past the last pgroup would land in it. */
constexpr std::ptrdiff_t kGuard = 64;

bool CpuHasAvx512() {
  return mtl_get_simd_level() >= MTL_SIMD_LEVEL_AVX512;
}

void ExpectAvx512MatchesScalar(uint32_t w, uint32_t h) {
  SCOPED_TRACE(::testing::Message() << w << "x" << h);
  const size_t px = (size_t)w * h;
  /* y of px samples, then b and r of px / 2 each */
  std::vector<uint16_t> planar(px * 2);
  uint32_t x = 0x2468ace;
  for (uint16_t& s : planar) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s = x;
  }
  uint16_t* y = planar.data();
  uint16_t* b = y + px;
  uint16_t* r = b + px / 2;
  /* 6 bytes a pgroup of 2 pixels */
  const size_t size = px * 3;
  std::vector<uint8_t> scalar(size, 0x5a), simd(size + kGuard, 0xa5);
  const int converted = ut_p12le_to_be12_avx512_converted();

  ASSERT_EQ(st20_yuv422p12le_to_rfc4175_422be12_simd(
                y, b, r, reinterpret_cast<st20_rfc4175_422_12_pg2_be*>(scalar.data()), w,
                h, MTL_SIMD_LEVEL_NONE),
            0);
  ASSERT_EQ(st20_yuv422p12le_to_rfc4175_422be12_simd(
                y, b, r, reinterpret_cast<st20_rfc4175_422_12_pg2_be*>(simd.data()), w, h,
                MTL_SIMD_LEVEL_AVX512),
            0);
  ASSERT_EQ(ut_p12le_to_be12_avx512_converted(), converted + 1)
      << "the AVX-512 kernel did not convert once, or libmtl bypassed the override";
  const size_t same =
      std::mismatch(scalar.begin(), scalar.end(), simd.begin()).first - scalar.begin();
  EXPECT_EQ(same, size) << "bytes before the first wrong one";
  EXPECT_EQ(std::count(simd.begin() + size, simd.end(), 0xa5), kGuard)
      << "bytes past the last pgroup left as they were";
}

}  // namespace

TEST(St20ConvertSimd, Yuv422p12leToBe12Avx512MatchesScalar) {
  if (!CpuHasAvx512() || !ut_p12le_to_be12_avx512_in_libmtl())
    GTEST_SKIP() << "no AVX-512 converter on this CPU or in this libmtl";
  /* 16 pgroups a batch, so 0 to 48 pgroups leave every count from 0 to 15 */
  for (uint32_t pg = 0; pg <= 48; pg++) ExpectAvx512MatchesScalar(pg * 2, 1);
  ExpectAvx512MatchesScalar(1920, 17);
}

TEST(St20ConvertSimd, Yuv422p12leToBe12Avx512NeedsLevelAndCpu) {
  if (!ut_p12le_to_be12_avx512_in_libmtl())
    GTEST_SKIP() << "no AVX-512 converter in this libmtl";
  const uint32_t w = 32, h = 1;
  const size_t px = (size_t)w * h;
  std::vector<uint16_t> planar(px * 2);
  /* 6 bytes a pgroup, and room for a store past them, which MatchesScalar reports */
  std::vector<uint8_t> be12(px * 3 + kGuard);
  uint16_t* y = planar.data();
  auto* pg = reinterpret_cast<st20_rfc4175_422_12_pg2_be*>(be12.data());
  /* MTL_SIMD_LEVEL_MAX is what st20_yuv422p12le_to_rfc4175_422be12() and st20p pass */
  const struct {
    enum mtl_simd_level level;
    bool avx512;
  } cases[] = {{MTL_SIMD_LEVEL_NONE, false},
               {MTL_SIMD_LEVEL_AVX2, false},
               {MTL_SIMD_LEVEL_AVX512, true},
               {MTL_SIMD_LEVEL_AVX512_VBMI2, true},
               {MTL_SIMD_LEVEL_MAX, true}};
  for (const auto& c : cases) {
    SCOPED_TRACE(::testing::Message() << "level " << c.level);
    const int converted = ut_p12le_to_be12_avx512_converted();
    ASSERT_EQ(st20_yuv422p12le_to_rfc4175_422be12_simd(y, y + px, y + px * 3 / 2, pg, w,
                                                       h, c.level),
              0);
    EXPECT_EQ(ut_p12le_to_be12_avx512_converted() - converted,
              c.avx512 && CpuHasAvx512() ? 1 : 0);
  }
}
