/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "ipmx_info.h"

#include <rte_byteorder.h>
#include <rte_common.h>
#include <rte_cycles.h>
#include <stdio.h>
#include <string.h>

/* the header of an Info Block of block_len octets, TR-10-1 section 8.7 */
static void ipmx_info_build_stream(const struct ipmx_stream_info* stream,
                                   uint16_t block_len, uint8_t* buf) {
  ipmx_put_be16(&buf[0], IPMX_INFO_TAG);
  ipmx_put_be16(&buf[2], block_len / 4 - 1);
  buf[IPMX_INFO_BLOCK_VERSION_OFFSET] = stream->version;
  memset(&buf[IPMX_INFO_BLOCK_VERSION_OFFSET + 1], 0, 3);
  memcpy(&buf[IPMX_TS_REFCLK_OFFSET], stream->ts_refclk, sizeof(stream->ts_refclk));
  memcpy(&buf[IPMX_MEDIACLK_OFFSET], stream->mediaclk, sizeof(stream->mediaclk));
}

/* the video Media Info Block, of type 0x0001 or 0x0003 */
static void ipmx_info_build_video(const struct ipmx_video_info* video, uint16_t type,
                                  uint8_t* mib) {
  uint64_t pixclk = video->pixclk;

  ipmx_put_be16(&mib[0], type);
  ipmx_put_be16(&mib[2], IPMX_MEDIA_INFO_VIDEO_LEN / 4 - 1);
  memcpy(&mib[4], video->sampling, sizeof(video->sampling));
  mib[20] = (video->floating << 7) | (video->depth & 0x7f);
  mib[21] = (video->gpm << 7) | (video->interlaced << 6) | (video->segmented << 5);
  mib[22] = video->par_w;
  mib[23] = video->par_h;
  memcpy(&mib[24], video->range, sizeof(video->range));
  memcpy(&mib[36], video->colorimetry, sizeof(video->colorimetry));
  memcpy(&mib[56], video->tcs, sizeof(video->tcs));
  ipmx_put_be16(&mib[72], video->width);
  ipmx_put_be16(&mib[74], video->height);
  ipmx_put_be32(&mib[76], (video->rate_num & 0x3fffff) << 10 | (video->rate_den & 0x3ff));
  ipmx_put_be32(&mib[80], (uint32_t)(pixclk >> 32));
  ipmx_put_be32(&mib[84], (uint32_t)pixclk);
  ipmx_put_be16(&mib[88], video->htotal);
  ipmx_put_be16(&mib[90], video->vtotal);
}

uint16_t ipmx_info_block_build(const struct ipmx_tx_info* info, uint8_t* buf) {
  RTE_BUILD_BUG_ON(IPMX_INFO_HDR_LEN + IPMX_MEDIA_INFO_VIDEO_LEN != IPMX_INFO_BLOCK_LEN);
  ipmx_info_build_stream(&info->stream, IPMX_INFO_BLOCK_LEN, buf);
  ipmx_info_build_video(&info->video, IPMX_MEDIA_INFO_VIDEO, buf + IPMX_INFO_HDR_LEN);
  return IPMX_INFO_BLOCK_LEN;
}

uint16_t ipmx_info_block_jxs_build(const struct ipmx_tx_info* info,
                                   const struct ipmx_jxs_info* jxs, uint8_t* buf) {
  uint8_t* mib = buf + IPMX_INFO_BLOCK_LEN;

  ipmx_info_build_stream(&info->stream, IPMX_INFO_BLOCK_JXS_LEN, buf);
  ipmx_info_build_video(&info->video, IPMX_MEDIA_INFO_CBR_VIDEO, buf + IPMX_INFO_HDR_LEN);

  ipmx_put_be16(&mib[0], IPMX_MEDIA_INFO_JXS);
  ipmx_put_be16(&mib[2], IPMX_MEDIA_INFO_JXS_LEN / 4 - 1);
  ipmx_put_be32(&mib[4], (uint32_t)jxs->transmode << 31 |
                             (uint32_t)jxs->packetmode << 30 | jxs->ppih);
  ipmx_put_be32(&mib[8], (uint32_t)jxs->plev << 16);
  return IPMX_INFO_BLOCK_JXS_LEN;
}

/* the inverse of ipmx_info_block_build() for one IPMX_MEDIA_INFO_VIDEO_LEN block */
static void ipmx_info_parse_video(const uint8_t* mib, struct ipmx_video_info* video) {
  uint32_t rate = ipmx_get_be32(&mib[76]);

  memcpy(video->sampling, &mib[4], sizeof(video->sampling));
  video->floating = mib[20] >> 7;
  video->depth = mib[20] & 0x7f;
  video->gpm = (mib[21] >> 7) & 1;
  video->interlaced = (mib[21] >> 6) & 1;
  video->segmented = (mib[21] >> 5) & 1;
  video->par_w = mib[22];
  video->par_h = mib[23];
  memcpy(video->range, &mib[24], sizeof(video->range));
  memcpy(video->colorimetry, &mib[36], sizeof(video->colorimetry));
  memcpy(video->tcs, &mib[56], sizeof(video->tcs));
  video->width = ipmx_get_be16(&mib[72]);
  video->height = ipmx_get_be16(&mib[74]);
  video->rate_num = rate >> 10;
  video->rate_den = rate & 0x3ff;
  video->pixclk = (uint64_t)ipmx_get_be32(&mib[80]) << 32 | ipmx_get_be32(&mib[84]);
  video->htotal = ipmx_get_be16(&mib[88]);
  video->vtotal = ipmx_get_be16(&mib[90]);
}

