/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* The configuration of mtl_session.h: the defaults, and one sentence for each mistake. */

#include "../../mt_util.h"
#include "../st_fmt.h"
#include "st_session.h"

#define SESSION_DELAY_MAX_NS (ST_NS_PER_S / 2)
#define SESSION_UDP_PORT (20000)
#define SESSION_TX_PAYLOAD_TYPE (96)
#define SESSION_FRAME_COUNT (3)
/* ST40_MAX_META packets of 255 bytes fit, in whole pages */
#define SESSION_ANC_SIZE (8192)
/* A line has 15 bits for its number and its bytes on the network. */
#define SESSION_PICTURE_MAX (INT16_MAX)
/* The sessions below have 32 bits for the bytes of a frame, and some have a sign. */
#define SESSION_FRAME_BYTES_MAX (INT32_MAX)

/* ---- sizes ---- */

static size_t session_padded_size(const struct mtl_session_video* v) {
  return v->linesize * (v->interlaced ? v->height / 2 : v->height);
}

size_t st_session_buffer_size(const struct mtl_session_config* c) {
  const struct mtl_session_video* v = &c->video;

  switch (c->media) {
    case MTL_SESSION_AUDIO:
      return (size_t)c->audio.frame_samples * c->audio.channels *
             st30_get_sample_size(c->audio.fmt);
    case MTL_SESSION_ANC:
      return c->anc.max_size;
    default:
      break;
  }
  if (st_frame_fmt_is_codestream(v->frame_fmt)) return c->codec.codestream_size;
  if (v->linesize) return session_padded_size(v);
  return st_frame_size(v->frame_fmt, v->width, v->height, v->interlaced);
}

/* ---- each media ---- */

/* The timing parser finds out the format first, and nothing arrives if it cannot. */
static int session_check_timing_parser(const struct mtl_session_video* v) {
  static const uint32_t size[][2] = {
      {640, 480}, {1280, 720}, {1920, 1080}, {3840, 2160}, {7680, 4320}};
  size_t i = 0;

  while (i < RTE_DIM(size) && (v->width != size[i][0] || v->height != size[i][1])) i++;
  if (i == RTE_DIM(size))
    return mt_set_last_error(-ENOTSUP,
                             "video is %ux%u: TIMING_PARSER needs 640x480, 1280x720, "
                             "1920x1080, 3840x2160 or 7680x4320",
                             v->width, v->height);
  return 0;
}

/* The pixels that share their colors: a line has no part of such a group. */
static uint32_t session_width_step(const struct mtl_session_config* c) {
  const struct mtl_session_video* v = &c->video;
  struct st20_pgroup group = {0};
  uint32_t step = 1;

  if (st_frame_fmt_is_codestream(v->frame_fmt)) return 1;
  if (v->frame_fmt == ST_FRAME_FMT_V210)
    step = 6;
  else if (v->frame_fmt == ST_FRAME_FMT_YUV444RFC4175PG4BE10 ||
           v->frame_fmt == ST_FRAME_FMT_RGBRFC4175PG4BE10 ||
           st_frame_fmt_get_sampling(v->frame_fmt) == ST_FRAME_SAMPLING_420)
    step = 4;
  else if (v->frame_fmt == ST_FRAME_FMT_YUV444RFC4175PG2BE12 ||
           v->frame_fmt == ST_FRAME_FMT_RGBRFC4175PG2BE12 ||
           st_frame_fmt_get_sampling(v->frame_fmt) == ST_FRAME_SAMPLING_422)
    step = 2;
  if (c->media != MTL_SESSION_VIDEO || st20_get_pgroup(v->wire_fmt, &group) < 0)
    return step;
  uint32_t both = step;
  while (both % group.coverage) both += step;
  return both;
}

