/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The AVX-512 path of st20_yuv422p12le_to_rfc4175_422be12_simd() against its scalar
 * path. On random 16-bit samples, the bits above 12 included, it must write exactly the
 * bytes the scalar path writes, for runs short of, at and past its 32-pixel batch and for
 * every pixel count left after the last batch. Skips on a CPU without AVX-512 or with a
 * libmtl that has no such kernel.
 *
 * Run:   ./build_unit/tests/unit/UnitTest --gtest_filter='St20ConvertSimd*'
 */

#include <dlfcn.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "st_convert_api.h"

namespace {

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
  std::vector<uint8_t> scalar(px * 3, 0x5a), simd(px * 3, 0xa5);

  ASSERT_EQ(st20_yuv422p12le_to_rfc4175_422be12_simd(
                y, b, r, reinterpret_cast<st20_rfc4175_422_12_pg2_be*>(scalar.data()), w,
                h, MTL_SIMD_LEVEL_NONE),
            0);
  ASSERT_EQ(st20_yuv422p12le_to_rfc4175_422be12_simd(
                y, b, r, reinterpret_cast<st20_rfc4175_422_12_pg2_be*>(simd.data()), w, h,
                MTL_SIMD_LEVEL_AVX512),
            0);
  EXPECT_EQ(memcmp(simd.data(), scalar.data(), scalar.size()), 0);
}

}  // namespace

TEST(St20ConvertSimd, Yuv422p12leToBe12Avx512MatchesScalar) {
  if (mtl_get_simd_level() < MTL_SIMD_LEVEL_AVX512 ||
      !dlsym(RTLD_DEFAULT, "st20_yuv422p12le_to_rfc4175_422be12_avx512"))
    GTEST_SKIP() << "no AVX-512 converter on this CPU or in this libmtl";
  /* 16 pgroups a batch, so 1 to 48 pgroups leave every count from 0 to 15 */
  for (uint32_t pg = 1; pg <= 48; pg++) ExpectAvx512MatchesScalar(pg * 2, 1);
  ExpectAvx512MatchesScalar(1920, 17);
}
