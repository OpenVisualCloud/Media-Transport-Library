/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _MTL_PHC_TRACKER_H_
#define _MTL_PHC_TRACKER_H_

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define PHC_TRACKER_STEP_NS 100000.0

/* alpha-beta tracker of the PHC over the invariant TSC; a double has a step of 256 ns at
 * TAI, so the PHC is base_ns and only the small off_ns is a double */
struct phc_tracker {
  uint64_t tsc;
  uint64_t base_ns;
  double off_ns;
  double ns_per_tsc;
  int good_cnt;
  bool converged;
};

static inline void phc_tracker_reset(struct phc_tracker* t, uint64_t tsc, uint64_t phc) {
  t->tsc = tsc;
  t->base_ns = phc;
  t->off_ns = 0;
  t->good_cnt = 0;
  t->converged = false;
}

static inline uint64_t phc_tracker_ns(const struct phc_tracker* t) {
  return t->base_ns + (uint64_t)llround(t->off_ns);
}

/* false when the PHC stepped and the tracker took it as it is */
static inline bool phc_tracker_update(struct phc_tracker* t, uint64_t tsc, uint64_t phc,
                                      double* err_out) {
  double dt_tsc = (double)(int64_t)(tsc - t->tsc);
  double pred = t->off_ns + dt_tsc * t->ns_per_tsc;
  double err_ns = (double)(int64_t)(phc - t->base_ns) - pred;

  *err_out = err_ns;
  if (fabs(err_ns) > PHC_TRACKER_STEP_NS || dt_tsc <= 0) {
    phc_tracker_reset(t, tsc, phc);
    return false;
  }
  double alpha = t->converged ? 0.12 : 0.35;
  double beta = t->converged ? 0.0005 : 0.005;
  t->tsc = tsc;
  t->off_ns = pred + alpha * err_ns;
  int64_t whole_ns = (int64_t)t->off_ns;
  t->base_ns += (uint64_t)whole_ns;
  t->off_ns -= (double)whole_ns;
  double freq_adj = (beta * err_ns) / dt_tsc;
  double max_adj = t->ns_per_tsc * 2e-4; /* 200 ppm */
  if (freq_adj > max_adj) freq_adj = max_adj;
  if (freq_adj < -max_adj) freq_adj = -max_adj;
  t->ns_per_tsc += freq_adj;
  if (fabs(err_ns) < 1000.0) {
    if (++t->good_cnt >= 25) t->converged = true;
  } else {
    t->good_cnt = 0;
  }
  return true;
}

#endif