/* What pixels and codestreams have in common. */
static int session_check_picture(const struct mtl_session_config* c) {
  const struct mtl_session_video* v = &c->video;
  uint32_t step = session_width_step(c);
  uint32_t lines = v->interlaced ? v->height / 2 : v->height;

  if (!v->width || !v->height)
    return SESSION_BAD("video.%s is 0", v->width ? "height" : "width");
  if (v->width > SESSION_PICTURE_MAX || v->height > SESSION_PICTURE_MAX)
    return SESSION_BAD("video.%s is %u: it is at most %d",
                       v->width > SESSION_PICTURE_MAX ? "width" : "height",
                       RTE_MAX(v->width, v->height), SESSION_PICTURE_MAX);
  if (v->interlaced && v->height % 2)
    return SESSION_BAD("video.height is %u: it is even if interlaced, with both fields",
                       v->height);
  if (v->width % step)
    return SESSION_BAD("video.width is %u: with these formats it is a multiple of %u",
                       v->width, step);
  if (lines % 2 && st_frame_fmt_get_sampling(v->frame_fmt) == ST_FRAME_SAMPLING_420)
    return SESSION_BAD(
        "video.height is %u: with 4:2:0 it is a multiple of %d, as two lines share their "
        "colors",
        v->height, v->interlaced ? 4 : 2);
  if ((uint32_t)v->frame_fmt >= ST_FRAME_FMT_MAX ||
      (!st_frame_fmt_is_codestream(v->frame_fmt) &&
       !st_frame_size(v->frame_fmt, v->width, v->height, v->interlaced)))
    return SESSION_BAD(
        "video.frame_fmt is %d: it is a value of enum st_frame_fmt, and "
        "%ux%u must fit it",
        (int)v->frame_fmt, v->width, v->height);
  if (!st_frame_fmt_is_codestream(v->frame_fmt) &&
      st_frame_size(v->frame_fmt, v->width, v->height, false) > SESSION_FRAME_BYTES_MAX)
    return SESSION_BAD("video: a frame of %ux%u is too large", v->width, v->height);
  return 0;
}

static int session_check_video(const struct mtl_session_config* c) {
  const struct mtl_session_video* v = &c->video;
  int ret = session_check_picture(c);

  if (ret < 0) return ret;
  if (st_frame_fmt_is_codestream(v->frame_fmt))
    return SESSION_BAD("video.frame_fmt is %s: that is for COMPRESSED",
                       st_frame_fmt_name(v->frame_fmt));
  /* the program knows what is in these, and MTL only how many bytes */
  if ((v->frame_fmt == ST_FRAME_FMT_YUV420CUSTOM8 &&
       v->wire_fmt != ST20_FMT_YUV_420_8BIT) ||
      (v->frame_fmt == ST_FRAME_FMT_YUV422CUSTOM8 &&
       v->wire_fmt != ST20_FMT_YUV_422_8BIT))
    return SESSION_BAD(
        "video.wire_fmt is %s, but video.frame_fmt %s needs ST20_FMT_%s",
        st20_fmt_name(v->wire_fmt), st_frame_fmt_name(v->frame_fmt),
        v->frame_fmt == ST_FRAME_FMT_YUV420CUSTOM8 ? "YUV_420_8BIT" : "YUV_422_8BIT");
  /* the session below multiplies in 32 bits */
  struct st20_pgroup group = {0};
  if (st20_get_pgroup(v->wire_fmt, &group) < 0 ||
      (uint64_t)v->width * v->height * group.size > UINT32_MAX)
    return SESSION_BAD("video: a frame of %ux%u is too large", v->width, v->height);
  if (v->linesize) {
    if (!st_frame_fmt_equal_transport(v->frame_fmt, v->wire_fmt) ||
        st_frame_fmt_planes(v->frame_fmt) > 1)
      return mt_set_last_error(
          -ENOTSUP,
          "video.linesize is %zu: it must be 0 if frame_fmt and wire_fmt differ, or if "
          "the frame has planes",
          v->linesize);
    size_t least = st_frame_least_linesize(v->frame_fmt, v->width, 0);
    if (v->linesize < least)
      return SESSION_BAD("video.linesize is %zu: a line has %zu bytes", v->linesize,
                         least);
    /* a longer packet has parts of three lines, and the third would go into the gap */
    if (v->linesize > least && least < MTL_PKT_MAX_RTP_BYTES &&
        v->packing != ST20_PACKING_GPM_SL)
      return mt_set_last_error(-ENOTSUP,
                               "video.linesize is %zu: a gap needs lines of at least %d "
                               "bytes, and these have %zu",
                               v->linesize, MTL_PKT_MAX_RTP_BYTES, least);
    if (v->linesize > SESSION_FRAME_BYTES_MAX / v->height)
      return SESSION_BAD("video.linesize is %zu: a frame has at most %d bytes",
                         v->linesize, SESSION_FRAME_BYTES_MAX);
  }
  if (v->pacing == ST21_PACING_LINEAR)
    return mt_set_last_error(-ENOTSUP, "video.pacing is linear: MTL has narrow and wide");
  if (c->flags & MTL_SESSION_FLAG_TIMING_PARSER) return session_check_timing_parser(v);
  return 0;
}

