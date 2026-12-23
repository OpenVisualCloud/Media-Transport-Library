/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * GPU work on ST 2110-20 YCbCr-4:2:2 10-bit frames, straight from the wire format: a
 * pixel group of 5 bytes holds Cb, Y0, Cr and Y1, 10 bits each, most significant first.
 * reference.c has the same work for the CPU: change them together.
 *
 * One work-item makes 8 pixels in a line, from 4 pixel groups (20 bytes). All loads are
 * 32-bit words: with one load for each byte, the loads take most of the time.
 */

#pragma OPENCL EXTENSION cl_khr_fp16 : enable

struct px8 {
  float8 y, cb, cr;
};

/* 5 big-endian words, 16 samples */
struct words {
  uint d[5];
};

inline uint bswap(uint v) {
  return as_uint(as_uchar4(v).s3210);
}

inline struct words load_words(global const uint* p) {
  uint4 q = vload4(0, p);
  struct words w = {{bswap(q.x), bswap(q.y), bswap(q.z), bswap(q.w), bswap(p[4])}};
  return w;
}

/* sample n of the 16, 10 bits */
inline uint sample(const struct words* w, uint n) {
  uint bit = n * 10, i = bit / 32, off = bit % 32;
  if (off <= 22) return (w->d[i] >> (22 - off)) & 1023;
  return ((w->d[i] << (off - 22)) | (w->d[i + 1] >> (54 - off))) & 1023;
}

inline uint8 luma8(const struct words* w) {
  return (uint8)(sample(w, 1), sample(w, 3), sample(w, 5), sample(w, 7), sample(w, 9),
                 sample(w, 11), sample(w, 13), sample(w, 15));
}

inline struct px8 load8(global const uchar* in, uint width, uint x, uint y) {
  struct words w = load_words((global const uint*)in + (y * (width / 8) + x) * 5);
  struct px8 p;
  uint4 cb = (uint4)(sample(&w, 0), sample(&w, 4), sample(&w, 8), sample(&w, 12));
  uint4 cr = (uint4)(sample(&w, 2), sample(&w, 6), sample(&w, 10), sample(&w, 14));
  p.y = convert_float8(luma8(&w));
  p.cb = convert_float8(cb.xxyyzzww);
  p.cr = convert_float8(cr.xxyyzzww);
  return p;
}

inline uint pack_rgb10(float3 c) {
  uint3 v = convert_uint3_sat_rte(clamp(c, 0.0f, 1.0f) * 1023.0f);
  return v.x | (v.y << 10) | (v.z << 20) | (3u << 30);
}

inline float3 yuv709(float y, float cb, float cr) {
  y = (y - 64.0f) / 876.0f;
  cb = (cb - 512.0f) / 896.0f;
  cr = (cr - 512.0f) / 896.0f;
  return (float3)(y + 1.5748f * cr, y - 0.1873f * cb - 0.4681f * cr, y + 1.8556f * cb);
}

inline float3 yuv2020(float y, float cb, float cr) {
  y = (y - 64.0f) / 876.0f;
  cb = (cb - 512.0f) / 896.0f;
  cr = (cr - 512.0f) / 896.0f;
  return (float3)(y + 1.4746f * cr, y - 0.16455f * cb - 0.57135f * cr, y + 1.8814f * cb);
}

/* SMPTE ST 2084 EOTF, 1.0 is 10000 cd/m2 */
inline float3 pq_to_linear(float3 e) {
  float3 p = native_powr(max(e, 1e-6f), 1.0f / 78.84375f);
  return native_powr(max(p - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * p),
                     1.0f / 0.1593017578125f);
}

/* HDR to SDR: PQ BT.2020 to linear, a max-RGB Reinhard curve, BT.709 */
inline uint hdr_pixel(float y, float cb, float cr) {
  float3 l = pq_to_linear(clamp(yuv2020(y, cb, cr), 0.0f, 1.0f)) * (10000.0f / 203.0f);
  float m = max(l.x, max(l.y, l.z));
  l *= (1.0f + m / 49.0f) / (1.0f + m);
  float3 c = (float3)(dot(l, (float3)(1.6605f, -0.5876f, -0.0728f)),
                      dot(l, (float3)(-0.1246f, 1.1329f, -0.0083f)),
                      dot(l, (float3)(-0.0182f, -0.1006f, 1.1187f)));
  return pack_rgb10(native_powr(clamp(c, 1e-6f, 1.0f), 1.0f / 2.4f));
}

#define EACH8(f, p)                                                 \
  (uint8)(f(p.y.s0, p.cb.s0, p.cr.s0), f(p.y.s1, p.cb.s1, p.cr.s1), \
          f(p.y.s2, p.cb.s2, p.cr.s2), f(p.y.s3, p.cb.s3, p.cr.s3), \
          f(p.y.s4, p.cb.s4, p.cr.s4), f(p.y.s5, p.cb.s5, p.cr.s5), \
          f(p.y.s6, p.cb.s6, p.cr.s6), f(p.y.s7, p.cb.s7, p.cr.s7))
