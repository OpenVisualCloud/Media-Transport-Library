/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _MTL_PHC_READ_H_
#define _MTL_PHC_READ_H_

#include <errno.h>
#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/ptp_clock.h>
#include <linux/sockios.h>
#include <math.h>
#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PHC_READS 16
#define PHC_METHOD_TRIES 5
/* a step of the system clock during a read moves it by more than this */
#define PHC_SYS_STEP_NS 1000.0
/* a better method that is this far from the basic one is not usable */
#define PHC_METHOD_DIFF_NS 100000.0

enum phc_method {
  PHC_METHOD_PRECISE,  /* PTP_SYS_OFFSET_PRECISE: one PTM capture of both clocks */
  PHC_METHOD_EXTENDED, /* PTP_SYS_OFFSET_EXTENDED: system time around the register read */
  PHC_METHOD_GETTIME,  /* the TSC around clock_gettime() */
};

struct phc {
  int fd;
  char dev[32];
  enum phc_method method;
};

/* one instant, as the TSC and a clock */
struct tsc_clock {
  uint64_t tsc;
  uint64_t ns;
  uint64_t width_tsc; /* the time that the read took */
};

static inline const char* phc_method_name(enum phc_method m) {
  static const char* const names[] = {"PTP_SYS_OFFSET_PRECISE", "PTP_SYS_OFFSET_EXTENDED",
                                      "clock_gettime"};
  return names[m];
}