static int session_check_compressed(const struct mtl_session_config* c) {
  const struct mtl_session_video* v = &c->video;
  const struct mtl_session_codec* k = &c->codec;
  bool codestream = st_frame_fmt_is_codestream(v->frame_fmt);
  int ret = session_check_picture(c);

  if (ret < 0) return ret;
  if (codestream && v->frame_fmt != st_codec_codestream_fmt(k->codec))
    return SESSION_BAD("video.frame_fmt is %s, which is not that of codec.codec",
                       st_frame_fmt_name(v->frame_fmt));
  if (codestream && (k->quality || k->threads))
    return SESSION_BAD(
        "codec.%s is for a codec plugin, but with video.frame_fmt %s the program has the "
        "codec",
        k->quality ? "quality" : "threads", st_frame_fmt_name(v->frame_fmt));
  if (!k->codestream_size && (codestream || c->dir == MTL_SESSION_TX))
    return SESSION_BAD(
        "codec.codestream_size is 0: it is the most that a frame can have");
  if (k->codestream_size > SESSION_FRAME_BYTES_MAX)
    return SESSION_BAD("codec.codestream_size is %zu: it is at most %d",
                       k->codestream_size, SESSION_FRAME_BYTES_MAX);
  return 0;
}

/* 44.1 kHz has other packet times than 48 and 96 kHz. */
static bool session_audio_ptime_fits(const struct mtl_session_audio* a) {
  bool is_44k = a->ptime >= ST31_PTIME_1_09MS && (uint32_t)a->ptime <= ST31_PTIME_0_09MS;
  return is_44k == (a->sampling == ST31_SAMPLING_44K);
}

static int session_check_audio(struct mtl_session_config* c) {
  const size_t most = ST_PKT_MAX_ETHER_BYTES - sizeof(struct st_rfc3550_audio_hdr);
  struct mtl_session_audio* a = &c->audio;

  if (!session_audio_ptime_fits(a))
    return SESSION_BAD(
        "audio.ptime is %d, which does not fit audio.sampling: 44.1 kHz needs "
        "ST31_PTIME_1_09MS, _0_14MS or _0_09MS, and only 44.1 kHz has them",
        (int)a->ptime);
  if (!a->channels) return SESSION_BAD("audio.channels is 0");

  size_t sample = st30_get_sample_size(a->fmt);
  uint32_t pkt_samples = st30_get_sample_num(a->ptime, a->sampling);
  if (a->channels * sample * pkt_samples > most)
    return SESSION_BAD(
        "audio.channels is %u: a packet has room for %zu with this format and packet "
        "time",
        a->channels, most / (sample * pkt_samples));
  if (!a->frame_samples) {
    uint32_t pkts = st30_get_sample_rate(a->sampling) / 100 / pkt_samples;
    a->frame_samples = RTE_MAX(pkts, 1U) * pkt_samples;
  }
  if (a->frame_samples % pkt_samples)
    return SESSION_BAD(
        "audio.frame_samples is %u: it is a multiple of the %u samples of a packet",
        a->frame_samples, pkt_samples);
  if (a->frame_samples > SESSION_FRAME_BYTES_MAX / (a->channels * sample))
    return SESSION_BAD("audio.frame_samples is %u: this is too long", a->frame_samples);
  return 0;
}

