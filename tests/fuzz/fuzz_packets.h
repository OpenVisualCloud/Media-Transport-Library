/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * One fuzz input holds several packets: a frame needs them to end, and a repeated or a
 * reordered packet needs one before it. Each packet has its length in front, two bytes,
 * little endian; a length past the end takes the rest of the input.
 *
 * Each buffer the library writes to is an allocation of its own, of the exact size, so
 * that ASan sees a write past its end.
 */

#ifndef _MTL_FUZZ_PACKETS_H_
#define _MTL_FUZZ_PACKETS_H_

#include <rte_mbuf.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline void* fuzz_buf(size_t size) {
  void* buf = calloc(1, size);
  if (!buf) abort();
  return buf;
}

/* Takes the next packet of at least min_len bytes off the input, cut to the data room of
 * one mbuf. NULL at the end of the input. The data room after the packet is zero: a
 * parser that reads on there must not see an earlier input, or a crash does not repeat.
 */
static inline struct rte_mbuf* fuzz_next_pkt(struct rte_mempool* pool,
                                             const uint8_t** data, size_t* size,
                                             size_t min_len) {
  while (*size > 2) {
    const uint8_t* pkt = *data + 2;
    size_t len = RTE_MIN((size_t)((*data)[0] | (*data)[1] << 8), *size - 2);
    *data += 2 + len;
    *size -= 2 + len;
    if (len < min_len) continue;

    struct rte_mbuf* mbuf = rte_pktmbuf_alloc(pool);
    if (!mbuf) return NULL;
    len = RTE_MIN(len, (size_t)rte_pktmbuf_tailroom(mbuf));
    memset(rte_pktmbuf_mtod(mbuf, void*), 0, rte_pktmbuf_tailroom(mbuf));
    memcpy(rte_pktmbuf_append(mbuf, (uint16_t)len), pkt, len);
    return mbuf;
  }
  return NULL;
}

#endif