static inline uint64_t rdtsc_lfence(void) {
  uint32_t lo, hi;
  __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi)::"memory");
  return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t ts_to_ns(const struct timespec* ts) {
  return (uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec;
}

static inline uint64_t ptp_ts_to_ns(const struct ptp_clock_time* t) {
  return (uint64_t)t->sec * 1000000000ULL + t->nsec;
}

/* the closest pair of TSC and clock in PHC_READS reads; the TSC at the middle of it */
static inline bool clock_tsc_sample(clockid_t clk, struct tsc_clock* out) {
  struct timespec ts;
  *out = (struct tsc_clock){.width_tsc = UINT64_MAX};
  for (int i = 0; i < PHC_READS; i++) {
    uint64_t t0 = rdtsc_lfence();
    if (clock_gettime(clk, &ts) != 0) return false;
    uint64_t t1 = rdtsc_lfence();
    if (t1 - t0 >= out->width_tsc) continue;
    out->width_tsc = t1 - t0;
    out->tsc = t0 + out->width_tsc / 2;
    out->ns = ts_to_ns(&ts);
  }
  return true;
}

/* The TSC at sys_ns, from a read of that system clock before and one after it. False when
 * the clock stepped between the two. */
static inline bool sys_ns_to_tsc(const struct tsc_clock* before,
                                 const struct tsc_clock* after, double ns_per_tsc,
                                 uint64_t sys_ns, uint64_t* tsc) {
  double sys = (double)(int64_t)(after->ns - before->ns);
  double raw = (double)(int64_t)(after->tsc - before->tsc) * ns_per_tsc;
  if (fabs(sys - raw) > PHC_SYS_STEP_NS) return false;
  *tsc = before->tsc +
         (uint64_t)llround((double)(int64_t)(sys_ns - before->ns) / ns_per_tsc);
  return true;
}

static inline bool phc_read_precise(int fd, double ns_per_tsc, struct tsc_clock* out) {
  struct ptp_sys_offset_precise off;
  struct tsc_clock before, after;

  memset(&off, 0, sizeof(off));
  if (!clock_tsc_sample(CLOCK_MONOTONIC_RAW, &before)) return false;
  if (ioctl(fd, PTP_SYS_OFFSET_PRECISE, &off) != 0) return false;
  if (!clock_tsc_sample(CLOCK_MONOTONIC_RAW, &after)) return false;
  out->ns = ptp_ts_to_ns(&off.device);
  out->width_tsc = 0;
  return sys_ns_to_tsc(&before, &after, ns_per_tsc, ptp_ts_to_ns(&off.sys_monoraw),
                       &out->tsc);
}

static inline bool phc_read_extended(int fd, double ns_per_tsc, struct tsc_clock* out) {
  struct ptp_sys_offset_extended off;
  struct tsc_clock before, after;

  memset(&off, 0, sizeof(off));
  off.n_samples = PHC_READS;
  if (!clock_tsc_sample(CLOCK_REALTIME, &before)) return false;
  if (ioctl(fd, PTP_SYS_OFFSET_EXTENDED, &off) != 0) return false;
  if (!clock_tsc_sample(CLOCK_REALTIME, &after)) return false;
  uint64_t best = UINT64_MAX, sys_ns = 0;
  for (int i = 0; i < PHC_READS; i++) {
    uint64_t pre = ptp_ts_to_ns(&off.ts[i][0]);
    uint64_t width = ptp_ts_to_ns(&off.ts[i][2]) - pre;
    if (width >= best) continue;
    best = width;
    sys_ns = pre + width / 2;
    out->ns = ptp_ts_to_ns(&off.ts[i][1]);
  }
  out->width_tsc = (uint64_t)((double)best / ns_per_tsc);
  return sys_ns_to_tsc(&before, &after, ns_per_tsc, sys_ns, &out->tsc);
}

static inline bool phc_sample_by(int fd, enum phc_method method, double ns_per_tsc,
                                 struct tsc_clock* out) {
  switch (method) {
    case PHC_METHOD_PRECISE:
      return phc_read_precise(fd, ns_per_tsc, out);
    case PHC_METHOD_EXTENDED:
      return phc_read_extended(fd, ns_per_tsc, out);
    default:
      return clock_tsc_sample((~fd * 8) | 3, out); /* FD_TO_CLOCKID of the kernel */
  }
}

static inline bool phc_sample(const struct phc* p, double ns_per_tsc,
                              struct tsc_clock* out) {
  return phc_sample_by(p->fd, p->method, ns_per_tsc, out);
}

/* One read of the method that agrees with clock_gettime(): some NIC states give a PRECISE
 * time that is far off. */
static inline bool phc_method_works(int fd, enum phc_method m, double ns_per_tsc) {
  struct tsc_clock ref, s;
  if (!phc_sample_by(fd, PHC_METHOD_GETTIME, ns_per_tsc, &ref)) return false;
  if (!phc_sample_by(fd, m, ns_per_tsc, &s)) return false;
  double diff =
      (double)(int64_t)(s.ns - ref.ns) - (double)(int64_t)(s.tsc - ref.tsc) * ns_per_tsc;
  if (fabs(diff) < PHC_METHOD_DIFF_NS) return true;
  fprintf(stderr, "%s is %.0f ns off\n", phc_method_name(m), diff);
  return false;
}

/* The tool keeps the method for its life, so one failed read does not drop it. */
static inline enum phc_method phc_method_of(int fd, double ns_per_tsc) {
  for (int m = PHC_METHOD_PRECISE; m < PHC_METHOD_GETTIME; m++) {
    for (int i = 0; i < PHC_METHOD_TRIES; i++) {
      if (phc_method_works(fd, (enum phc_method)m, ns_per_tsc)) return (enum phc_method)m;
      usleep(10000);
    }
    fprintf(stderr, "%s is not used: %d tries failed\n",
            phc_method_name((enum phc_method)m), PHC_METHOD_TRIES);
  }
  return PHC_METHOD_GETTIME;
}

static inline int phc_index_of(const char* ifname) {
  int sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock < 0) return -1;
  struct ifreq ifr;
  struct ethtool_ts_info info;
  memset(&ifr, 0, sizeof(ifr));
  memset(&info, 0, sizeof(info));
  snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
  info.cmd = ETHTOOL_GET_TS_INFO;
  ifr.ifr_data = (void*)&info;
  int ret = ioctl(sock, SIOCETHTOOL, &ifr);
  close(sock);
  return ret < 0 ? -1 : info.phc_index;
}

/* the PHC of ifname, with the best read method that it has; false with a message */
static inline bool phc_open(struct phc* p, const char* ifname, double ns_per_tsc) {
  int idx = phc_index_of(ifname);
  if (idx < 0) {
    fprintf(stderr, "%s has no PHC\n", ifname);
    return false;
  }
  snprintf(p->dev, sizeof(p->dev), "/dev/ptp%d", idx);
  p->fd = open(p->dev, O_RDONLY | O_CLOEXEC);
  if (p->fd < 0) {
    fprintf(stderr, "Cannot open %s: %s\n", p->dev, strerror(errno));
    return false;
  }
  p->method = phc_method_of(p->fd, ns_per_tsc);
  return true;
}

#endif