static int session_check_anc(struct mtl_session_config* c) {
  if (!c->anc.max_size) c->anc.max_size = SESSION_ANC_SIZE;
  if (c->anc.max_size > UINT16_MAX)
    return SESSION_BAD("anc.max_size is %zu: it is at most %d", c->anc.max_size,
                       UINT16_MAX);
  return 0;
}

/* ---- all media ---- */

/* A bit for each media and direction, the direction is 1 or 2 */
#define SESSION_OF(media, dir) ((uint32_t)(dir) << (2 * (media)))
#define SESSION_OF_BOTH(media) (3u << (2 * (media)))
#define SESSION_OF_VIDEO SESSION_OF_BOTH(MTL_SESSION_VIDEO)
#define SESSION_OF_COMPRESSED SESSION_OF_BOTH(MTL_SESSION_COMPRESSED)
#define SESSION_OF_AUDIO SESSION_OF_BOTH(MTL_SESSION_AUDIO)
#define SESSION_OF_ANC SESSION_OF_BOTH(MTL_SESSION_ANC)
#define SESSION_OF_ALL (UINT32_MAX)
#define SESSION_OF_TX (0x55555555u * MTL_SESSION_TX)

#define SESSION_AT(field) offsetof(struct mtl_session_config, field)
#define SESSION_SIZE(field) sizeof(((struct mtl_session_config*)NULL)->field)
#define SESSION_PLACE(field) #field, SESSION_AT(field), SESSION_SIZE(field)
#define SESSION_FIELD(field) SESSION_PLACE(field), 0, NULL
#define SESSION_ENUM(field, max, type) SESSION_PLACE(field), max, #type

/* Each field but size, name and leg[]. An update cannot change them, and a field that the
 * session does not use must be 0. */
static const struct session_field {
  const char* name;
  size_t offset;
  size_t size;
  uint32_t enum_max; /* of an enum: its values are smaller */
  const char* enum_name;
  uint32_t used_by;
} session_fields[] = {
    {SESSION_FIELD(dir), SESSION_OF_ALL},
    {SESSION_FIELD(media), SESSION_OF_ALL},
    {SESSION_FIELD(flags), SESSION_OF_ALL},
    {SESSION_FIELD(payload_type), SESSION_OF_ALL},
    {SESSION_FIELD(ssrc), SESSION_OF_ALL},
    {SESSION_FIELD(delay_ns), SESSION_OF_TX},
    {SESSION_FIELD(frame_count), SESSION_OF_ALL},
    {SESSION_FIELD(wake_fd), SESSION_OF_ALL},
    {SESSION_FIELD(video.width), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_FIELD(video.height), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_ENUM(video.fps, ST_FPS_MAX, st_fps),
     SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_FIELD(video.interlaced), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_FIELD(video.frame_fmt), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_ENUM(video.wire_fmt, ST20_FMT_MAX, st20_fmt), SESSION_OF_VIDEO},
    {SESSION_FIELD(video.linesize), SESSION_OF_VIDEO},
    {SESSION_ENUM(video.pacing, ST21_PACING_MAX, st21_pacing),
     SESSION_OF(MTL_SESSION_VIDEO, MTL_SESSION_TX)},
    {SESSION_ENUM(video.packing, ST20_PACKING_MAX, st20_packing),
     SESSION_OF(MTL_SESSION_VIDEO, MTL_SESSION_TX)},
    {SESSION_ENUM(codec.codec, ST22_CODEC_MAX, st22_codec), SESSION_OF_COMPRESSED},
    {SESSION_FIELD(codec.codestream_size), SESSION_OF_COMPRESSED},
    {SESSION_ENUM(codec.quality, ST22_QUALITY_MODE_MAX, st22_quality_mode),
     SESSION_OF(MTL_SESSION_COMPRESSED, MTL_SESSION_TX)},
    {SESSION_FIELD(codec.threads), SESSION_OF_COMPRESSED},
    {SESSION_FIELD(codec.no_boxes), SESSION_OF_COMPRESSED},
    {SESSION_ENUM(audio.fmt, ST30_FMT_MAX, st30_fmt), SESSION_OF_AUDIO},
    {SESSION_FIELD(audio.channels), SESSION_OF_AUDIO},
    {SESSION_ENUM(audio.sampling, ST30_SAMPLING_MAX, st30_sampling), SESSION_OF_AUDIO},
    {SESSION_ENUM(audio.ptime, ST30_PTIME_MAX, st30_ptime), SESSION_OF_AUDIO},
    {SESSION_FIELD(audio.frame_samples), SESSION_OF_AUDIO},
    /* RX does not need it, but 0 is a rate too: so it is no mistake to set it */
    {SESSION_ENUM(anc.fps, ST_FPS_MAX, st_fps), SESSION_OF_ANC},
    {SESSION_FIELD(anc.interlaced), SESSION_OF_ANC},
    {SESSION_FIELD(anc.max_size), SESSION_OF_ANC},
};

