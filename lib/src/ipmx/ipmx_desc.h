/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _IPMX_DESC_H_
#define _IPMX_DESC_H_

#include <rte_seqcount.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "../mt_main.h"
#include "ipmx_info.h"
#include "ipmx_sdp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What an IPMX TX session says about its stream: the format, the clock and the version.
 * The Sender Reports carry it as info_block, the application reads it as info or SDP. */
struct ipmx_desc {
  struct mtl_main_impl* impl;
  enum mtl_port port; /* the P port, whose PTP clock and MAC name the clock */
  /* version unused: block_version is the one on the wire; ts_refclk under info_seq */
  struct ipmx_video_info info;
  _Atomic uint8_t block_version;
  rte_seqcount_t info_seq; /* the transmitter writes ts_refclk and the version under it */
  char localmac[IPMX_TS_REFCLK_LEN];
  /* of ipmx_desc_set_app_clock(), empty for none; written under app_seq */
  char app_refclk[IPMX_TS_REFCLK_LEN];
  rte_seqcount_t app_seq;
  /* transmitter only */
  bool sent; /* a report was built from info_block, so a receiver may know it */
  uint8_t info_block[IPMX_INFO_BLOCK_JXS_LEN];
  uint16_t info_block_len;
  /* st22: the Media Info Block 0x0008 and the SDP read these, fixed at create */
  struct ipmx_jxs_info jxs;
  uint32_t jxsv_kbps;
  /* ipmx_desc_sdp_media() only, under the session lock */
  uint64_t sdp_sess_id;
  uint64_t sdp_sess_version; /* 1 at the first SDP, whose media differ from none */
  struct ipmx_sdp_media sdp_last;
};

struct st_tx_video_session_impl;
/** Describe the stream of s, after its header templates and st22 boxes are set. */
int ipmx_desc_init(struct ipmx_desc* desc, struct mtl_main_impl* impl,
                   struct st_tx_video_session_impl* s);
/** Bring info_block up to date, once a frame. Tasklet safe. */
void ipmx_desc_refresh(struct ipmx_desc* desc);

/* for the application, never block the transmitter */
void ipmx_desc_set_version(struct ipmx_desc* desc, uint8_t version);
/** -EINVAL on a malformed ts_refclk; NULL goes back to the automatic clock. */
int ipmx_desc_set_app_clock(struct ipmx_desc* desc, const char* ts_refclk);
void ipmx_desc_get_info(struct ipmx_desc* desc, struct ipmx_video_info* info);
/** Fill m for the SDP of s and return its version, new if m changed; session lock. */
uint64_t ipmx_desc_sdp_media(struct ipmx_desc* desc, struct st_tx_video_session_impl* s,
                             struct ipmx_sdp_media* m);

#ifdef __cplusplus
}
#endif

#endif
