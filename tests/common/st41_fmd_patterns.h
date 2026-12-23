/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Bit-level test patterns of SMPTE ST 2110-41:2024 fast metadata, and the helper that
 * builds their RTP payloads, for the unit tests and the fuzz seeds. C99 and C++, with no
 * MTL header. The helpers write each word with shifts, so the bytes do not change with
 * the byte order of the host.
 */

#ifndef _ST41_FMD_PATTERNS_H_
#define _ST41_FMD_PATTERNS_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ST41_FMD_DIT_MAX 0x3FFFFFu
/* 1460 UDP bytes, ST 2110-10:2022 §6.3 (p9), less the UDP, RTP and item headers */
#define ST41_FMD_CONTENT_MAX 1436u
#define ST41_FMD_PAYLOAD_MAX (ST41_FMD_CONTENT_MAX + 4u)
#define ST41_FMD_PATTERN_MAX_ITEMS 10
/* The first experimental DIT, ST 2110-41:2024 §8.6 (p9) */
#define ST41_FMD_TEST_DIT 0x3FF000u
/* DIT 0x100, K 0, Length 1 */
#define ST41_FMD_FILL_HEADER_WORD 0x00040001u

/** The content bytes of an item, see st41_fmd_build(). */
enum st41_fmd_fill {
  ST41_FMD_FILL_COUNT,  /**< 1 to 255 in turn, so that no content byte reads as padding */
  ST41_FMD_FILL_ZERO,   /**< 0x00 */
  ST41_FMD_FILL_ONES,   /**< 0xFF */
  ST41_FMD_FILL_HEADER, /**< each word is ST41_FMD_FILL_HEADER_WORD */
};

/** What a TX and an RX do with a pattern. */
enum st41_fmd_expect {
  /** A TX sends it and an RX delivers each item. */
  ST41_FMD_EXPECT_DELIVERED,
  /** A TX session refuses the reserved DIT at create, ST 2110-41:2024 §8.5 (p9). An RX
   * delivers each item. */
  ST41_FMD_EXPECT_RESERVED_DIT,
  /** The DIT does not fit 22 bits: a TX session refuses it at create, and no header
   * can hold it. */
  ST41_FMD_EXPECT_DIT_TOO_WIDE,
  /** RX bad input: an RX delivers the whole items before the fault and counts a parse
   * error. */
  ST41_FMD_EXPECT_PARSE_ERROR,
};

struct st41_fmd_item_spec {
  uint32_t dit;
  uint8_t k;
  /** Data Item Length as sent, also when it does not agree with content_bytes */
  uint16_t length;
  /** Content bytes after the header. The builder adds zero padding to a word. */
  uint16_t content_bytes;
  enum st41_fmd_fill fill;
};

/** One test pattern: the data items of one RTP payload. */
struct st41_fmd_pattern {
  const char* id;
  const char* desc;
  enum st41_fmd_expect expect;
  /** The first header word as sent. All zero when no header can hold the fields. */
  uint8_t hdr[4];
  uint8_t item_num;
  struct st41_fmd_item_spec items[ST41_FMD_PATTERN_MAX_ITEMS];
  /** Zero bytes after the last item */
  uint8_t trailing_bytes;
};

/* clang-format off */
#define ST41_FMD_ONE(id, desc, expect, h0, h1, h2, h3, dit, k, length, bytes, fill)    \
  {id, desc, expect, {h0, h1, h2, h3}, 1, {{dit, k, length, bytes, fill}}, 0}
#define ST41_FMD_TRAILING(id, desc, n)                                                  \
  {id, desc, ST41_FMD_EXPECT_PARSE_ERROR, {0xFF, 0xC0, 0x00, 0x01}, 1,                  \
   {{ST41_FMD_TEST_DIT, 0, 1, 4, ST41_FMD_FILL_COUNT}}, n}
/* clang-format on */

