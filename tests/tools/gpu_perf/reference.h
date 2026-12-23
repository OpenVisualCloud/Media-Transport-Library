/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The frames of the sender, and the exact result of each kernel for them.
 */

#ifndef _GPU_PERF_REFERENCE_H_
#define _GPU_PERF_REFERENCE_H_

#include <stddef.h>
#include <stdint.h>

enum work { WORK_NONE, WORK_CSC, WORK_HDR2SDR, WORK_DENOISE, WORK_TILE, WORK_MAX };

/* frame id: color bars with a texture that is different at each pixel group; the first
 * byte holds id */
void ref_frame(uint8_t* frame, int width, int height, int id);

/* The result of work for a frame, width x height pixels or a quarter of each for
 * WORK_TILE. Returns NULL if there is no memory. */
uint32_t* ref_result(enum work work, const uint8_t* frame, int width, int height);

/* the color samples of out that are more than 4 codes away from ref */
uint64_t ref_compare(const uint32_t* out, size_t stride, const uint32_t* ref, int width,
                     int height);

#endif