static int session_check_fields(const struct mtl_session_config* c) {
  static const char* const media[] = {
      [MTL_SESSION_VIDEO] = "a video",
      [MTL_SESSION_COMPRESSED] = "a compressed video",
      [MTL_SESSION_AUDIO] = "an audio",
      [MTL_SESSION_ANC] = "an ANC",
  };
  static const struct mtl_session_config none;

  for (size_t i = 0; i < RTE_DIM(session_fields); i++) {
    const struct session_field* f = &session_fields[i];
    const char* value = (const char*)c + f->offset;
    if (f->used_by & SESSION_OF(c->media, c->dir)) {
      uint32_t of_enum = 0;
      if (f->enum_max) memcpy(&of_enum, value, sizeof(of_enum));
      if (of_enum && of_enum >= f->enum_max)
        return SESSION_BAD("%s is %d: it is a value of enum %s", f->name, (int)of_enum,
                           f->enum_name);
      continue;
    }
    if (memcmp(value, (const char*)&none + f->offset, f->size))
      return SESSION_BAD("%s is set, but %s %s does not use it: it must be 0", f->name,
                         media[c->media],
                         c->dir == MTL_SESSION_TX ? "sender" : "receiver");
  }
  return 0;
}

static bool session_is_text(const char* text, size_t size) {
  return memchr(text, '\0', size) != NULL;
}

static int session_check_ip(const char* text, int leg, const char* field) {
  uint8_t ip[MTL_IP_ADDR_LEN];

  if (!session_is_text(text, MTL_IP_TEXT_LEN))
    return SESSION_BAD("leg[%d].%s has no 0 at its end", leg, field);
  if (inet_pton(AF_INET, text, ip) != 1 || mt_ip_addr_check(ip) < 0)
    return SESSION_BAD(
        "leg[%d].%s is \"%s\": it is an IPv4 address, for example "
        "239.168.85.20",
        leg, field, text);
  return 0;
}