#define PACK709(y, cb, cr) pack_rgb10(yuv709(y, cb, cr))

/* ingest: BT.709 YCbCr to R10G10B10A2 */
kernel void csc(global const uchar* in, global uint* out, uint width, uint col, uint row,
                uint stride) {
  uint x = get_global_id(0), y = get_global_id(1);
  struct px8 p = load8(in, width, x, y);
  vstore8(EACH8(PACK709, p), y * (width / 8) + x, out);
}

kernel void hdr2sdr(global const uchar* in, global uint* out, uint width, uint col,
                    uint row, uint stride) {
  uint x = get_global_id(0), y = get_global_id(1);
  struct px8 p = load8(in, width, x, y);
  vstore8(EACH8(hdr_pixel, p), y * (width / 8) + x, out);
}

/* the luma of 8 pixels, 1.0 is code 1024, with that of the pixel to the left and to the
 * right of each; the edge of the picture repeats the luma of the edge pixel group */
struct luma3 {
  half8 left, mid, right;
};

inline struct luma3 load_luma(global const uchar* in, uint width, int x, int y) {
  global const uint* p = (global const uint*)in + (y * (width / 8) + x) * 5;
  struct words w = load_words(p);
  uint8 v = luma8(&w);
  uint l = x ? bswap(p[-1]) & 1023 : v.s1;
  uint r = x < (int)(width / 8) - 1 ? (bswap(p[5]) >> 12) & 1023 : v.s6;
  struct luma3 o;
  o.mid = convert_half8(convert_float8(v) * (1.0f / 1024.0f));
  o.left = (half8)(convert_half((float)l * (1.0f / 1024.0f)), o.mid.s0123, o.mid.s456);
  o.right = (half8)(o.mid.s1234, o.mid.s567, convert_half((float)r * (1.0f / 1024.0f)));
  return o;
}

/* adds a neighbor with a weight that gets small at an edge of the picture content; sums
 * the differences, because a half has 11 bits */
inline void tap(half8 v, half8 mid, half8* sum, half8* weight) {
  half8 d = v - mid, k = native_recip(1.0h + d * d * 4096.0h);
  *sum += d * k;
  *weight += k;
}

/* noise reduction for an HDR camera, then HDR to SDR: a 3 x 3 filter on the luma that
 * keeps the edges */
kernel void denoise(global const uchar* in, global uint* out, uint width, uint col,
                    uint row, uint stride) {
  int x = get_global_id(0), y = get_global_id(1), h = get_global_size(1);
  struct px8 p = load8(in, width, x, y);
  half8 sum = 0.0h, weight = 1.0h;
  struct luma3 c = load_luma(in, width, x, y), n = load_luma(in, width, x, max(y - 1, 0)),
               s = load_luma(in, width, x, min(y + 1, h - 1));
  half8 mid = c.mid;

  tap(c.left, mid, &sum, &weight);
  tap(c.right, mid, &sum, &weight);
  tap(n.left, mid, &sum, &weight);
  tap(n.mid, mid, &sum, &weight);
  tap(n.right, mid, &sum, &weight);
  tap(s.left, mid, &sum, &weight);
  tap(s.mid, mid, &sum, &weight);
  tap(s.right, mid, &sum, &weight);
  p.y += convert_float8(sum * native_recip(weight)) * 1024.0f;
  vstore8(EACH8(hdr_pixel, p), y * (width / 8) + x, out);
}

/* multiviewer: 4 x 4 pixels of the source to one pixel of the tile at (col, row) of a
 * canvas with stride pixels in a line; one work-item makes two pixels of the tile */
kernel void tile(global const uchar* in, global uint* out, uint width, uint col, uint row,
                 uint stride) {
  uint x = get_global_id(0), y = get_global_id(1);
  float2 sy = 0, sb = 0, sr = 0;
  for (uint j = 0; j < 4; j++) {
    struct px8 p = load8(in, width, x, y * 4 + j);
    sy += p.y.s04 + p.y.s15 + p.y.s26 + p.y.s37;
    sb += p.cb.s04 + p.cb.s26;
    sr += p.cr.s04 + p.cr.s26;
  }
  sy *= 1.0f / 16.0f;
  sb *= 1.0f / 8.0f;
  sr *= 1.0f / 8.0f;
  uint2 v = (uint2)(PACK709(sy.x, sb.x, sr.x), PACK709(sy.y, sb.y, sr.y));
  vstore2(v, 0, out + (row + y) * stride + col + x * 2);
}
