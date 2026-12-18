/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * MTL session ops -> res_desc, and activation plan -> MTL update argument. Every
 * IS-04/IS-05/SDP field that describes the essence or the transport is derived here from
 * the ops the application passed to MTL. Uses MTL headers for types only; calls nothing
 * in libmtl.
 */
#include <arpa/inet.h>
#include <mtl/mtl_api.h>
#include <mtl/st30_pipeline_api.h>
#include <mtl/st_pipeline_api.h>

#include <cerrno>
#include <cstring>

#include "model.h"

namespace mtl_nmos {

static std::string ip_str(const uint8_t ip[MTL_IP_ADDR_LEN]) {
  char buf[INET_ADDRSTRLEN];
  inet_ntop(AF_INET, ip, buf, sizeof(buf));
  return buf;
}

static bool ip_zero(const uint8_t ip[MTL_IP_ADDR_LEN]) {
  return !(ip[0] | ip[1] | ip[2] | ip[3]);
}

static nmos::rational fps_rate(enum st_fps f) {
  switch (f) {
    case ST_FPS_P59_94:
      return {60000, 1001};
    case ST_FPS_P50:
      return {50, 1};
    case ST_FPS_P29_97:
      return {30000, 1001};
    case ST_FPS_P25:
      return {25, 1};
    case ST_FPS_P119_88:
      return {120000, 1001};
    case ST_FPS_P120:
      return {120, 1};
    case ST_FPS_P100:
      return {100, 1};
    case ST_FPS_P60:
      return {60, 1};
    case ST_FPS_P30:
      return {30, 1};
    case ST_FPS_P24:
      return {24, 1};
    case ST_FPS_P23_98:
      return {24000, 1001};
    default:
      throw model_error("unsupported st_fps " + std::to_string((int)f));
  }
}

static void st20_fmt_to(enum st20_fmt f, video_format& v) {
  switch (f) {
    case ST20_FMT_YUV_422_8BIT:
      v.sampling = "YCbCr-4:2:2", v.depth = 8;
      break;
    case ST20_FMT_YUV_422_10BIT:
      v.sampling = "YCbCr-4:2:2", v.depth = 10;
      break;
    case ST20_FMT_YUV_422_12BIT:
      v.sampling = "YCbCr-4:2:2", v.depth = 12;
      break;
    case ST20_FMT_YUV_422_16BIT:
      v.sampling = "YCbCr-4:2:2", v.depth = 16;
      break;
    case ST20_FMT_YUV_420_8BIT:
      v.sampling = "YCbCr-4:2:0", v.depth = 8;
      break;
    case ST20_FMT_YUV_420_10BIT:
      v.sampling = "YCbCr-4:2:0", v.depth = 10;
      break;
    case ST20_FMT_YUV_420_12BIT:
      v.sampling = "YCbCr-4:2:0", v.depth = 12;
      break;
    case ST20_FMT_YUV_420_16BIT:
      v.sampling = "YCbCr-4:2:0", v.depth = 16;
      break;
    case ST20_FMT_RGB_8BIT:
      v.sampling = "RGB", v.depth = 8;
      break;
    case ST20_FMT_RGB_10BIT:
      v.sampling = "RGB", v.depth = 10;
      break;
    case ST20_FMT_RGB_12BIT:
      v.sampling = "RGB", v.depth = 12;
      break;
    case ST20_FMT_RGB_16BIT:
      v.sampling = "RGB", v.depth = 16;
      break;
    case ST20_FMT_YUV_444_8BIT:
      v.sampling = "YCbCr-4:4:4", v.depth = 8;
      break;
    case ST20_FMT_YUV_444_10BIT:
      v.sampling = "YCbCr-4:4:4", v.depth = 10;
      break;
    case ST20_FMT_YUV_444_12BIT:
      v.sampling = "YCbCr-4:4:4", v.depth = 12;
      break;
    case ST20_FMT_YUV_444_16BIT:
      v.sampling = "YCbCr-4:4:4", v.depth = 16;
      break;
    default: /* planar/V210 are buffer layouts, not ST 2110-20 wire formats */
      throw model_error("transport_fmt " + std::to_string((int)f) +
                        " has no ST 2110-20 mapping");
  }
}

static const char* pacing_tp(enum st21_pacing p) {
  switch (p) {
    case ST21_PACING_NARROW:
      return "2110TPN";
    case ST21_PACING_WIDE:
      return "2110TPW";
    case ST21_PACING_LINEAR:
      return "2110TPNL";
    default:
      throw model_error("unsupported pacing");
  }
}

static void audio_fmt_to(enum st30_fmt f, enum st30_sampling s, enum st30_ptime p,
                         uint16_t channels, audio_format& a) {
  switch (f) {
    case ST30_FMT_PCM16:
      a.encoding = "L16", a.bit_depth = 16;
      break;
    case ST30_FMT_PCM24:
      a.encoding = "L24", a.bit_depth = 24;
      break;
    default: /* PCM8 is outside ST 2110-30; AM824 (-31) is not mapped */
      throw model_error("st30 fmt " + std::to_string((int)f) + " not supported");
  }
  switch (s) {
    case ST30_SAMPLING_48K:
      a.sample_rate = 48000;
      break;
    case ST30_SAMPLING_96K:
      a.sample_rate = 96000;
      break;
    case ST31_SAMPLING_44K:
      a.sample_rate = 44100;
      break;
    default:
      throw model_error("unsupported st30 sampling");
  }
  switch (p) {
    case ST30_PTIME_1MS:
      a.ptime_ms = 1;
      break;
    case ST30_PTIME_125US:
      a.ptime_ms = 0.125;
      break;
    case ST30_PTIME_250US:
      a.ptime_ms = 0.25;
      break;
    case ST30_PTIME_333US:
      a.ptime_ms = 0.333;
      break;
    case ST30_PTIME_4MS:
      a.ptime_ms = 4;
      break;
    case ST31_PTIME_80US:
      a.ptime_ms = 0.08;
      break;
    default:
      throw model_error("unsupported st30 ptime");
  }
  a.channels = channels;
}

static void common(res_desc& d, kind k, const char* ops_name, const char* name) {
  d.k = k;
  const char* n = name && name[0] ? name : ops_name;
  if (!n || !n[0]) throw model_error("session needs meta->name or ops->name");
  d.name = n;
  d.label = n;
  d.group = n;
}

static void tx_legs(res_desc& d, const st_tx_port& p, port_ip_fn ip, void* ctx) {
  if (p.num_port < 1 || p.num_port > MTL_SESSION_PORT_MAX)
    throw model_error("bad num_port");
  for (int i = 0; i < p.num_port; i++) {
    leg l;
    l.port_name = p.port[i];
    l.iface_ip = ip(ctx, p.port[i]);
    l.dst_ip = ip_str(p.dip_addr[i]);
    /* udp_port 0 makes MTL pick 10000 + idx * 2 and udp_src_port 0 makes the source port
     * follow every new destination port (tv_init_ports, tv_update_dst,
     * tx_audio_session_attach, tx_audio_session_update_dst): either would make the
     * source_port constraint lie */
    if (!p.udp_port[i] || !p.udp_src_port[i])
      throw model_error("leg " + std::to_string(i) +
                        ": udp_port and udp_src_port must be non-zero");
    l.dst_port = p.udp_port[i];
    l.src_port = p.udp_src_port[i];
    d.legs.push_back(l);
  }
  d.payload_type = p.payload_type;
}

static void rx_legs(res_desc& d, const st_rx_port& p, port_ip_fn ip, void* ctx) {
  if (p.num_port < 1 || p.num_port > MTL_SESSION_PORT_MAX)
    throw model_error("bad num_port");
  for (int i = 0; i < p.num_port; i++) {
    leg l;
    l.port_name = p.port[i];
    l.iface_ip = ip(ctx, p.port[i]);
    l.rx_ip = ip_str(p.ip_addr[i]);
    if (!ip_zero(p.mcast_sip_addr[i])) l.ssm_ip = ip_str(p.mcast_sip_addr[i]);
    l.rx_port = p.udp_port[i];
    d.legs.push_back(l);
  }
  d.payload_type = p.payload_type;
  d.ssrc = p.ssrc;
}

/* MTL counts fields for interlaced sessions: one epoch is one field and the JPEG XS frat
 * halves it (tv_init_pkt, tv_init_st22_boxes). IS-04 grain_rate and the SDP
 * exactframerate are frame rates. */
static nmos::rational video_rate(enum st_fps f, bool interlaced) {
  const auto r = fps_rate(f);
  return interlaced ? nmos::rational(r.numerator(), r.denominator() * 2) : r;
}

res_desc desc_from_st20p_tx(const st20p_tx_ops* ops, const char* name, port_ip_fn ip,
                            void* ctx) {
  res_desc d;
  common(d, kind::st20p_tx, ops->name, name);
  d.role = "Video";
  tx_legs(d, ops->port, ip, ctx);
  /* payload_type 0: MTL sends ST_RVRTP_PAYLOAD_TYPE_RAW_VIDEO (tv_init_rtp_hdr) */
  if (!d.payload_type) d.payload_type = 112;
  d.video.width = ops->width;
  d.video.height = ops->height;
  d.video.rate = video_rate(ops->fps, ops->interlaced);
  d.video.interlaced = ops->interlaced;
  st20_fmt_to(ops->transport_fmt, d.video);
  d.video.tp = pacing_tp(ops->transport_pacing);
  d.video.packing = ops->transport_packing == ST20_PACKING_BPM ? "2110BPM" : "2110GPM";
  return d;
}

res_desc desc_from_st20p_rx(const st20p_rx_ops* ops, const char* name, port_ip_fn ip,
                            void* ctx) {
  res_desc d;
  common(d, kind::st20p_rx, ops->name, name);
  d.role = "Video";
  rx_legs(d, ops->port, ip, ctx);
  d.video.width = ops->width;
  d.video.height = ops->height;
  d.video.rate = video_rate(ops->fps, ops->interlaced);
  d.video.interlaced = ops->interlaced;
  st20_fmt_to(ops->transport_fmt, d.video);
  return d;
}

res_desc desc_from_st30p_tx(const st30p_tx_ops* ops, const char* name, port_ip_fn ip,
                            void* ctx) {
  res_desc d;
  common(d, kind::st30p_tx, ops->name, name);
  d.role = "Audio";
  tx_legs(d, ops->port, ip, ctx);
  /* payload_type 0: MTL sends ST_RARTP_PAYLOAD_TYPE_PCM_AUDIO
   * (tx_audio_session_init_hdr_ip) */
  if (!d.payload_type) d.payload_type = 111;
  audio_fmt_to(ops->fmt, ops->sampling, ops->ptime, ops->channel, d.audio);
  return d;
}

res_desc desc_from_st30p_rx(const st30p_rx_ops* ops, const char* name, port_ip_fn ip,
                            void* ctx) {
  res_desc d;
  common(d, kind::st30p_rx, ops->name, name);
  d.role = "Audio";
  rx_legs(d, ops->port, ip, ctx);
  audio_fmt_to(ops->fmt, ops->sampling, ops->ptime, ops->channel, d.audio);
  return d;
}

static int to_ip(const std::string& s, uint8_t out[MTL_IP_ADDR_LEN]) {
  if (s.empty()) return 0;
  return 1 == inet_pton(AF_INET, s.c_str(), out) ? 0 : -EINVAL;
}

int to_dest_info(const tx_plan& p, st_tx_dest_info* dst) {
  memset(dst, 0, sizeof(*dst));
  for (int i = 0; i < p.legs && i < MTL_SESSION_PORT_MAX; i++) {
    if (!p.leg_on[i]) {
      dst->mute[i] = true;
      continue;
    }
    if (to_ip(p.dst_ip[i], dst->dip_addr[i]) < 0) return -EINVAL;
    dst->udp_port[i] = p.dst_port[i];
  }
  return 0;
}

int to_source_info(const rx_plan& p, st_rx_source_info* src) {
  memset(src, 0, sizeof(*src));
  for (int i = 0; i < p.legs && i < MTL_SESSION_PORT_MAX; i++) {
    if (!p.leg_on[i]) {
      src->detach[i] = true;
      continue;
    }
    if (to_ip(p.ip[i], src->ip_addr[i]) < 0) return -EINVAL;
    if (to_ip(p.ssm[i], src->mcast_sip_addr[i]) < 0) return -EINVAL;
    src->udp_port[i] = p.port[i];
  }
  return 0;
}

}  // namespace mtl_nmos
