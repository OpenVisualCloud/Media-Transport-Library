/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "ipmx_rtcp.h"

#include <errno.h>
#include <rte_cycles.h>
#include <string.h>

#define IPMX_RTCP_VERSION (2)
#define IPMX_RTCP_PADDING (0x20)
#define IPMX_RTCP_COUNT_MASK (0x1f)
#define IPMX_RTCP_PT_SR (200)
#define IPMX_RTCP_PT_SDES (202)
#define IPMX_RTCP_REPORT_BLOCK_LEN (24)
#define IPMX_RTCP_SDES_END (0)
#define IPMX_RTCP_SDES_CNAME (1)

/* the header that every RTCP packet starts with; the count is of reports or chunks */
static void ipmx_rtcp_put_hdr(uint8_t* pkt, uint8_t count, uint8_t type, uint16_t len,
                              uint32_t ssrc) {
  pkt[0] = IPMX_RTCP_VERSION << 6 | count;
  pkt[1] = type;
  ipmx_put_be16(&pkt[2], len / 4 - 1);
  ipmx_put_be32(&pkt[4], ssrc);
}

static uint16_t ipmx_rtcp_build_sr(const struct ipmx_rtcp_report* r, uint8_t* pkt) {
  uint16_t len = IPMX_RTCP_SR_LEN + r->info_block_len;

  ipmx_rtcp_put_hdr(pkt, 0, IPMX_RTCP_PT_SR, len, r->ssrc);
  /* TR-10-1 section 8.7: PTP truncated timestamp, not the RFC 3550 NTP format */
  ipmx_put_be32(&pkt[8], (uint32_t)(r->tai_ns / NS_PER_S));
  ipmx_put_be32(&pkt[12], (uint32_t)(r->tai_ns % NS_PER_S));
  ipmx_put_be32(&pkt[16], r->rtp_ts);
  ipmx_rtcp_put_counts(pkt, 0, 0);
  memcpy(&pkt[IPMX_RTCP_SR_LEN], r->info_block, r->info_block_len);
  return len;
}

/* one chunk with the CNAME item, null terminated to the word end (RFC 3550 6.5) */
static uint16_t ipmx_rtcp_build_sdes(const struct ipmx_rtcp_report* r, uint8_t* pkt) {
  uint8_t cname_len = strlen(r->cname);
  uint16_t len = 8 + RTE_ALIGN_CEIL(2 + cname_len + 1, 4);

  memset(pkt, 0, len);
  ipmx_rtcp_put_hdr(pkt, 1, IPMX_RTCP_PT_SDES, len, r->ssrc);
  pkt[8] = IPMX_RTCP_SDES_CNAME;
  pkt[9] = cname_len;
  memcpy(&pkt[10], r->cname, cname_len);
  return len;
}

uint16_t ipmx_rtcp_build(const struct ipmx_rtcp_report* report, uint8_t* rtcp) {
  uint16_t sr_len = ipmx_rtcp_build_sr(report, rtcp);

  return sr_len + ipmx_rtcp_build_sdes(report, rtcp + sr_len);
}

void ipmx_rtcp_put_counts(uint8_t* rtcp, uint32_t pkts, uint32_t octets) {
  ipmx_put_be32(&rtcp[20], pkts);
  ipmx_put_be32(&rtcp[24], octets);
}

/* an SR of len content octets; one after the first is only checked */
static int ipmx_rtcp_parse_sr(const uint8_t* pkt, size_t len, uint16_t video_mib,
                              bool* found, struct ipmx_rx_sr_info* sr) {
  size_t rc = pkt[0] & IPMX_RTCP_COUNT_MASK;
  size_t ext = IPMX_RTCP_SR_LEN + rc * IPMX_RTCP_REPORT_BLOCK_LEN;

  if (len < ext) return -EINVAL;
  if (*found) return 0;
  *found = true;
  sr->ssrc = ipmx_get_be32(&pkt[4]);
  sr->ptp_sec = ipmx_get_be32(&pkt[8]);
  sr->ptp_ns = ipmx_get_be32(&pkt[12]);
  sr->rtp_timestamp = ipmx_get_be32(&pkt[16]);
  sr->pkt_count = ipmx_get_be32(&pkt[20]);
  sr->octet_count = ipmx_get_be32(&pkt[24]);
  ipmx_info_block_parse(&pkt[ext], len - ext, video_mib, sr);
  return 0;
}

/* The octets of the first SDES chunk (RFC 3550 section 6.5) in len, 0 if malformed: an
 * SSRC, items, the null item, then up to the word end. With want the CNAME of ssrc goes
 * to cname. */
static size_t ipmx_rtcp_parse_sdes_chunk(const uint8_t* chunk, size_t len, bool want,
                                         uint32_t ssrc, char* cname) {
  size_t off = 4;

  if (len < off) return 0;
  want = want && ipmx_get_be32(chunk) == ssrc;
  while (off < len && chunk[off] != IPMX_RTCP_SDES_END) {
    const uint8_t* item = &chunk[off];
    size_t left = len - off;

    if (left < 2 || left - 2 < item[1]) return 0;
    if (want && item[0] == IPMX_RTCP_SDES_CNAME) {
      memcpy(cname, &item[2], item[1]);
      cname[item[1]] = '\0';
    }
    off += 2 + item[1];
  }
  return RTE_MIN(RTE_ALIGN_CEIL(off + 1, 4), len);
}

static int ipmx_rtcp_parse_sdes(const uint8_t* pkt, size_t len, bool want, uint32_t ssrc,
                                char* cname) {
  uint8_t sc = pkt[0] & IPMX_RTCP_COUNT_MASK;
  size_t off = IPMX_ITEM_HDR_LEN;

  for (uint8_t c = 0; c < sc; c++) {
    size_t chunk = ipmx_rtcp_parse_sdes_chunk(&pkt[off], len - off, want, ssrc, cname);

    if (!chunk) return -EINVAL;
    off += chunk;
  }
  return 0;
}

/* the octets of a packet without its padding, 0 if the padding count is wrong */
static size_t ipmx_rtcp_content_len(const uint8_t* pkt, size_t pkt_len) {
  uint8_t pad = pkt[pkt_len - 1];

  if (!(pkt[0] & IPMX_RTCP_PADDING)) return pkt_len;
  if (!pad || pad > pkt_len - IPMX_ITEM_HDR_LEN) return 0;
  return pkt_len - pad;
}

int ipmx_rtcp_parse(const uint8_t* rtcp, size_t len, uint16_t video_mib,
                    struct ipmx_rx_sr_info* sr) {
  bool found = false;
  size_t off = 0;

  memset(sr, 0, sizeof(*sr));
  do {
    const uint8_t* pkt = &rtcp[off];
    size_t pkt_len = ipmx_item_len(pkt, len - off);
    size_t content;
    int ret = 0;

    if (!pkt_len || (pkt[0] >> 6) != IPMX_RTCP_VERSION) return -EINVAL;
    content = ipmx_rtcp_content_len(pkt, pkt_len);
    if (!content) return -EINVAL;
    if (pkt[1] == IPMX_RTCP_PT_SR)
      ret = ipmx_rtcp_parse_sr(pkt, content, video_mib, &found, sr);
    else if (pkt[1] == IPMX_RTCP_PT_SDES)
      ret = ipmx_rtcp_parse_sdes(pkt, content, found, sr->ssrc, sr->cname);
    if (ret < 0) return ret;
    off += pkt_len;
  } while (off < len);
  return found ? 0 : -ENOENT;
}
