/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "ipmx_desc.h"

#include "../mt_log.h"
#include "../mt_ptp.h"
#include "../mt_util.h"
#include "../st2110/st_tx_video_session.h"
#include "ipmx_jxs.h"

struct ipmx_desc_sampling {
  const char* sampling;
  uint8_t depth;
};

/* ST 2110-20 section 7.4.1; V210 and planar 10-bit LE have no RFC 4175 pgroup */
static const struct ipmx_desc_sampling ipmx_desc_samplings[] = {
    [ST20_FMT_YUV_422_10BIT] = {"YCbCr-4:2:2", 10},
    [ST20_FMT_YUV_422_8BIT] = {"YCbCr-4:2:2", 8},
    [ST20_FMT_YUV_422_12BIT] = {"YCbCr-4:2:2", 12},
    [ST20_FMT_YUV_422_16BIT] = {"YCbCr-4:2:2", 16},
    [ST20_FMT_YUV_420_8BIT] = {"YCbCr-4:2:0", 8},
    [ST20_FMT_YUV_420_10BIT] = {"YCbCr-4:2:0", 10},
    [ST20_FMT_YUV_420_12BIT] = {"YCbCr-4:2:0", 12},
    [ST20_FMT_YUV_420_16BIT] = {"YCbCr-4:2:0", 16},
    [ST20_FMT_RGB_8BIT] = {"RGB", 8},
    [ST20_FMT_RGB_10BIT] = {"RGB", 10},
    [ST20_FMT_RGB_12BIT] = {"RGB", 12},
    [ST20_FMT_RGB_16BIT] = {"RGB", 16},
    [ST20_FMT_YUV_444_8BIT] = {"YCbCr-4:4:4", 8},
    [ST20_FMT_YUV_444_10BIT] = {"YCbCr-4:4:4", 10},
    [ST20_FMT_YUV_444_12BIT] = {"YCbCr-4:4:4", 12},
    [ST20_FMT_YUV_444_16BIT] = {"YCbCr-4:4:4", 16},
};

