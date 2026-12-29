/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _IPMX_RTCP_H_
#define _IPMX_RTCP_H_

#include <stddef.h>
#include <stdint.h>

#include "ipmx/ipmx_api.h"
#include "ipmx_info.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The RTCP packets (RFC 3550) that carry an IPMX Sender Report, as octets only: no
 * session, no mbuf, any kind of media. */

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
