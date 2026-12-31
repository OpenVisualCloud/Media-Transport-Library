/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* The configuration of mtl_session.h: the defaults, and one sentence for each mistake. */

#include "../../mt_util.h"
#include "../st_convert.h"
#include "../st_fmt.h"
#include "st_session.h"

#define SESSION_DELAY_MAX_NS (MTL_NS_PER_S / 2)
#define SESSION_UDP_PORT (20000)
#define SESSION_TX_PAYLOAD_TYPE (96)
#define SESSION_FRAME_COUNT (3)
#define SESSION_ARP_NS (5 * MTL_NS_PER_S)
/* ST40_MAX_META packets of 255 bytes fit, in whole pages */
#define SESSION_ANC_SIZE (8192)
/* A line has 15 bits for its number and its bytes on the network. */
#define SESSION_PICTURE_MAX (INT16_MAX)
/* The sessions below have 32 bits for the bytes of a frame, and some have a sign. */
#define SESSION_FRAME_BYTES_MAX (INT32_MAX)

/* ---- the names of the old API ---- */

enum st_fps st_session_fps(struct mtl_rate rate) {
  static const struct {
    enum st_fps fps;
    struct mtl_rate rate;
  } all[] = {
      {ST_FPS_P59_94, {60000, 1001}},
      {ST_FPS_P50, {50, 1}},
      {ST_FPS_P29_97, {30000, 1001}},
      {ST_FPS_P25, {25, 1}},
      {ST_FPS_P119_88, {120000, 1001}},
      {ST_FPS_P120, {120, 1}},
      {ST_FPS_P100, {100, 1}},
      {ST_FPS_P60, {60, 1}},
      {ST_FPS_P30, {30, 1}},
      {ST_FPS_P24, {24, 1}},
      {ST_FPS_P23_98, {24000, 1001}},
  };

  for (size_t i = 0; rate.den && i < RTE_DIM(all); i++)
    if ((uint64_t)rate.num * all[i].rate.den == (uint64_t)all[i].rate.num * rate.den)
      return all[i].fps;
  return ST_FPS_MAX;
}

enum st30_fmt st_session_audio_fmt(const struct mtl_session_audio* a) {
  switch (a->fmt) {
    case MTL_AUDIO_PCM24:
      return ST30_FMT_PCM24;
    case MTL_AUDIO_PCM16:
      return ST30_FMT_PCM16;
    case MTL_AUDIO_AM824:
      return ST31_FMT_AM824;
    case MTL_AUDIO_PCM8:
      return ST30_FMT_PCM8;
  }
  return ST30_FMT_MAX;
}

enum st30_sampling st_session_sampling(const struct mtl_session_audio* a) {
  if (a->sample_rate == 48000) return ST30_SAMPLING_48K;
  if (a->sample_rate == 96000) return ST30_SAMPLING_96K;
  return a->sample_rate == 44100 ? ST31_SAMPLING_44K : ST30_SAMPLING_MAX;
}

enum st30_ptime st_session_ptime(const struct mtl_session_audio* a) {
  static const enum st30_ptime all[] = {ST30_PTIME_1MS,   ST30_PTIME_125US,
                                        ST30_PTIME_250US, ST30_PTIME_333US,
                                        ST30_PTIME_4MS,   ST31_PTIME_80US};
  static const enum st30_ptime of_44k[] = {ST31_PTIME_1_09MS, ST31_PTIME_0_14MS,
                                           ST31_PTIME_0_09MS};
  enum st30_sampling sampling = st_session_sampling(a);
  bool is_44k = sampling == ST31_SAMPLING_44K;
  const enum st30_ptime* p = is_44k ? of_44k : all;

  for (size_t i = 0; i < (is_44k ? RTE_DIM(of_44k) : RTE_DIM(all)); i++)
    if ((uint32_t)st30_get_sample_num(p[i], sampling) == a->packet_samples) return p[i];
  return ST30_PTIME_MAX;
}

/* ---- sizes ---- */