/* The port of a leg: the one that it names, or the one at its place. */
static int session_check_port(struct mtl_main_impl* impl, struct mtl_session_leg* leg,
                              int i) {
  const struct mtl_init_params* p = mt_get_user_params(impl);
  char list[256] = "";
  size_t n = 0;

  if (!session_is_text(leg->port, sizeof(leg->port)))
    return SESSION_BAD("leg[%d].port has no 0 at its end", i);
  if (!leg->port[0]) {
    if (i >= p->num_ports)
      return SESSION_BAD(
          "leg[%d].ip is \"%s\", but MTL has only one port open, and each leg needs its "
          "own",
          i, leg->ip);
    snprintf(leg->port, sizeof(leg->port), "%s", p->port[i]);
    return 0;
  }
  for (int j = 0; j < p->num_ports; j++) {
    if (!strncmp(leg->port, p->port[j], MTL_PORT_MAX_LEN)) return 0;
    if (n < sizeof(list))
      n += snprintf(list + n, sizeof(list) - n, "%s%s", j ? ", " : "", p->port[j]);
  }
  return SESSION_BAD("leg[%d].port is \"%s\": MTL has %s", i, leg->port, list);
}

static int session_check_legs(struct mtl_main_impl* impl, struct mtl_session_config* c) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    struct mtl_session_leg* leg = &c->leg[i];
    int ret;

    if (!leg->ip[0]) {
      if (i == MTL_SESSION_PORT_P)
        return SESSION_BAD("leg[0].ip is empty: %s",
                           c->dir == MTL_SESSION_TX
                               ? "it is the address to send to"
                               : "it is the multicast group, or the sender");
      const char* set = leg->port[0]        ? "port"
                        : leg->udp_port     ? "udp_port"
                        : leg->source_ip[0] ? "source_ip"
                                            : NULL;
      if (set)
        return SESSION_BAD(
            "leg[1].%s is set, but leg[1].ip is empty: there is no such leg", set);
      continue;
    }
    ret = session_check_ip(leg->ip, i, "ip");
    if (ret < 0) return ret;
    if (leg->source_ip[0]) {
      if (c->dir == MTL_SESSION_TX)
        return SESSION_BAD("leg[%d].source_ip is for a receiver", i);
      ret = session_check_ip(leg->source_ip, i, "source_ip");
      if (ret < 0) return ret;
    }
    ret = session_check_port(impl, leg, i);
    if (ret < 0) return ret;
    if (!leg->udp_port) leg->udp_port = SESSION_UDP_PORT;
  }
  if (st_session_num_leg(c) == 1) return 0;

  const struct mtl_session_leg* leg = c->leg;
  uint8_t ip[2][MTL_IP_ADDR_LEN];
  if (!strncmp(leg[0].port, leg[1].port, MTL_PORT_MAX_LEN))
    return SESSION_BAD("leg[1].port is \"%s\" as for leg[0]: each leg needs its own",
                       leg[1].port);
  for (int i = 0; i < 2; i++) inet_pton(AF_INET, leg[i].ip, ip[i]);
  if (!memcmp(ip[0], ip[1], sizeof(ip[0])) &&
      (c->dir == MTL_SESSION_TX || !mt_is_multicast_ip(ip[0])))
    return SESSION_BAD("leg[1].ip is \"%s\" as for leg[0]: each leg needs its own",
                       leg[1].ip);
  return 0;
}

static int session_check_flags(const struct mtl_session_config* c) {
  const uint32_t of_rx = MTL_SESSION_FLAG_INCOMPLETE | MTL_SESSION_FLAG_TIMING_PARSER;
  const uint32_t of_video = MTL_SESSION_FLAG_TIMING_PARSER | MTL_SESSION_FLAG_RETRANSMIT;
  const uint32_t known = of_rx | of_video;
  uint32_t of_others = of_video;

  if (c->media == MTL_SESSION_VIDEO) of_others = 0;
  if (c->media == MTL_SESSION_COMPRESSED) of_others = MTL_SESSION_FLAG_TIMING_PARSER;

  if (c->flags & ~known)
    return mt_set_last_error(-ENOTSUP, "flags has 0x%x, which this MTL does not know",
                             c->flags & ~known);
  if (c->dir == MTL_SESSION_TX && (c->flags & of_rx))
    return SESSION_BAD("flags has 0x%x, which is for a receiver", c->flags & of_rx);
  if (c->flags & of_others)
    return SESSION_BAD("flags has 0x%x, which is for video", c->flags & of_others);
  return 0;
}

