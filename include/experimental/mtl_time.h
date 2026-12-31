/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/**
 * @file mtl_time.h
 *
 * EXPERIMENTAL, as mtl_session.h: from numbers of frames and samples to times, and back.
 *
 * All times are ns since 1970, of the clock that mtl_ptp_read_time() reads. Frames,
 * fields and audio samples are counted from the same moment, so a number and a rate make
 * a time. Interlaced video counts fields, and its first fields have even numbers.
 *
 * Always calculate a time from the number. If you add a rounded frame time again and
 * again, the error grows. A rate with a 0 in it gives 0.
 */

#ifndef _MTL_TIME_H_
#define _MTL_TIME_H_

#include <stdbool.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define MTL_NS_PER_S (UINT64_C(1000000000))
/** ms in ns, for timeouts and delay_ns */
#define MTL_MS(ms) (UINT64_C(1000000) * (ms))

/** num / den per second: 50/1, 60000/1001, or 48000/1 samples */
struct mtl_rate {
  uint32_t num;
  uint32_t den;
};

static inline struct mtl_rate mtl_rate_of(uint32_t num, uint32_t den) {
  struct mtl_rate rate;
  rate.num = num;
  rate.den = den;
  return rate;
}

/** The frame rate of ST 2110 that you mean with 59.94, 29.97 or 23.976. 0/0: none is
 * within 0.05 %, and mtl_session_create() refuses it. */
static inline struct mtl_rate mtl_rate_nearest(double fps) {
  static const uint8_t whole[] = {24, 25, 30, 50, 60, 100, 120};
  for (unsigned int i = 0; i < sizeof(whole); i++) {
    double exact = whole[i];
    if (fps > exact * 0.9995 && fps < exact * 1.0005) return mtl_rate_of(whole[i], 1);
    exact = exact * 1000 / 1001;
    if (whole[i] % 5 != 0 || whole[i] % 30 == 0)
      if (fps > exact * 0.9995 && fps < exact * 1.0005)
        return mtl_rate_of(whole[i] * 1000u, 1001);
  }
  return mtl_rate_of(0, 0);
}

/** The media time of the frame, field or sample `index`, rounded down to ns. */
static inline uint64_t mtl_media_time(struct mtl_rate rate, uint64_t index) {
  if (!rate.num || !rate.den) return 0;
  /* in two parts, as index * den * 10^9 does not fit into 64 bits */
  uint64_t period = rate.den * MTL_NS_PER_S; /* of num frames */
  return index / rate.num * period + index % rate.num * period / rate.num;
}

/** The first one whose media time is not before `time`. */
static inline uint64_t mtl_index_at(struct mtl_rate rate, uint64_t time) {
  if (!rate.num || !rate.den) return 0;
  uint64_t period = rate.den * MTL_NS_PER_S;
  uint64_t index = time / period * rate.num + time % period * rate.num / period;
  return mtl_media_time(rate, index) < time ? index + 1 : index;
}

/**
 * A moment not before `time`, at most 500.5 ms later, at which a frame and a sample of 48
 * or 96 kHz begin together: the common start of the picture, the sound and the captions.
 * If fps counts fields, 50 per second or more, a first field begins there.
 */
static inline uint64_t mtl_common_start(struct mtl_rate fps, uint64_t time) {
  uint64_t step = fps.den == 1001 ? 500500000 : fps.num % 25 ? 500000000 : 200000000;
  return (time + step - 1) / step * step;
}

#if defined(__cplusplus)
}
#endif

#endif
