/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * phc_read.h with a fake PTP device: each method gives the PHC at one TSC, and the tool
 * takes the best method that the NIC has.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <time.h>

static int fake_ioctl(int fd, unsigned long req, void* arg);
static int fake_gettime(clockid_t clk, struct timespec* ts);
#define ioctl fake_ioctl
#define clock_gettime fake_gettime
#include "../phc_read.h"
#undef ioctl
#undef clock_gettime

/* the PHC is CLOCK_MONOTONIC_RAW plus this, so the error of a read is known */
#define PHC_AHEAD_NS 5000000000ULL
#define READ_NS 400
#define FD 5

static bool has_precise, has_extended;
static uint64_t precise_error_ns;
static int precise_fails; /* the next calls that fail */
static int fails;

static uint64_t now_ns(clockid_t clk) {
  struct timespec ts;
  clock_gettime(clk, &ts);
  return ts_to_ns(&ts);
}

/* a clock ID below 0 is the PHC of a file descriptor */
static int fake_gettime(clockid_t clk, struct timespec* ts) {
  if (clk >= 0) return clock_gettime(clk, ts);
  int ret = clock_gettime(CLOCK_MONOTONIC_RAW, ts);
  ts->tv_sec += (time_t)(PHC_AHEAD_NS / 1000000000ULL);
  return ret;
}

static struct ptp_clock_time to_ptp(uint64_t ns) {
  struct ptp_clock_time t = {.sec = (int64_t)(ns / 1000000000ULL),
                             .nsec = (uint32_t)(ns % 1000000000ULL)};
  return t;
}

static int fake_ioctl(int fd, unsigned long req, void* arg) {
  (void)fd;
  if (req == PTP_SYS_OFFSET_PRECISE && precise_fails) {
    precise_fails--;
    errno = EBUSY;
    return -1;
  }
  if (req == PTP_SYS_OFFSET_PRECISE && has_precise) {
    struct ptp_sys_offset_precise* o = arg;
    uint64_t raw = now_ns(CLOCK_MONOTONIC_RAW);
    o->sys_monoraw = to_ptp(raw);
    o->device = to_ptp(raw + PHC_AHEAD_NS + precise_error_ns);
    return 0;
  }
  if (req == PTP_SYS_OFFSET_EXTENDED && has_extended) {
    struct ptp_sys_offset_extended* o = arg;
    uint64_t real_to_raw = now_ns(CLOCK_REALTIME) - now_ns(CLOCK_MONOTONIC_RAW);
    for (unsigned int i = 0; i < o->n_samples; i++) {
      uint64_t pre = now_ns(CLOCK_REALTIME);
      /* read 3 is the narrowest, and only its PHC value is right */
      uint64_t width = i == 3 ? READ_NS : 10 * READ_NS;
      uint64_t bad = i == 3 ? 0 : 50000;
      o->ts[i][0] = to_ptp(pre);
      o->ts[i][1] = to_ptp(pre + width / 2 - real_to_raw + PHC_AHEAD_NS + bad);
      o->ts[i][2] = to_ptp(pre + width);
    }
    return 0;
  }
  errno = EOPNOTSUPP;
  return -1;
}

static void expect(bool ok, const char* what) {
  printf("%s: %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) fails++;
}

/* the PHC of the sample minus the true PHC at its TSC; the best of 20 for a busy host */
static double error_ns(enum phc_method m, double ns_per_tsc) {
  double best = 1e18;
  for (int i = 0; i < 20; i++) {
    struct tsc_clock raw, s;
    if (!clock_tsc_sample(CLOCK_MONOTONIC_RAW, &raw)) return 1e18;
    if (!phc_sample_by(FD, m, ns_per_tsc, &s)) continue;
    double e = (double)(int64_t)(s.ns - PHC_AHEAD_NS - raw.ns) -
               (double)(int64_t)(s.tsc - raw.tsc) * ns_per_tsc;
    if (fabs(e) < fabs(best)) best = e;
  }
  return best;
}

int main(void) {
  struct tsc_clock a, b;
  uint64_t tsc;

  if (!clock_tsc_sample(CLOCK_MONOTONIC_RAW, &a)) return 1;
  usleep(100000);
  if (!clock_tsc_sample(CLOCK_MONOTONIC_RAW, &b)) return 1;
  double ns_per_tsc = (double)(b.ns - a.ns) / (double)(b.tsc - a.tsc);

  const struct tsc_clock t0 = {.tsc = 1000, .ns = 5000}, t1 = {.tsc = 3000, .ns = 6000};
  expect(sys_ns_to_tsc(&t0, &t1, 0.5, 5400, &tsc) && tsc == 1800,
         "a system time between two reads gives its TSC");
  const struct tsc_clock step = {.tsc = 3000, .ns = 9000};
  expect(!sys_ns_to_tsc(&t0, &step, 0.5, 5400, &tsc),
         "a step of the system clock fails the read");

  has_precise = has_extended = true;
  double e = error_ns(PHC_METHOD_PRECISE, ns_per_tsc);
  printf("PRECISE error %.0f ns\n", e);
  expect(fabs(e) < 1000, "PTP_SYS_OFFSET_PRECISE gives the PHC at its TSC");
  e = error_ns(PHC_METHOD_EXTENDED, ns_per_tsc);
  printf("EXTENDED error %.0f ns\n", e);
  expect(fabs(e) < 1000, "PTP_SYS_OFFSET_EXTENDED takes the narrowest read");
  has_precise = has_extended = false;
  expect(error_ns(PHC_METHOD_PRECISE, ns_per_tsc) > 1e17 &&
             error_ns(PHC_METHOD_EXTENDED, ns_per_tsc) > 1e17,
         "a call that the NIC does not have fails");

  expect(phc_method_of(FD, ns_per_tsc) == PHC_METHOD_GETTIME,
         "clock_gettime() is the last choice");
  has_extended = true;
  expect(phc_method_of(FD, ns_per_tsc) == PHC_METHOD_EXTENDED,
         "PTP_SYS_OFFSET_EXTENDED is the second choice");
  has_precise = true;
  expect(phc_method_of(FD, ns_per_tsc) == PHC_METHOD_PRECISE,
         "PTP_SYS_OFFSET_PRECISE is the first choice");
  precise_fails = 2;
  expect(phc_method_of(FD, ns_per_tsc) == PHC_METHOD_PRECISE,
         "two failed calls at the start do not drop PTP_SYS_OFFSET_PRECISE");
  precise_error_ns = 930000000;
  expect(phc_method_of(FD, ns_per_tsc) == PHC_METHOD_EXTENDED,
         "a PTP_SYS_OFFSET_PRECISE that is 0.93 s off is not used");
  return fails ? 1 : 0;
}
