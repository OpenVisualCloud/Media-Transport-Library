/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_APP_SAMPLE_UTIL_H_
#define _ST_APP_SAMPLE_UTIL_H_

#include <errno.h>
#include <inttypes.h>
#include <mtl/st_convert_api.h>
#include <mtl/st_pipeline_api.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../src/app_platform.h"

/* log define */
#ifdef DEBUG
#define dbg(...)         \
  do {                   \
    printf(__VA_ARGS__); \
  } while (0)
#else
#define dbg(...) \
  do {           \
  } while (0)
#endif
#define info(...)        \
  do {                   \
    printf(__VA_ARGS__); \
  } while (0)
#define warn(...)        \
  do {                   \
    printf(__VA_ARGS__); \
  } while (0)
#define err(...)         \
  do {                   \
    printf(__VA_ARGS__); \
  } while (0)

#ifndef NS_PER_S
#define NS_PER_S (1000000000)
#endif

struct st_sample_context {
  mtl_handle st;
  struct mtl_init_params param;
  bool exit;

  /* perf */
  int perf_frames;
  int perf_fb_cnt;
};

int tx_sample_parse_args(struct st_sample_context* ctx, int argc, char** argv);

int dma_sample_parse_args(struct st_sample_context* ctx, int argc, char** argv);

void fill_rfc4175_422_10_pg2_data(struct st20_rfc4175_422_10_pg2_be* data, int w, int h);

void fill_rfc4175_422_12_pg2_data(struct st20_rfc4175_422_12_pg2_be* data, int w, int h);

/* Monotonic time (in nanoseconds) since some unspecified starting point. */
static inline uint64_t sample_get_monotonic_time() {
  struct timespec ts;

  clock_gettime(ST_CLOCK_MONOTONIC_ID, &ts);
  return ((uint64_t)ts.tv_sec * NS_PER_S) + ts.tv_nsec;
}

#endif
