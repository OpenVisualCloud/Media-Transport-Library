/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The work of kernels.cl for the CPU, exact and slow: it checks the GPU.
 */

#include "reference.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>

#define REF_THREADS 16
#define REF_TOLERANCE 4

struct ref_job {
  enum work work;
  const uint8_t* in;
  uint32_t* out;
  int width, height; /* of the frame */
  int first, step;   /* the lines of this thread */
};

void ref_frame(uint8_t* frame, int width, int height, int id) {
  static const uint16_t bar[8][3] = {{940, 512, 512}, {877, 64, 553},  {755, 614, 64},
                                     {691, 166, 105}, {314, 858, 919}, {250, 410, 960},
                                     {127, 960, 471}, {64, 512, 512}};
  uint8_t* p = frame;

  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x += 2, p += 5) {
      const uint16_t* c = bar[(x * 8 / width + id) % 8];
      uint32_t t = (x * 7 + y * 13 + id * 29) & 31;
      uint32_t y0 = c[0] + t, y1 = c[0] + (t ^ 21), cb = c[1], cr = c[2];
      p[0] = cb >> 2;
      p[1] = cb << 6 | y0 >> 4;
      p[2] = y0 << 4 | cr >> 6;
      p[3] = cr << 2 | y1 >> 8;
      p[4] = y1;
    }
  }
  frame[0] = id;
}

static const uint8_t* pixel_group(const struct ref_job* j, int x, int y) {
  return j->in + ((size_t)y * (j->width / 2) + x / 2) * 5;
}

static float luma(const struct ref_job* j, int x, int y) {
  const uint8_t* p = pixel_group(j, x, y);
  return x & 1 ? (p[3] & 3) << 8 | p[4] : (p[1] & 63) << 4 | p[2] >> 4;
}

static void chroma(const struct ref_job* j, int x, int y, float* cb, float* cr) {
  const uint8_t* p = pixel_group(j, x, y);
  *cb = p[0] << 2 | p[1] >> 6;
  *cr = (p[2] & 15) << 6 | p[3] >> 2;
}

static float clamp01(float v) {
  return v < 0 ? 0 : v > 1 ? 1 : v;
}

static uint32_t pack(const float* c) {
  uint32_t v = 3u << 30;
  for (int i = 0; i < 3; i++) v |= (uint32_t)lrintf(clamp01(c[i]) * 1023) << (10 * i);
  return v;
}

static uint32_t sdr_pixel(float y, float cb, float cr) {
  y = (y - 64) / 876, cb = (cb - 512) / 896, cr = (cr - 512) / 896;
  float c[3] = {y + 1.5748f * cr, y - 0.1873f * cb - 0.4681f * cr, y + 1.8556f * cb};
  return pack(c);
}

static uint32_t hdr_pixel(float y, float cb, float cr) {
  static const float m709[3][3] = {{1.6605f, -0.5876f, -0.0728f},
                                   {-0.1246f, 1.1329f, -0.0083f},
                                   {-0.0182f, -0.1006f, 1.1187f}};
  y = (y - 64) / 876, cb = (cb - 512) / 896, cr = (cr - 512) / 896;
  float l[3] = {y + 1.4746f * cr, y - 0.16455f * cb - 0.57135f * cr, y + 1.8814f * cb};
  float c[3], max = 0;

  for (int i = 0; i < 3; i++) {
    float p = powf(fmaxf(clamp01(l[i]), 1e-6f), 1 / 78.84375f);
    l[i] = powf(fmaxf(p - 0.8359375f, 0) / (18.8515625f - 18.6875f * p),
                1 / 0.1593017578125f) *
           (10000.0f / 203);
    max = fmaxf(max, l[i]);
  }
  float s = (1 + max / 49) / (1 + max);
  for (int i = 0; i < 3; i++) {
    c[i] = s * (m709[i][0] * l[0] + m709[i][1] * l[1] + m709[i][2] * l[2]);
    c[i] = powf(fmaxf(clamp01(c[i]), 1e-6f), 1 / 2.4f);
  }
  return pack(c);
}

static float denoised_luma(const struct ref_job* j, int x, int y) {
  float mid = luma(j, x, y), sum = 0, weight = 1;

  for (int dy = -1; dy <= 1; dy++) {
    for (int dx = -1; dx <= 1; dx++) {
      if (!dx && !dy) continue;
      int nx = x + dx, ny = y + dy;
      /* the kernel repeats the edge pixel group, not the edge pixel */
      if (nx < 0) nx = 1;
      if (nx >= j->width) nx = j->width - 2;
      ny = ny < 0 ? 0 : ny >= j->height ? j->height - 1 : ny;
      float d = luma(j, nx, ny) - mid, k = 1 / (1 + d * d / 256);
      sum += d * k;
      weight += k;
    }
  }
  return mid + sum / weight;
}

static uint32_t tile_pixel(const struct ref_job* j, int x, int y) {
  float sy = 0, sb = 0, sr = 0;

  for (int dy = 0; dy < 4; dy++) {
    for (int dx = 0; dx < 4; dx++) {
      float cb, cr;
      sy += luma(j, x * 4 + dx, y * 4 + dy);
      chroma(j, x * 4 + dx, y * 4 + dy, &cb, &cr);
      sb += cb;
      sr += cr;
    }
  }
  return sdr_pixel(sy / 16, sb / 16, sr / 16);
}

static void* ref_thread(void* arg) {
  const struct ref_job* j = arg;
  int div = j->work == WORK_TILE ? 4 : 1, w = j->width / div, h = j->height / div;

  for (int y = j->first; y < h; y += j->step) {
    for (int x = 0; x < w; x++) {
      uint32_t* out = j->out + (size_t)y * w + x;
      float cb, cr;
      if (j->work == WORK_TILE) {
        *out = tile_pixel(j, x, y);
        continue;
      }
      chroma(j, x, y, &cb, &cr);
      if (j->work == WORK_CSC)
        *out = sdr_pixel(luma(j, x, y), cb, cr);
      else if (j->work == WORK_HDR2SDR)
        *out = hdr_pixel(luma(j, x, y), cb, cr);
      else
        *out = hdr_pixel(denoised_luma(j, x, y), cb, cr);
    }
  }
  return NULL;
}

uint32_t* ref_result(enum work work, const uint8_t* frame, int width, int height) {
  struct ref_job jobs[REF_THREADS];
  pthread_t threads[REF_THREADS];
  int up = 0;
  uint32_t* out = malloc((size_t)width * height * sizeof(*out));

  if (!out) return NULL;
  for (; up < REF_THREADS; up++) {
    jobs[up] = (struct ref_job){.work = work,
                                .in = frame,
                                .out = out,
                                .width = width,
                                .height = height,
                                .first = up,
                                .step = REF_THREADS};
    if (pthread_create(&threads[up], NULL, ref_thread, &jobs[up])) break;
  }
  for (int i = 0; i < up; i++) pthread_join(threads[i], NULL);
  if (up == REF_THREADS) return out;
  free(out);
  return NULL;
}

uint64_t ref_compare(const uint32_t* out, size_t stride, const uint32_t* ref, int width,
                     int height) {
  uint64_t off = 0;

  for (int y = 0; y < height; y++, out += stride, ref += width) {
    uint32_t line = 0;
    for (int x = 0; x < width; x++) {
      for (int c = 0; c < 30; c += 10) {
        int d = (int)(out[x] >> c & 1023) - (int)(ref[x] >> c & 1023);
        line += d > REF_TOLERANCE || d < -REF_TOLERANCE;
      }
    }
    off += line;
  }
  return off;
}
