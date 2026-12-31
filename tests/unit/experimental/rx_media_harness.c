/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#define st_rx_media_take ut_rx_media_take
#define st_rx_media_dropped ut_rx_media_dropped
#define st_rx_media_forget ut_st_rx_media_forget
#define st_rx_media_given ut_rx_media_given
#define st_rx_media_step ut_rx_media_step

#include "st2110/pipeline/st_media_status.h"

/* the start is not 0, and no whole number of frames */
#define UT_MEDIA_START (UINT64_C(1798502437123456789))

static uint64_t g_now;
static struct st_rx_media g_media;

static uint64_t ut_media_monotonic(void) {
  return g_now + 1;
}

static uint64_t ut_media_tai(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)impl;
  (void)port;
  return UT_MEDIA_START + g_now;
}

#define mt_get_monotonic_time ut_media_monotonic
#define mt_get_ptp_time ut_media_tai
#include "st2110/pipeline/st_media_status.c"
#undef mt_get_ptp_time
#undef mt_get_monotonic_time

#include "rx_media_harness.h"

void ut_media_start(uint32_t clock, uint32_t mul, uint32_t den, uint32_t samples) {
  memset(&g_media, 0, sizeof(g_media));
  g_now = 0;
  g_media.clock = clock;
  g_media.mul = mul;
  g_media.den = den;
  g_media.samples = samples;
}

struct ut_media_result ut_media_take(struct ut_media_frame f) {
  struct st_rx_media_news news = {.rtp = f.rtp, .known = f.known, .no_room = f.no_room};
  struct st_rx_media_frame out = {0};

  g_now = f.at;
  news.known += atomic_load(&g_media.no_buffer);
  st_rx_media_take(NULL, &g_media, &news, &out);
  return (struct ut_media_result){out.missing, out.new_start};
}

void ut_media_drop(struct ut_media_result* f) {
  struct st_rx_media_frame frame = {.missing = f->missing, .new_start = f->new_start};
  st_rx_media_dropped(&g_media, &frame);
}

void ut_media_give(struct ut_media_result* f) {
  struct st_rx_media_frame frame = {.missing = f->missing, .new_start = f->new_start};
  st_rx_media_given(&g_media, &frame);
  f->missing = frame.missing;
  f->new_start = frame.new_start;
}

int ut_media_packet(int leg, uint32_t seq, int bits, uint32_t rtp, uint32_t samples) {
  return st_rx_media_packet(&g_media, leg, seq, bits, rtp, false, samples);
}

void ut_media_now(uint64_t ns) {
  g_now = ns;
}

int ut_media_last_packet(int leg, uint32_t seq, int bits, uint32_t rtp) {
  return st_rx_media_packet(&g_media, leg, seq, bits, rtp, true, 0);
}

void ut_media_same_pkts(void) {
  g_media.same_pkts = true;
}

uint64_t ut_media_unseen_pkts(void) {
  return atomic_load(&g_media.unseen_pkts);
}

uint64_t ut_media_unseen(void) {
  return atomic_load(&g_media.unseen);
}

uint64_t ut_media_no_buffer(void) {
  return atomic_load(&g_media.no_buffer);
}

uint32_t ut_media_restarts(void) {
  return atomic_load(&g_media.restarts);
}