size_t st_session_buffer_size(const struct mtl_session_config* c) {
  const struct mtl_session_video* v = &c->video;

  switch (c->media) {
    case MTL_SESSION_AUDIO:
      return (size_t)c->audio.frame_samples * c->audio.channels *
             st30_get_sample_size(st_session_audio_fmt(&c->audio));
    case MTL_SESSION_ANC:
      return c->anc.max_size;
    default:
      break;
  }
  if (st_frame_fmt_is_codestream(v->frame_fmt)) return c->codec.codestream_size;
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

static int session_check_rate(struct mtl_rate fps, bool interlaced, const char* field) {
  if (st_session_fps(fps) == ST_FPS_MAX) {
    struct mtl_rate near = mtl_rate_nearest(fps.den ? (double)fps.num / fps.den : 0);
    char hint[48] = "";
    if (near.num)
      snprintf(hint, sizeof(hint), ", do you mean %u/%u?", near.num, near.den);
    return SESSION_BAD(
        "%s is %u/%u: it is 24, 25, 30, 50, 60, 100 or 120 over 1, or 24000, 30000, "
        "60000 "
        "or 120000 over 1001%s",
        field, fps.num, fps.den, hint);
  }
  /* no format has fewer: so it is the rate of the pictures */
  if (interlaced && fps.num < 48 * (uint64_t)fps.den)
    return SESSION_BAD("%s is %u/%u: interlaced counts fields: 1080i50 is 50/1", field,
                       fps.num, fps.den);
  return 0;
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
  int ret = session_check_rate(v->fps, v->interlaced, "video.fps");
  if (ret < 0) return ret;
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

int st_session_check_conversion(const struct mtl_session_config* c) {
  const struct mtl_session_video* v = &c->video;
  char list[256] = "";
  size_t n = 0;

  if (c->media != MTL_SESSION_VIDEO) return 0;
  enum st_frame_fmt wire = st_frame_fmt_from_transport(v->wire_fmt);
  for (enum st_frame_fmt fmt = 0; fmt < ST_FRAME_FMT_MAX; fmt++) {
    bool tx = c->dir == MTL_SESSION_TX;
    if (fmt != wire && !st_frame_converts(tx ? fmt : wire, tx ? wire : fmt)) continue;
    if (fmt == v->frame_fmt) return 0;
    if (n < sizeof(list))
      n += snprintf(list + n, sizeof(list) - n, "%s%s", n ? ", " : "",
                    st_frame_fmt_name(fmt));
  }
  return mt_set_last_error(
      -ENOTSUP, "video.frame_fmt is %s: with video.wire_fmt %s a %s has %s",
      st_frame_fmt_name(v->frame_fmt), st20_fmt_name(v->wire_fmt),
      c->dir == MTL_SESSION_TX ? "sender" : "receiver", list[0] ? list : "none");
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

static int session_check_audio(struct mtl_session_config* c) {
  const size_t most = ST_PKT_MAX_ETHER_BYTES - sizeof(struct st_rfc3550_audio_hdr);
  struct mtl_session_audio* a = &c->audio;

  if (st_session_audio_fmt(a) == ST30_FMT_MAX)
    return SESSION_BAD(
        "audio.fmt is %d: set it to what the other side has, usually MTL_AUDIO_PCM24 or "
        "MTL_AUDIO_PCM16",
        (int)a->fmt);
  if (!a->sample_rate) a->sample_rate = 48000;
  if (st_session_sampling(a) == ST30_SAMPLING_MAX)
    return SESSION_BAD("audio.sample_rate is %u: it is 48000, 96000 or 44100",
                       a->sample_rate);
  if (!a->packet_samples) a->packet_samples = a->sample_rate == 96000 ? 96 : 48;
  if (st_session_ptime(a) == ST30_PTIME_MAX)
    return SESSION_BAD("audio.packet_samples is %u: with %u Hz it is %s",
                       a->packet_samples, a->sample_rate,
                       a->sample_rate == 48000   ? "48, 6, 12, 16, 4 or 192"
                       : a->sample_rate == 96000 ? "96, 12, 24, 32, 8 or 384"
                                                 : "48, 6 or 4");
  if (!a->channels) return SESSION_BAD("audio.channels is 0");

  size_t sample = st30_get_sample_size(st_session_audio_fmt(a));
  if (a->channels > most || a->channels * sample * a->packet_samples > most)
    return SESSION_BAD(
        "audio.channels is %u: a packet has room for %zu with this format and packet "
        "time",
        a->channels, most / (sample * a->packet_samples));
  if (!a->frame_samples) {
    uint32_t pkts = a->sample_rate / 100 / a->packet_samples;
    a->frame_samples = RTE_MAX(pkts, 1U) * a->packet_samples;
  }
  if (a->frame_samples % a->packet_samples)
    return SESSION_BAD(
        "audio.frame_samples is %u: it is a multiple of the %u samples of a packet",
        a->frame_samples, a->packet_samples);
  if (a->frame_samples > SESSION_FRAME_BYTES_MAX / (a->channels * sample))
    return SESSION_BAD("audio.frame_samples is %u: this is too long", a->frame_samples);
  return 0;
}

static int session_check_anc(struct mtl_session_config* c) {
  const struct mtl_rate* fps = &c->anc.fps;
  bool none = c->dir == MTL_SESSION_RX && !fps->num && !fps->den;
  int ret = none ? 0 : session_check_rate(*fps, c->anc.interlaced, "anc.fps");
  if (ret < 0) return ret;
  if (!c->anc.max_size) c->anc.max_size = SESSION_ANC_SIZE;
  if (c->anc.max_size > UINT16_MAX)
    return SESSION_BAD("anc.max_size is %u: it is at most %d", c->anc.max_size,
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
#define SESSION_OF_NONE (0)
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
    {SESSION_FIELD(delay_ns), SESSION_OF_TX},
    {SESSION_FIELD(arp_timeout_ns), SESSION_OF_TX},
    {SESSION_FIELD(frame_count), SESSION_OF_ALL},
    {SESSION_FIELD(wake_fd), SESSION_OF_ALL},
    {SESSION_FIELD(video.width), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_FIELD(video.height), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_FIELD(video.fps), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_FIELD(video.interlaced), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_FIELD(video.frame_fmt), SESSION_OF_VIDEO | SESSION_OF_COMPRESSED},
    {SESSION_ENUM(video.wire_fmt, ST20_FMT_MAX, st20_fmt), SESSION_OF_VIDEO},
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
    {SESSION_FIELD(audio.fmt), SESSION_OF_AUDIO},
    {SESSION_FIELD(audio.channels), SESSION_OF_AUDIO},
    {SESSION_FIELD(audio.sample_rate), SESSION_OF_AUDIO},
    {SESSION_FIELD(audio.packet_samples), SESSION_OF_AUDIO},
    {SESSION_FIELD(audio.frame_samples), SESSION_OF_AUDIO},
    {SESSION_FIELD(anc.fps), SESSION_OF_ANC},
    {SESSION_FIELD(anc.interlaced), SESSION_OF_ANC},
    {SESSION_FIELD(anc.max_size), SESSION_OF_ANC},
    /* for later versions */
    {SESSION_FIELD(leg[0].reserved), SESSION_OF_NONE},
    {SESSION_FIELD(leg[1].reserved), SESSION_OF_NONE},
    {SESSION_FIELD(video.reserved), SESSION_OF_NONE},
    {SESSION_FIELD(codec.reserved), SESSION_OF_NONE},
    {SESSION_FIELD(audio.reserved), SESSION_OF_NONE},
    {SESSION_FIELD(anc.reserved), SESSION_OF_NONE},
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

/* NULL is "", and too long stays too long: a field of size takes it with its 0. */
static int session_copy_text(char* to, size_t size, const char** text, int leg,
                             const char* field) {
  const char* from = *text ? *text : "";

  if (strlen(from) >= size)
    return SESSION_BAD("leg[%d].%s is \"%.64s\": this is too long", leg, field, from);
  memcpy(to, from, strlen(from) + 1);
  *text = to;
  return 0;
}

static int session_copy_legs(struct st_session_config* s) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    struct mtl_session_leg* leg = &s->c.leg[i];
    int ret = session_copy_text(s->ip[i], sizeof(s->ip[i]), &leg->ip, i, "ip");
    if (!ret)
      ret = session_copy_text(s->source_ip[i], sizeof(s->source_ip[i]), &leg->source_ip,
                              i, "source_ip");
    if (!ret)
      ret = session_copy_text(s->port[i], sizeof(s->port[i]), &leg->port, i, "port");
    if (ret < 0) return ret;
  }
  return 0;
}

void st_session_copy_config(struct st_session_config* to,
                            const struct st_session_config* from) {
  *to = *from;
  to->c.name = to->name;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    to->c.leg[i].ip = to->ip[i];
    to->c.leg[i].source_ip = to->source_ip[i];
    to->c.leg[i].port = to->port[i];
  }
}

static int session_check_ip(const char* text, int leg, const char* field) {
  uint8_t ip[MTL_IP_ADDR_LEN];

  if (inet_pton(AF_INET, text, ip) != 1 || mt_ip_addr_check(ip) < 0)
    return SESSION_BAD(
        "leg[%d].%s is \"%s\": it is an IPv4 address, for example "
        "239.168.85.20",
        leg, field, text);
  return 0;
}

/* The port of a leg: the one that it names, or the one at its place. */
static int session_check_port(struct mtl_main_impl* impl, struct st_session_config* s,
                              int i) {
  const struct mtl_init_params* p = mt_get_user_params(impl);
  char list[256] = "";
  size_t n = 0;

  if (!s->port[i][0]) {
    if (i >= p->num_ports)
      return SESSION_BAD(
          "leg[%d].ip is \"%s\", but MTL has only one port open, and each leg needs its "
          "own",
          i, s->ip[i]);
    snprintf(s->port[i], sizeof(s->port[i]), "%s", p->port[i]);
    return 0;
  }
  for (int j = 0; j < p->num_ports; j++) {
    if (!strncmp(s->port[i], p->port[j], MTL_PORT_MAX_LEN)) return 0;
    if (n < sizeof(list))
      n += snprintf(list + n, sizeof(list) - n, "%s%s", j ? ", " : "", p->port[j]);
  }
  return SESSION_BAD("leg[%d].port is \"%s\": MTL has %s", i, s->port[i], list);
}

static int session_check_legs(struct mtl_main_impl* impl, struct st_session_config* s) {
  struct mtl_session_config* c = &s->c;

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
    ret = session_check_port(impl, s, i);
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

/* The program can be older or newer than this MTL: what one of both does not know is 0.
 */
static int session_copy_known(struct mtl_session_config* c,
                              const struct mtl_session_config* config) {
  const char* from = (const char*)config;
  size_t size = config->size;

  if (size < SESSION_CONFIG_SIZE_MIN || size > SESSION_SIZE_MAX)
    return SESSION_BAD(
        "size is %zu, but sizeof(struct mtl_session_config) is %zu: start with "
        "mtl_session_config_of()",
        size, sizeof(*c));
  for (size_t i = sizeof(*c); i < size; i++)
    if (from[i])
      return mt_set_last_error(-ENOTSUP,
                               "The program was built for a newer MTL, and uses a "
                               "setting that this one does not know");
  memset(c, 0, sizeof(*c));
  memcpy(c, from, RTE_MIN(size, sizeof(*c)));
  c->size = sizeof(*c);
  return 0;
}

int st_session_read_config(struct mtl_main_impl* impl,
                           const struct mtl_session_config* config,
                           struct st_session_config* s) {
  struct mtl_session_config* c = &s->c;
  int ret;

  if (!config) return SESSION_BAD("config is NULL");
  memset(s, 0, sizeof(*s));
  ret = session_copy_known(c, config);
  if (ret < 0) return ret;
  snprintf(s->name, sizeof(s->name), "%s", c->name ? c->name : "");
  c->name = s->name;
  ret = session_copy_legs(s);
  if (ret < 0) return ret;

  if (c->dir != MTL_SESSION_TX && c->dir != MTL_SESSION_RX)
    return SESSION_BAD("dir is %d: it is MTL_SESSION_TX or MTL_SESSION_RX", (int)c->dir);
  if (c->media < MTL_SESSION_VIDEO || c->media > MTL_SESSION_ANC)
    return SESSION_BAD("media is %d: it is a value of enum mtl_session_media",
                       (int)c->media);
  ret = session_check_fields(c);
  if (ret < 0) return ret;
  ret = session_check_flags(c);
  if (ret < 0) return ret;
  ret = session_check_legs(impl, s);
  if (ret < 0) return ret;
  if (c->payload_type > 127)
    return SESSION_BAD("payload_type is %u: it is 1 to 127", c->payload_type);
  if (!c->payload_type && c->dir == MTL_SESSION_TX)
    c->payload_type = SESSION_TX_PAYLOAD_TYPE;
  if (!c->arp_timeout_ns) c->arp_timeout_ns = SESSION_ARP_NS;
  if (c->arp_timeout_ns < MTL_MS(1))
    return SESSION_BAD("arp_timeout_ns is %" PRIu64 ": the unit is ns, for ms MTL_MS()",
                       c->arp_timeout_ns);
  if (c->delay_ns && c->delay_ns < 1000)
    return SESSION_BAD("delay_ns is %" PRIu64
                       ": this looks like ms, and the unit is ns: MTL_MS()",
                       c->delay_ns);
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
