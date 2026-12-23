/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The tracker on a synthetic PHC at TAI magnitude: 20 ms steps for 10 minutes, a TSC
 * of 2.5 GHz, a 10 ppm rate error at start and 50 ns of read noise.
 */

#include "../phc_tracker.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#define TSC_HZ 2500000000ULL
#define STEP_NS 20000000ULL
#define STEPS 30000
#define NOISE_NS 50

static uint32_t lcg = 1;

static int64_t noise_ns(void) {
  lcg = lcg * 1103515245u + 12345u;
  return (int64_t)((lcg >> 16) % (2 * NOISE_NS + 1)) - NOISE_NS;
}

static int track(uint64_t phc0, double* mean_out, double* max_out) {
  struct phc_tracker t = {.ns_per_tsc = 1e9 / (double)TSC_HZ * (1.0 + 10e-6)};
  uint64_t tsc = 1000000;
  uint64_t phc = phc0;
  double sum = 0, max = 0;
  int n = 0;
  double err;

  phc_tracker_reset(&t, tsc, phc);
  for (int i = 1; i <= STEPS; i++) {
    tsc += STEP_NS * TSC_HZ / 1000000000ULL;
    phc += STEP_NS;
    phc_tracker_update(&t, tsc, (uint64_t)((int64_t)phc + noise_ns()), &err);
    if (i < STEPS / 2) continue;
    double e = fabs((double)(int64_t)(phc_tracker_ns(&t) - phc));
    sum += e;
    if (e > max) max = e;
    n++;
  }
  *mean_out = sum / n;
  *max_out = max;
  return t.converged ? 0 : -1;
}

int main(void) {
  const uint64_t phc_starts[] = {1000000000ULL, 1800000000000000000ULL};
  int fail = 0;

  for (size_t i = 0; i < sizeof(phc_starts) / sizeof(phc_starts[0]); i++) {
    double mean, max;
    if (track(phc_starts[i], &mean, &max) < 0) {
      printf("FAIL phc %" PRIu64 ": no convergence\n", phc_starts[i]);
      fail = 1;
      continue;
    }
    bool ok = mean < 30.0 && max < 100.0;
    printf("%s phc %" PRIu64 ": |ptp_ns - phc| mean %.1f ns max %.1f ns\n",
           ok ? "PASS" : "FAIL", phc_starts[i], mean, max);
    if (!ok) fail = 1;
  }
  return fail ? EXIT_FAILURE : EXIT_SUCCESS;
}
