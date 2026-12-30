/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/**
 * @file mtl_time.h
 *
 * EXPERIMENTAL, as mtl_session.h: frame numbers, sample numbers and times.
 *
 * All times are in ns since the epoch, 1970-01-01 00:00:00 TAI, on the clock that
 * mtl_ptp_read_time() reads. Frames and samples are counted from the same moment. If the
 * video is interlaced, a frame here is a field, and its first fields have even numbers.
 *
 * Always calculate a time from the number of the frame. If you add a rounded frame time
 * again and again, the error grows. The results are exact for each time until the year
 * 2500, and fps must be a value of enum st_fps.
 */

#ifndef _MTL_TIME_H_
#define _MTL_TIME_H_

#include "../st_api.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define ST_NS_PER_S (UINT64_C(1000000000))

/** The exact frame rate: num / den frames per second. */
static inline void st_fps_rational(enum st_fps fps, uint32_t* num, uint32_t* den) {
  /* in the order of enum st_fps */
  static const uint16_t rate[ST_FPS_MAX] = {60,  50, 30, 25, 120, 120,
                                            100, 60, 30, 24, 24};
  bool ntsc = fps == ST_FPS_P59_94 || fps == ST_FPS_P29_97 || fps == ST_FPS_P119_88 ||
              fps == ST_FPS_P23_98;
  *num = rate[fps] * (ntsc ? 1000u : 1u);
  *den = ntsc ? 1001u : 1u;
}

/** The media time of frame `index`, rounded down to ns. */
static inline uint64_t st_frame_media_time(enum st_fps fps, uint64_t index) {
  uint32_t num, den;
  st_fps_rational(fps, &num, &den);
  /* in two parts, as index * den * 10^9 does not fit into 64 bits */
  return index / num * den * ST_NS_PER_S + index % num * den * ST_NS_PER_S / num;
}

/** The first frame whose media time is not before `time`. */
static inline uint64_t st_frame_index_at(enum st_fps fps, uint64_t time) {
  uint32_t num, den;
  st_fps_rational(fps, &num, &den);
  uint64_t period = den * ST_NS_PER_S; /* of num frames */
  uint64_t index = time / period * num + time % period * num / period;
  return st_frame_media_time(fps, index) < time ? index + 1 : index;
}

/**
 * For times that jitter, as those of a camera: the frame that belongs to `time`, if
 * `expected` should come next. It is `expected`, unless `time` is more than 5/8 of a
 * frame time away from it. Then it is the nearest one. This is right as long as the times
 * jitter by less than a quarter of a frame time. Call it once for each picture, and give
 * the video and its captions the same result.
 */
static inline uint64_t st_frame_index_follow(enum st_fps fps, uint64_t expected,
                                             uint64_t time) {
  uint64_t start = st_frame_media_time(fps, expected);
  uint64_t length = st_frame_media_time(fps, expected + 1) - start;
  uint64_t away = time > start ? time - start : start - time;
  if (away <= length * 5 / 8) return expected;
  uint64_t after = st_frame_index_at(fps, time);
  if (!after) return 0;
  uint64_t late = time - st_frame_media_time(fps, after - 1);
  return late < st_frame_media_time(fps, after) - time ? after - 1 : after;
}

/** The media time of audio sample `index`, rounded down to ns. */
static inline uint64_t st_sample_media_time(uint32_t sample_rate, uint64_t index) {
  return index / sample_rate * ST_NS_PER_S +
         index % sample_rate * ST_NS_PER_S / sample_rate;
}

/** The first audio sample whose media time is not before `time`. */
static inline uint64_t st_sample_index_at(uint32_t sample_rate, uint64_t time) {
  uint64_t index =
      time / ST_NS_PER_S * sample_rate + time % ST_NS_PER_S * sample_rate / ST_NS_PER_S;
  return st_sample_media_time(sample_rate, index) < time ? index + 1 : index;
}

/**
 * A moment not before `time`, at most 500.5 ms later, at which a frame and a sample of 48
 * or 96 kHz begin together: the common start of all streams of one programme. If fps
 * counts fields, 50 per second or more, a first field begins there. 44.1 kHz does not fit
 * this grid.
 */
static inline uint64_t st_common_start(enum st_fps fps, uint64_t time) {
  uint32_t num, den;
  st_fps_rational(fps, &num, &den);
  uint64_t step = den == 1001 ? 500500000 : (num % 25 == 0 ? 200000000 : 500000000);
  return (time + step - 1) / step * step;
}

#if defined(__cplusplus)
}
#endif

#endif