/** The pattern table; *num gets its size. */
static inline const struct st41_fmd_pattern* st41_fmd_patterns(size_t* num) {
  static const struct st41_fmd_pattern table[] = {
      ST41_FMD_ONE("B1", "DIT 0x3FFFFF, K 0, Length 1: each DIT bit is 1",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xFF, 0xFC, 0x01, 0x3FFFFF, 0, 1, 4,
                   ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B2", "DIT 0, K 1, Length 1: each DIT bit is 0",
                   ST41_FMD_EXPECT_DELIVERED, 0x00, 0x00, 0x02, 0x01, 0, 1, 1, 4,
                   ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B3a", "DIT 0x2AAAAA, K 0, Length 0x155: alternate bits",
                   ST41_FMD_EXPECT_DELIVERED, 0xAA, 0xAA, 0xA9, 0x55, 0x2AAAAA, 0, 0x155,
                   0x155 * 4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B3b", "DIT 0x155555, K 1, Length 0x0AA: the other alternate bits",
                   ST41_FMD_EXPECT_DELIVERED, 0x55, 0x55, 0x56, 0xAA, 0x155555, 1, 0x0AA,
                   0x0AA * 4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B4a", "Length 255: bit 8 of the Length is 0",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x00, 0xFF, ST41_FMD_TEST_DIT,
                   0, 255, 255 * 4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B4b", "Length 256: bit 8 of the Length, next to the K-bit, is 1",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x01, 0x00, ST41_FMD_TEST_DIT,
                   0, 256, 256 * 4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B4c", "Length 257", ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x01, 0x01,
                   ST41_FMD_TEST_DIT, 0, 257, 257 * 4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B4d", "Length 359: the largest item in the Standard UDP Size Limit",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x01, 0x67, ST41_FMD_TEST_DIT,
                   0, 359, 359 * 4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B5a", "Length 360, the payload cut at the Standard UDP Size Limit",
                   ST41_FMD_EXPECT_PARSE_ERROR, 0xFF, 0xC0, 0x01, 0x68, ST41_FMD_TEST_DIT,
                   0, 360, ST41_FMD_CONTENT_MAX, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B5b", "Length 511, the payload cut at the Standard UDP Size Limit",
                   ST41_FMD_EXPECT_PARSE_ERROR, 0xFF, 0xC0, 0x01, 0xFF, ST41_FMD_TEST_DIT,
                   0, 511, ST41_FMD_CONTENT_MAX, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B6", "Length 0, which ST 2110-41:2024 §5.4 (p7) forbids",
                   ST41_FMD_EXPECT_PARSE_ERROR, 0xFF, 0xC0, 0x00, 0x00, ST41_FMD_TEST_DIT,
                   0, 0, 0, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7a", "DIT 0x0FFFFF: the last SMPTE DIT", ST41_FMD_EXPECT_DELIVERED,
                   0x3F, 0xFF, 0xFC, 0x01, 0x0FFFFF, 0, 1, 4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7b", "DIT 0x100000: the first user organization DIT",
                   ST41_FMD_EXPECT_DELIVERED, 0x40, 0x00, 0x00, 0x01, 0x100000, 0, 1, 4,
                   ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7c", "DIT 0x1FFFFF: the last user organization DIT",
                   ST41_FMD_EXPECT_DELIVERED, 0x7F, 0xFF, 0xFC, 0x01, 0x1FFFFF, 0, 1, 4,
                   ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7d", "DIT 0x200000: the first private DIT",
                   ST41_FMD_EXPECT_DELIVERED, 0x80, 0x00, 0x00, 0x01, 0x200000, 0, 1, 4,
                   ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7e", "DIT 0x2FFFFF: the last private DIT", ST41_FMD_EXPECT_DELIVERED,
                   0xBF, 0xFF, 0xFC, 0x01, 0x2FFFFF, 0, 1, 4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7f", "DIT 0x300000: the first reserved DIT",
                   ST41_FMD_EXPECT_RESERVED_DIT, 0xC0, 0x00, 0x00, 0x01, 0x300000, 0, 1,
                   4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7g", "DIT 0x3FEFFF: the last reserved DIT",
                   ST41_FMD_EXPECT_RESERVED_DIT, 0xFF, 0xBF, 0xFC, 0x01, 0x3FEFFF, 0, 1,
                   4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7h", "DIT 0x3FF000: the first experimental DIT",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x00, 0x01, 0x3FF000, 0, 1, 4,
                   ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7i", "DIT 0x400000: the first DIT of more than 22 bits",
                   ST41_FMD_EXPECT_DIT_TOO_WIDE, 0x00, 0x00, 0x00, 0x00, 0x400000, 0, 1,
                   4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B7j", "DIT 0xFFFFFFFF: each of the 32 bits is 1",
                   ST41_FMD_EXPECT_DIT_TOO_WIDE, 0x00, 0x00, 0x00, 0x00, 0xFFFFFFFF, 0, 1,
                   4, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B8a", "Content words that read as a valid header",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x00, 0x02, ST41_FMD_TEST_DIT,
                   0, 2, 8, ST41_FMD_FILL_HEADER),
      ST41_FMD_ONE("B8b", "Content of all 0x00", ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0,
                   0x00, 0x02, ST41_FMD_TEST_DIT, 0, 2, 8, ST41_FMD_FILL_ZERO),
      ST41_FMD_ONE("B8c", "Content of all 0xFF", ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0,
                   0x00, 0x02, ST41_FMD_TEST_DIT, 0, 2, 8, ST41_FMD_FILL_ONES),
      ST41_FMD_ONE("B9a", "5 content bytes: 3 bytes of zero padding",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x00, 0x02, ST41_FMD_TEST_DIT,
                   0, 2, 5, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B9b", "6 content bytes: 2 bytes of zero padding",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x00, 0x02, ST41_FMD_TEST_DIT,
                   0, 2, 6, ST41_FMD_FILL_COUNT),
      ST41_FMD_ONE("B9c", "7 content bytes: 1 byte of zero padding",
                   ST41_FMD_EXPECT_DELIVERED, 0xFF, 0xC0, 0x00, 0x02, ST41_FMD_TEST_DIT,
                   0, 2, 7, ST41_FMD_FILL_COUNT),
      {"B10a",
       "2 items, the second with K 1",
       ST41_FMD_EXPECT_DELIVERED,
       {0xFF, 0xC0, 0x00, 0x01},
       2,
       {{ST41_FMD_TEST_DIT, 0, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 1, 1, 2, 8, ST41_FMD_FILL_COUNT}},
       0},
      {"B10b",
       "3 items: a SMPTE, a user organization and a private DIT, with padding",
       ST41_FMD_EXPECT_DELIVERED,
       {0x00, 0x00, 0x04, 0x01},
       3,
       {{0x000001, 0, 1, 1, ST41_FMD_FILL_COUNT},
        {0x100001, 1, 1, 4, ST41_FMD_FILL_COUNT},
        {0x200001, 0, 3, 10, ST41_FMD_FILL_COUNT}},
       0},
      {"B10c",
       "10 items, K 0 and K 1 in turn",
       ST41_FMD_EXPECT_DELIVERED,
       {0xFF, 0xC0, 0x00, 0x01},
       10,
       {{ST41_FMD_TEST_DIT + 0, 0, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 1, 1, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 2, 0, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 3, 1, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 4, 0, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 5, 1, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 6, 0, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 7, 1, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 8, 0, 1, 4, ST41_FMD_FILL_COUNT},
        {ST41_FMD_TEST_DIT + 9, 1, 1, 4, ST41_FMD_FILL_COUNT}},
       0},
      ST41_FMD_TRAILING("B10d", "1 item, then 1 zero byte", 1),
      ST41_FMD_TRAILING("B10e", "1 item, then 2 zero bytes", 2),
      ST41_FMD_TRAILING("B10f", "1 item, then 3 zero bytes", 3),
  };
  *num = sizeof(table) / sizeof(table[0]);
  return table;
}