/* fills stream, but its version */
static int ipmx_desc_stream_info(struct ipmx_stream_info* stream,
                                 struct mtl_main_impl* impl, enum mtl_port port) {
  struct rte_ether_addr mac;
  const uint8_t* m = mac.addr_bytes;
  int ret = mt_macaddr_get(impl, port, &mac);

  if (ret < 0) {
    err("%s, port %d mac get fail %d\n", __func__, port, ret);
    return ret;
  }
  /* TR-10-1 section 10.4 localmac form, the SR switches to PTP when it applies */
  snprintf(stream->ts_refclk, sizeof(stream->ts_refclk),
           "localmac=%02X-%02X-%02X-%02X-%02X-%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  /* TR-10-1 section 10.5: the RTP clock derives from the Internal Clock */
  snprintf(stream->mediaclk, sizeof(stream->mediaclk), "direct=0");
  return 0;
}

static int ipmx_desc_video_info(struct ipmx_video_info* video,
                                const struct st_tx_video_session_impl* s) {
  const struct st20_tx_ops* ops = &s->ops;
  const struct st_fps_timing* fps = &s->fps_tm;

  if (ops->fmt >= RTE_DIM(ipmx_desc_samplings)) {
    err("%s(%d), fmt %d has no ST 2110-20 section 7.4.1 sampling\n", __func__, s->idx,
        ops->fmt);
    return -ENOTSUP;
  }
  if (s->st22_info) {
    /* the depth of the jpvi schar; s->ops.fmt is a placeholder, M is ST 2110-20 only */
    snprintf(video->sampling, sizeof(video->sampling), "RGB");
    video->depth = ipmx_jxs_schar_depth(ntohs(s->st22_info->st22_boxes.jpvs.jpvi.schar));
  } else {
    snprintf(video->sampling, sizeof(video->sampling), "%s",
             ipmx_desc_samplings[ops->fmt].sampling);
    video->depth = ipmx_desc_samplings[ops->fmt].depth;
    video->gpm = ops->packing != ST20_PACKING_BPM;
  }
  /* TR-10-2 section 10 and TR-10-9 section 20 defaults, no ops to signal others */
  video->par_w = 1;
  video->par_h = 1;
  snprintf(video->range, sizeof(video->range), "NARROW");
  snprintf(video->colorimetry, sizeof(video->colorimetry), "BT709");
  snprintf(video->tcs, sizeof(video->tcs), "SDR");
  video->width = ops->width;
  video->height = ops->height;
  video->rate_num = fps->mul;
  video->rate_den = fps->den;
  /* TR-10-9 section 10, a non-baseband sender */
  video->pixclk =
      ((uint64_t)ops->width * ops->height * fps->mul + fps->den / 2) / fps->den;
  video->htotal = ops->width;
  video->vtotal = ops->height;
  return 0;
}

/* info is zero */
static int ipmx_desc_tx_info(struct ipmx_tx_info* info, struct mtl_main_impl* impl,
                             enum mtl_port port,
                             const struct st_tx_video_session_impl* s) {
  int ret = ipmx_desc_video_info(&info->video, s);

  if (ret < 0) return ret;
  return ipmx_desc_stream_info(&info->stream, impl, port);
}

/* false while an Announce is being stored */
static bool ipmx_desc_ptp_snap(struct mtl_main_impl* impl, enum mtl_port port,
                               struct ipmx_ptp_snap* snap) {
  const struct mt_ptp_impl* ptp = mt_get_ptp(impl, port);
  uint32_t sn;

  memset(snap, 0, sizeof(*snap));
  /* an application time source is not known to follow the master the PTP stack sees */
  if (!ptp || !ptp->active || !mt_user_ptp_service(impl) || mt_user_ptp_time_fn(impl) ||
      mt_user_ptp_tsc_source(impl))
    return true;
  snap->builtin = true;
  snap->connected = ptp->connected;
  sn = rte_seqcount_read_begin(&ptp->master_announce_seq);
  snap->announce_ns =
      atomic_load_explicit(&ptp->master_announce_ns, memory_order_relaxed);
  snap->log_announce_interval =
      atomic_load_explicit(&ptp->master_log_announce_interval, memory_order_relaxed);
  snap->gm_id = atomic_load_explicit(&ptp->master_gm_id, memory_order_relaxed);
  snap->domain = atomic_load_explicit(&ptp->master_domain, memory_order_relaxed);
  return !rte_seqcount_read_retry(&ptp->master_announce_seq, sn);
}

/* The ts-refclk of now: the application's or, without one, that of the PTP clock of the
 * port. False while either is being written. */
static bool ipmx_desc_clock_now(const struct ipmx_desc* desc, char* ts_refclk) {
  const uint32_t sn = rte_seqcount_read_begin(&desc->app_seq);
  struct ipmx_ptp_snap snap;
  struct ipmx_refclk clk;

  memcpy(ts_refclk, desc->app_refclk, IPMX_TS_REFCLK_LEN);
  if (rte_seqcount_read_retry(&desc->app_seq, sn)) return false;
  if (ts_refclk[0]) return true;

  if (!ipmx_desc_ptp_snap(desc->impl, desc->port, &snap)) return false;
  clk = ipmx_refclk_from_ptp(&snap, mt_get_tsc(desc->impl));
  ipmx_refclk_print(&clk, desc->localmac, ts_refclk);
  return true;
}

/* TR-10-1 section 8.7 and TR-10-9 section 12: a new ts-refclk is a new block version,
 * except before the first SR, which no receiver saw */
static void ipmx_desc_put_clock(struct ipmx_desc* desc, const char* ts_refclk) {
  if (!memcmp(ts_refclk, desc->info.stream.ts_refclk, IPMX_TS_REFCLK_LEN)) return;

  rte_seqcount_write_begin(&desc->info_seq);
  memcpy(desc->info.stream.ts_refclk, ts_refclk, IPMX_TS_REFCLK_LEN);
  memcpy(&desc->info_block[IPMX_TS_REFCLK_OFFSET], ts_refclk, IPMX_TS_REFCLK_LEN);
  if (desc->sent)
    atomic_fetch_add_explicit(&desc->block_version, 1, memory_order_relaxed);
  rte_seqcount_write_end(&desc->info_seq);
  dbg("%s, ts-refclk %s\n", __func__, ts_refclk);
}

void ipmx_desc_refresh(struct ipmx_desc* desc) {
  char ts_refclk[IPMX_TS_REFCLK_LEN];

  if (ipmx_desc_clock_now(desc, ts_refclk)) ipmx_desc_put_clock(desc, ts_refclk);
  desc->info_block[IPMX_INFO_BLOCK_VERSION_OFFSET] =
      atomic_load_explicit(&desc->block_version, memory_order_relaxed);
}

static void ipmx_desc_init_clock(struct ipmx_desc* desc) {
  char ts_refclk[IPMX_TS_REFCLK_LEN];

  rte_seqcount_init(&desc->info_seq);
  rte_seqcount_init(&desc->app_seq);
  memcpy(desc->localmac, desc->info.stream.ts_refclk, sizeof(desc->localmac));
  while (!ipmx_desc_clock_now(desc, ts_refclk)) rte_pause();
  ipmx_desc_put_clock(desc, ts_refclk);
}

/* st22: what the JPEG XS boxes and the RTP payload header say */
static void ipmx_desc_init_jxs(struct ipmx_desc* desc,
                               const struct st_tx_video_session_impl* s) {
  const struct st22_rfc9134_rtp_hdr* rtp = &s->st22_info->rtp_hdr[MTL_SESSION_PORT_P];
  const struct st22_jxpl* jxpl = &s->st22_info->st22_boxes.jpvs.jxpl;

  desc->jxs.transmode = rtp->trans_order;
  desc->jxs.packetmode = rtp->kmode;
  desc->jxs.ppih = ntohs(jxpl->ppih);
  desc->jxs.plev = ntohs(jxpl->plev);
  desc->jxsv_kbps = ipmx_sdp_jxsv_kbps(
      (uint64_t)s->st22_box_hdr_length + s->st22_codestream_size, s->st20_pkt_len,
      desc->info.video.rate_num, desc->info.video.rate_den);
}

int ipmx_desc_init(struct ipmx_desc* desc, struct mtl_main_impl* impl,
                   struct st_tx_video_session_impl* s) {
  int ret;

  desc->impl = impl;
  desc->port = mt_port_logic2phy(s->port_maps, MTL_SESSION_PORT_P);
  ret = ipmx_desc_tx_info(&desc->info, impl, desc->port, s);
  if (ret < 0) return ret;
  ipmx_desc_init_clock(desc);
  if (s->st22_info) {
    ipmx_desc_init_jxs(desc, s);
    desc->info_block_len =
        ipmx_info_block_jxs_build(&desc->info, &desc->jxs, desc->info_block);
  } else {
    desc->info_block_len = ipmx_info_block_build(&desc->info, desc->info_block);
  }
  /* the VSF SDP parser rejects a zero id, which an app ptp_get_time_fn can give */
  desc->sdp_sess_id = RTE_MAX(mt_get_ptp_time(impl, desc->port), (uint64_t)1);
  return 0;
}

void ipmx_desc_set_version(struct ipmx_desc* desc, uint8_t version) {
  atomic_store_explicit(&desc->block_version, version, memory_order_relaxed);
}

static bool ipmx_desc_ts_refclk_valid(const char* ts_refclk) {
  const size_t len = strnlen(ts_refclk, IPMX_TS_REFCLK_LEN);

  if (len >= IPMX_TS_REFCLK_LEN) return false;
  if (!(len > 4 && !strncmp(ts_refclk, "ptp=", 4)) &&
      !(len > 9 && !strncmp(ts_refclk, "localmac=", 9)))
    return false;
  for (size_t i = 0; i < len; i++) {
    /* visible ASCII, an SDP attribute value has no space */
    if (ts_refclk[i] <= ' ' || ts_refclk[i] > '~') return false;
  }
  return true;
}

int ipmx_desc_set_app_clock(struct ipmx_desc* desc, const char* ts_refclk) {
  if (ts_refclk && !ipmx_desc_ts_refclk_valid(ts_refclk)) return -EINVAL;

  rte_seqcount_write_begin(&desc->app_seq);
  memset(desc->app_refclk, 0, sizeof(desc->app_refclk));
  if (ts_refclk) memcpy(desc->app_refclk, ts_refclk, strlen(ts_refclk));
  rte_seqcount_write_end(&desc->app_seq);
  return 0;
}

void ipmx_desc_get_info(struct ipmx_desc* desc, struct ipmx_tx_info* info) {
  uint32_t sn;

  do {
    sn = rte_seqcount_read_begin(&desc->info_seq);
    mt_memcpy(info, &desc->info, sizeof(*info));
    info->stream.version =
        atomic_load_explicit(&desc->block_version, memory_order_relaxed);
  } while (rte_seqcount_read_retry(&desc->info_seq, sn));
}

/* how the packets of s are sent; the session lock serializes updates of the destination
 */
static void ipmx_desc_wire_state(const struct st_tx_video_session_impl* s,
                                 struct ipmx_sdp_media* m) {
  RTE_BUILD_BUG_ON(IPMX_SDP_NAME_MAX != ST_MAX_NAME_LEN);
  m->payload_type = s->s_hdr[MTL_SESSION_PORT_P].rtp.base.payload_type;
  m->wide = s->ops.pacing == ST21_PACING_WIDE;
  m->num_port = s->ops.num_port;
  snprintf(m->name, sizeof(m->name), "%s", s->ops_name);
  for (int i = 0; i < m->num_port; i++) {
    const struct st_rfc4175_video_hdr* hdr = &s->s_hdr[i];

    memcpy(m->leg[i].sip, &hdr->ipv4.src_addr, MTL_IP_ADDR_LEN);
    memcpy(m->leg[i].dip, &hdr->ipv4.dst_addr, MTL_IP_ADDR_LEN);
    m->leg[i].udp_port = ntohs(hdr->udp.dst_port);
  }
}

uint64_t ipmx_desc_sdp_media(struct ipmx_desc* desc, struct st_tx_video_session_impl* s,
                             struct ipmx_sdp_media* m) {
  memset(m, 0, sizeof(*m));
  ipmx_desc_get_info(desc, &m->info);
  ipmx_desc_wire_state(s, m);
  if (s->st22_info) {
    m->jxsv = true;
    m->jxs = desc->jxs;
    m->bitrate_kbps = desc->jxsv_kbps;
  }
  /* m is zeroed before it is filled, so its padding compares equal */
  /* NOLINTNEXTLINE(bugprone-suspicious-memory-comparison) */
  if (memcmp(m, &desc->sdp_last, sizeof(*m))) desc->sdp_sess_version++;
  memcpy(&desc->sdp_last, m, sizeof(*m));
  return desc->sdp_sess_version;
}