int st_session_read_config(struct mtl_main_impl* impl,
                           const struct mtl_session_config* config,
                           struct mtl_session_config* c) {
  int ret;

  if (!config) return SESSION_BAD("config is NULL");
  if (config->size != sizeof(*c))
    return SESSION_BAD(
        "size is %zu, but sizeof(struct mtl_session_config) is %zu in this MTL: set it, "
        "and build the program again with the header of this MTL",
        config->size, sizeof(*c));
  *c = *config;

  if (c->dir != MTL_SESSION_TX && c->dir != MTL_SESSION_RX)
    return SESSION_BAD("dir is %d: it is MTL_SESSION_TX or MTL_SESSION_RX", (int)c->dir);
  if (c->media < MTL_SESSION_VIDEO || c->media > MTL_SESSION_ANC)
    return SESSION_BAD("media is %d: it is a value of enum mtl_session_media",
                       (int)c->media);
  ret = session_check_fields(c);
  if (ret < 0) return ret;
  ret = session_check_flags(c);
  if (ret < 0) return ret;
  ret = session_check_legs(impl, c);
  if (ret < 0) return ret;
  if (c->payload_type > 127)
    return SESSION_BAD("payload_type is %u: it is 1 to 127", c->payload_type);
  if (!c->payload_type && c->dir == MTL_SESSION_TX)
    c->payload_type = SESSION_TX_PAYLOAD_TYPE;
  /* the session waits at most 1 s: half of it is for frames that are submitted early */
  if (c->delay_ns > SESSION_DELAY_MAX_NS && c->delay_ns != MTL_DELAY_ANY)
    return SESSION_BAD("delay_ns is %" PRIu64
                       ": it is at most 500000000, 0.5 s, or MTL_DELAY_ANY",
                       c->delay_ns);
  if (!c->frame_count) c->frame_count = SESSION_FRAME_COUNT;
  bool video = c->media == MTL_SESSION_VIDEO || c->media == MTL_SESSION_COMPRESSED;
  uint32_t most = video ? ST20_FB_MAX_COUNT : UINT16_MAX;
  if (c->frame_count < 2 || c->frame_count > most)
    return SESSION_BAD("frame_count is %u: %s 2 to %u", c->frame_count,
                       video ? "video has" : "audio and ANC have", most);

  switch (c->media) {
    case MTL_SESSION_VIDEO:
      return session_check_video(c);
    case MTL_SESSION_COMPRESSED:
      return session_check_compressed(c);
    case MTL_SESSION_AUDIO:
      return session_check_audio(c);
    case MTL_SESSION_ANC:
      return session_check_anc(c);
  }
  return -EINVAL; /* checked above */
}

const char* st_session_fixed_field(const struct mtl_session_config* a,
                                   const struct mtl_session_config* b) {
  if (st_session_num_leg(a) != st_session_num_leg(b)) return "the number of legs";
  if (strcmp(a->leg[0].port, b->leg[0].port)) return "leg[0].port";
  if (strcmp(a->leg[1].port, b->leg[1].port)) return "leg[1].port";
  for (size_t i = 0; i < RTE_DIM(session_fields); i++) {
    const struct session_field* f = &session_fields[i];
    if (memcmp((const char*)a + f->offset, (const char*)b + f->offset, f->size))
      return f->name;
  }
  return NULL;
}

bool st_session_same_legs(const struct mtl_session_config* a,
                          const struct mtl_session_config* b) {
  for (int i = 0; i < st_session_num_leg(a); i++)
    if (strcmp(a->leg[i].ip, b->leg[i].ip) || a->leg[i].udp_port != b->leg[i].udp_port ||
        strcmp(a->leg[i].source_ip, b->leg[i].source_ip))
      return false;
  return true;
}