static inline void st41_fmd_put_be32(uint8_t* out, uint32_t word) {
  out[0] = (uint8_t)(word >> 24);
  out[1] = (uint8_t)(word >> 16);
  out[2] = (uint8_t)(word >> 8);
  out[3] = (uint8_t)word;
}

/** The first word of a Data Item Package, ST 2110-41:2024 §5.4 (p6-7). */
static inline uint32_t st41_fmd_header_word(uint32_t dit, uint32_t k, uint32_t length) {
  return (dit << 10) | (k << 9) | length;
}

static inline uint8_t st41_fmd_content_byte(const struct st41_fmd_item_spec* s,
                                            size_t i) {
  switch (s->fill) {
    case ST41_FMD_FILL_ZERO:
      return 0x00;
    case ST41_FMD_FILL_ONES:
      return 0xFF;
    case ST41_FMD_FILL_HEADER:
      return (uint8_t)(ST41_FMD_FILL_HEADER_WORD >> (24 - 8 * (i % 4)));
    case ST41_FMD_FILL_COUNT:
    default:
      return (uint8_t)(i % 255 + 1);
  }
}

/**
 * Writes the RTP payload of p: each item zero padded to a word, then the trailing
 * bytes. Returns its bytes, or -1 when the DIT does not fit 22 bits or room is short.
 */
static inline int st41_fmd_build(const struct st41_fmd_pattern* p, uint8_t* buf,
                                 size_t room) {
  size_t off = 0;

  for (int i = 0; i < p->item_num; i++) {
    const struct st41_fmd_item_spec* s = &p->items[i];
    size_t size = 4 + (((size_t)s->content_bytes + 3) & ~(size_t)3);
    if (s->dit > ST41_FMD_DIT_MAX || room - off < size) return -1;
    st41_fmd_put_be32(buf + off, st41_fmd_header_word(s->dit, s->k, s->length));
    memset(buf + off + 4, 0, size - 4);
    for (size_t j = 0; j < s->content_bytes; j++)
      buf[off + 4 + j] = st41_fmd_content_byte(s, j);
    off += size;
  }
  if (room - off < p->trailing_bytes) return -1;
  memset(buf + off, 0, p->trailing_bytes);
  return (int)(off + p->trailing_bytes);
}

#ifdef __cplusplus
}

#include <algorithm>
#include <initializer_list>
#include <string>
#include <vector>

/** The patterns whose expect is one of `expects`, for ::testing::ValuesIn(). */
static inline std::vector<const st41_fmd_pattern*> st41_fmd_patterns_of(
    std::initializer_list<st41_fmd_expect> expects) {
  size_t num;
  const st41_fmd_pattern* t = st41_fmd_patterns(&num);
  std::vector<const st41_fmd_pattern*> v;
  for (size_t i = 0; i < num; i++)
    if (std::find(expects.begin(), expects.end(), t[i].expect) != expects.end())
      v.push_back(&t[i]);
  return v;
}

/** Names a ::testing::ValuesIn() case of st41_fmd_patterns_of() by its pattern id. */
struct st41_fmd_pattern_name {
  template <class Info>
  std::string operator()(const Info& info) const {
    return info.param->id;
  }
};
#endif

#endif /* _ST41_FMD_PATTERNS_H_ */
