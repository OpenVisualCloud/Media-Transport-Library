/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#define _GNU_SOURCE /* RTLD_NEXT, before any system header */
#include "pipeline/st20_convert_simd_harness.h"

#include <dlfcn.h>
#include <stdlib.h>

#include "st2110/st_avx512.h"

#define UT_P12LE_TO_BE12_AVX512 "st20_yuv422p12le_to_rfc4175_422be12_avx512"

static int ut_converted;

/* Preempts libmtl's: calls it and counts the calls that return 0. An ELF interposition,
 * not a #define rename: it runs only while libmtl calls it through its PLT, so not with
 * LTO, -Bsymbolic or hidden visibility. */
int st20_yuv422p12le_to_rfc4175_422be12_avx512(uint16_t* y, uint16_t* b, uint16_t* r,
                                               struct st20_rfc4175_422_12_pg2_be* pg,
                                               uint32_t w, uint32_t h) {
  int (*real)(uint16_t*, uint16_t*, uint16_t*, struct st20_rfc4175_422_12_pg2_be*,
              uint32_t, uint32_t) = dlsym(RTLD_NEXT, UT_P12LE_TO_BE12_AVX512);
  if (!real) abort();
  int ret = real(y, b, r, pg, w, h);
  if (ret == 0) ut_converted++;
  return ret;
}

/* RTLD_DEFAULT would find the override above. */
bool ut_p12le_to_be12_avx512_in_libmtl(void) {
  return dlsym(RTLD_NEXT, UT_P12LE_TO_BE12_AVX512) != NULL;
}

int ut_p12le_to_be12_avx512_converted(void) {
  return ut_converted;
}
