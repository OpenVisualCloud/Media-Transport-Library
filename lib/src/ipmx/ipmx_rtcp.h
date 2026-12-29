/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _IPMX_RTCP_H_
#define _IPMX_RTCP_H_

#include <rte_common.h>
#include <stddef.h>
#include <stdint.h>

#include "ipmx/ipmx_api.h"
#include "ipmx_info.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The RTCP packets (RFC 3550) that carry an IPMX Sender Report, as octets only: no
 * session, no mbuf, any kind of media. */

/* RFC 3550 section 6.4.1, without report blocks */
#define IPMX_RTCP_SR_LEN (28)
/* "255.255.255.255" and its terminating null */
#define IPMX_RTCP_CNAME_MAX (16)
/* the most ipmx_rtcp_build() writes: the SR, its Info Block, the SDES with its CNAME */
#define IPMX_RTCP_MAX_LEN                           \
  (IPMX_RTCP_SR_LEN + IPMX_INFO_BLOCK_JXS_LEN + 8 + \
   RTE_ALIGN_CEIL(2 + IPMX_RTCP_CNAME_MAX, 4))

/* what a Sender Report says, but its counts */
struct ipmx_rtcp_report {
  uint32_t ssrc;
  uint64_t tai_ns; /* the PTP time of rtp_ts */
  uint32_t rtp_ts;
  const uint8_t* info_block;
  uint16_t info_block_len;
  const char* cname;
};

/** Write the SR of report with zero counts, then the SDES CNAME; returns the octets. */
uint16_t ipmx_rtcp_build(const struct ipmx_rtcp_report* report, uint8_t* rtcp);
/** Write the packets sent and their RTP payload octets, both mod 2^32, to a built SR. */
void ipmx_rtcp_put_counts(uint8_t* rtcp, uint32_t pkts, uint32_t octets);
/**
 * Parse one compound RTCP packet of len bytes, never reading past it. On 0 sr holds the
 * first Sender Report, its Info Block and CNAME, unknown_mib the Media Info Blocks of
 * unknown type in it and info_malformed 1 for an Info Block defect; the other counters
 * are 0. video_mib is the session's video Media Info Block type; with
 * IPMX_MEDIA_INFO_CBR_VIDEO the JPEG XS one is decoded too, else it is unknown.
 * -ENOENT: no Sender Report, -EINVAL: malformed.
 */
int ipmx_rtcp_parse(const uint8_t* rtcp, size_t len, uint16_t video_mib,
                    struct ipmx_rx_sr_info* sr);

#ifdef __cplusplus
}
#endif

#endif
