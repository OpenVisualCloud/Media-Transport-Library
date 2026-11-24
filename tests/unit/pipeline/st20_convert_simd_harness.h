/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the AVX-512 yuv422p12le-to-rfc4175_422be12 converter: whether libmtl
 * has it, and how many conversions it completed.
 */

#ifndef TESTS_UNIT_PIPELINE_ST20_CONVERT_SIMD_HARNESS_H
#define TESTS_UNIT_PIPELINE_ST20_CONVERT_SIMD_HARNESS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Whether libmtl has st20_yuv422p12le_to_rfc4175_422be12_avx512(). */
bool ut_p12le_to_be12_avx512_in_libmtl(void);

/* The calls of it that returned 0 since the process started. */
int ut_p12le_to_be12_avx512_converted(void);

#ifdef __cplusplus
}
#endif

#endif /* TESTS_UNIT_PIPELINE_ST20_CONVERT_SIMD_HARNESS_H */