/* TR-10-15 Part 1 section 9, the reserved bits dropped */
static void ipmx_info_parse_jxs(const uint8_t* mib, struct ipmx_jxs_info* jxs) {
  uint32_t word1 = ipmx_get_be32(&mib[4]);

  jxs->transmode = word1 >> 31;
  jxs->packetmode = (word1 >> 30) & 1;
  jxs->ppih = word1 & 0xffff;
  jxs->plev = ipmx_get_be16(&mib[8]);
}

/* one whole Media Info Block of len octets, the first of a type kept; false if it is too
 * short for its type */
static bool ipmx_info_parse_mib(const uint8_t* mib, size_t len, uint16_t video_mib,
                                struct ipmx_rx_sr_info* sr) {
  uint16_t type = ipmx_get_be16(mib);

  if (type == video_mib) {
    if (len < IPMX_MEDIA_INFO_VIDEO_LEN) return false;
    if (!sr->has_video_mib) ipmx_info_parse_video(mib, &sr->video);
    sr->has_video_mib = true;
  } else if (type == IPMX_MEDIA_INFO_JXS && video_mib == IPMX_MEDIA_INFO_CBR_VIDEO) {
    if (len < IPMX_MEDIA_INFO_JXS_LEN) return false;
    if (!sr->has_jxs_mib) ipmx_info_parse_jxs(mib, &sr->jxs);
    sr->has_jxs_mib = true;
  } else {
    sr->unknown_mib++;
  }
  return true;
}

void ipmx_info_block_parse(const uint8_t* ext, size_t len, uint16_t video_mib,
                           struct ipmx_rx_sr_info* sr) {
  size_t block_len = ipmx_item_len(ext, len);
  size_t mib_len;

  if (len < IPMX_ITEM_HDR_LEN || ipmx_get_be16(ext) != IPMX_INFO_TAG) return;
  if (block_len < IPMX_INFO_HDR_LEN) {
    sr->info_malformed = 1;
    return;
  }

  sr->has_info = true;
  sr->stream.version = ext[IPMX_INFO_BLOCK_VERSION_OFFSET];
  memcpy(sr->stream.ts_refclk, &ext[IPMX_TS_REFCLK_OFFSET], sizeof(sr->stream.ts_refclk));
  memcpy(sr->stream.mediaclk, &ext[IPMX_MEDIACLK_OFFSET], sizeof(sr->stream.mediaclk));
  for (size_t off = IPMX_INFO_HDR_LEN; off < block_len; off += mib_len) {
    mib_len = ipmx_item_len(&ext[off], block_len - off);
    if (!mib_len || !ipmx_info_parse_mib(&ext[off], mib_len, video_mib, sr)) {
      sr->info_malformed = 1;
      return;
    }
  }
}

struct ipmx_refclk ipmx_refclk_from_ptp(const struct ipmx_ptp_snap* snap,
                                        uint64_t now_ns) {
  struct ipmx_refclk clk = {0};
  int log_interval;
  uint64_t timeout_ns;

  /* RFC 7273: an IEEE1588-2008 ptp-domain is 0 to 127 */
  if (!snap->builtin || !snap->connected || !snap->announce_ns || snap->domain > 127)
    return clk;
  /* the IEEE 1588 default and the ST 2059-2 profile ranges */
  log_interval = RTE_MAX(-3, RTE_MIN(4, snap->log_announce_interval));
  timeout_ns = log_interval >= 0 ? (3ull * NS_PER_S) << log_interval
                                 : (3ull * NS_PER_S) >> -log_interval;
  /* signed: an Announce stamped on the PTP thread after now_ns was read is fresh */
  if ((int64_t)(now_ns - snap->announce_ns) >= (int64_t)timeout_ns) return clk;

  clk.ptp = true;
  clk.domain = snap->domain;
  clk.gm_id = snap->gm_id;
  return clk;
}

void ipmx_refclk_print(const struct ipmx_refclk* clk, const char* localmac,
                       char* ts_refclk) {
  const uint64_t gm_id = rte_cpu_to_be_64(clk->gm_id);
  const uint8_t* id = (const uint8_t*)&gm_id;

  if (!clk->ptp) {
    memcpy(ts_refclk, localmac, IPMX_TS_REFCLK_LEN);
    return;
  }
  memset(ts_refclk, 0, IPMX_TS_REFCLK_LEN);
  /* ST 2110-10 section 8.2 */
  snprintf(ts_refclk, IPMX_TS_REFCLK_LEN,
           "ptp=IEEE1588-2008:%02X-%02X-%02X-%02X-%02X-%02X-%02X-%02X:%u", id[0], id[1],
           id[2], id[3], id[4], id[5], id[6], id[7], clk->domain);
}
