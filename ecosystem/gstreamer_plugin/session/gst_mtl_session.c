/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright(c) 2026 Intel Corporation
 */

/* The properties, the configuration they make, and the plugin. */

#include "gst_mtl_session.h"

#include <mtl/mtl_api.h>

GST_DEBUG_CATEGORY(gst_mtl_session_debug);

/* ---- properties ---- */

#define OF(dir, media) (1u << (2 * (MTL_SESSION_##media) + (MTL_SESSION_##dir)))
#define OF_TX (OF(TX, VIDEO) | OF(TX, AUDIO) | OF(TX, ANC))
#define OF_RX (OF(RX, VIDEO) | OF(RX, AUDIO) | OF(RX, ANC))

enum prop_kind { TEXT, UINT, BOOL, FPS, INPUT_FORMAT, OUTPUT_FORMAT };

static const struct prop {
  guint id;
  const char* name;
  guint of; /* the elements that have it */
  enum prop_kind kind;
  guint value, min, max;
  const char* help;
} props[] = {
    {PROP_LOG_LEVEL, "log-level", OF_TX | OF_RX, UINT, MTL_LOG_LEVEL_WARNING, 1,
     MTL_LOG_LEVEL_MAX, "Log level of MTL, 1 (info) to 5 (critical)"},
    {PROP_DEV_PORT, "dev-port", OF_TX | OF_RX, TEXT, 0, 0, 0,
     "Port to open, for example 0000:af:01.0 or kernel:lo. Not set: those that "
     "are open, or those of the environment variable MTL_PORTS"},
    {PROP_DEV_PORT_RED, "dev-port-red", OF_TX | OF_RX, TEXT, 0, 0, 0,
     "Second port to open"},
    {PROP_DEV_IP, "dev-ip", OF_TX | OF_RX, TEXT, 0, 0, 0,
     "IP address of dev-port. A port with \"kernel:\" has that of the system"},
    {PROP_DEV_IP_RED, "dev-ip-red", OF_TX | OF_RX, TEXT, 0, 0, 0,
     "IP address of dev-port-red"},
    {PROP_PORT, "port", OF_TX | OF_RX, TEXT, 0, 0, 0,
     "Port of this stream. Not set: dev-port"},
    {PROP_PORT_RED, "port-red", OF_TX | OF_RX, TEXT, 0, 0, 0,
     "Port of the redundant path. Not set: dev-port-red"},
    {PROP_IP, "ip", OF_TX | OF_RX, TEXT, 0, 0, 0,
     "Sink: address to send to. Source: multicast group, or address of the sender"},
    {PROP_IP_RED, "ip-red", OF_TX | OF_RX, TEXT, 0, 0, 0,
     "The same for the redundant path. Not set: there is none"},
    {PROP_UDP_PORT, "udp-port", OF_TX | OF_RX, UINT, 20000, 0, G_MAXUINT, "UDP port"},
    {PROP_UDP_PORT_RED, "udp-port-red", OF_TX | OF_RX, UINT, 0, 0, G_MAXUINT,
     "UDP port of the redundant path, 0: udp-port plus 1"},
    {PROP_PAYLOAD_TYPE, "payload-type", OF_TX | OF_RX, UINT, 0, 0, G_MAXUINT,
     "Payload type, 0: source: any, sink: 112 (video), 111 (audio) or 113 (ANC)"},
    {PROP_RETRY, "retry", OF(TX, VIDEO), UINT, 10, 0, G_MAXUINT,
     "Seconds to wait for a free frame, 0: 10, at least 3"},
    {PROP_FRAMES, "tx-framebuff-num", OF(TX, VIDEO) | OF(TX, AUDIO), UINT, 3, 0,
     G_MAXUINT, "Number of frames, 0: 3"},
    {PROP_FRAMES, "rx-framebuff-num", OF(RX, VIDEO), UINT, 6, 0, G_MAXUINT,
     "Number of frames, 0: 3"},
    {PROP_FRAMES, "rx-framebuff-num", OF(RX, AUDIO), UINT, 16, 0, G_MAXUINT,
     "Number of frames, 0: 3"},
    {PROP_FRAMES, "tx-framebuff-cnt", OF(TX, ANC), UINT, 3, 0, G_MAXUINT,
     "Number of frames, 0: 3"},
    {PROP_FRAMES, "rx-framebuff-cnt", OF(RX, ANC), UINT, 3, 0, G_MAXUINT,
     "Number of frames, 0: 3"},
    {PROP_USE_PTS, "use-pts-for-pacing", OF_TX, BOOL, 0, 0, 0,
     "The PTS of a buffer is the time to send it, in ns of TAI since 1970"},
    {PROP_PTS_OFFSET, "pts-pacing-offset", OF_TX, UINT, 0, 0, G_MAXUINT,
     "Add so many ns to the PTS for use-pts-for-pacing"},
    {PROP_PTIME, "tx-ptime", OF(TX, AUDIO), TEXT, 0, 0, 0,
     "Packet time, for example 1ms or 125us"},
    {PROP_PTIME, "rx-ptime", OF(RX, AUDIO), TEXT, 0, 0, 0,
     "Packet time, for example 1ms or 125us"},
    {PROP_FPS, "tx-fps", OF(TX, ANC), FPS, 25, 0, 0,
     "Frame rate of the video, of its fields if interlaced"},
    {PROP_FPS, "rx-fps", OF(RX, VIDEO), FPS, 25, 0, 0,
     "Frame rate, of the fields if interlaced"},
    {PROP_FPS, "rx-fps", OF(RX, ANC), FPS, 0, 0, 0,
     "Frame rate of the video, to find lost frames. 0: not known"},
    {PROP_INTERLACED, "tx-interlaced", OF(TX, ANC), BOOL, 0, 0, 0,
     "The video is interlaced"},
    {PROP_INTERLACED, "rx-interlaced", OF(RX, VIDEO) | OF(RX, ANC), BOOL, 0, 0, 0,
     "The video is interlaced. ANC: MTL finds it out from the packets too"},
    {PROP_WIDTH, "rx-width", OF(RX, VIDEO), UINT, 1920, 0, G_MAXUINT, "Width"},
    {PROP_HEIGHT, "rx-height", OF(RX, VIDEO), UINT, 1080, 0, G_MAXUINT,
     "Height of the whole picture, also if interlaced"},
    {PROP_PIXEL_FORMAT, "rx-pixel-format", OF(RX, VIDEO), TEXT, 0, 0, 0,
     "A format of the caps, such as UYVY, or YUV422PLANAR10LE. Not set: v210"},
    {PROP_CHANNELS, "rx-channel", OF(RX, AUDIO), UINT, 2, 0, G_MAXUINT,
     "Number of channels"},
    {PROP_SAMPLING, "rx-sampling", OF(RX, AUDIO), UINT, 48000, 0, G_MAXUINT,
     "Sample rate"},
    {PROP_AUDIO_FORMAT, "rx-audio-format", OF(RX, AUDIO), TEXT, 0, 0, 0,
     "PCM8, PCM16 or PCM24. Not set: PCM16"},
    {PROP_DID, "tx-did", OF(TX, ANC), UINT, 0, 0, 255, "Data ID for raw-udw"},
    {PROP_SDID, "tx-sdid", OF(TX, ANC), UINT, 0, 0, 255, "Secondary data ID for raw-udw"},
    {PROP_INPUT_FORMAT, "input-format", OF(TX, ANC), INPUT_FORMAT, ANC_RAW_UDW, 0, 0,
     "What is in the buffers"},
    {PROP_PARSE_8331, "parse-8331-meta", OF(TX, ANC), BOOL, 0, 0, 0,
     "Old name of input-format=rfc8331-packed"},
    {PROP_MAX_UDW, "max-combined-udw-size", OF(TX, ANC), UINT, 20 * 255, 0, G_MAXUINT,
     "Most bytes of data in one frame, 0: 5100"},
    {PROP_MAX_UDW, "max-udw-size", OF(RX, ANC), UINT, 128 * 1024, 1024, 1024 * 1024,
     "Most bytes of data in one frame. A frame never has more than 65535"},
    {PROP_TIMEOUT, "timeout", OF_RX, UINT, 60, 0, G_MAXUINT,
     "Seconds to wait for a frame before EOS, 0: without end"},
    {PROP_OUTPUT_FORMAT, "output-format", OF(RX, ANC), OUTPUT_FORMAT, ANC_RAW_UDW, 0, 0,
     "What to write into the buffers"},
};

static GType anc_format_type(enum prop_kind kind) {
  static const GEnumValue input[] = {
      {ANC_RAW_UDW, "RawUDW", "raw-udw"},
      {ANC_RFC8331_PACKED, "RFC8331Packed", "rfc8331-packed"},
      {ANC_RFC8331, "RFC8331Simplified", "rfc8331"},
      {0, NULL, NULL}};
  static const GEnumValue output[] = {{ANC_RFC8331, "RFC8331", "rfc8331"},
                                      {ANC_RAW_UDW, "RawUDW", "raw-udw"},
                                      {0, NULL, NULL}};
  static gsize once = 0;
  static GType types[2];

  if (g_once_init_enter(&once)) {
    types[0] = g_enum_register_static("GstMtlSessionAncInput", input);
    types[1] = g_enum_register_static("GstMtlSessionAncOutput", output);
    g_once_init_leave(&once, 1);
  }
  return types[kind == OUTPUT_FORMAT];
}

static GParamSpec* prop_spec(const struct prop* p) {
  const GParamFlags flags =
      G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY;

  switch (p->kind) {
    case UINT:
      return g_param_spec_uint(p->name, p->name, p->help, p->min, p->max, p->value,
                               flags);
    case BOOL:
      return g_param_spec_boolean(p->name, p->name, p->help, p->value != 0, flags);
    case FPS:
      return gst_param_spec_fraction(p->name, p->name, p->help, 0, 1, G_MAXINT, 1,
                                     (gint)p->value, 1, flags);
    case INPUT_FORMAT:
    case OUTPUT_FORMAT:
      return g_param_spec_enum(p->name, p->name, p->help, anc_format_type(p->kind),
                               (gint)p->value, flags);
    default:
      return g_param_spec_string(p->name, p->name, p->help, NULL, flags);
  }
}

#define PROP_IS_OF(p, dir, media) ((p)->of & (1u << (2 * (media) + (dir))))

void gst_mtl_session_class_init(GObjectClass* klass, enum mtl_session_dir dir,
                                enum mtl_session_media media) {
  for (guint i = 0; i < G_N_ELEMENTS(props); i++)
    if (PROP_IS_OF(&props[i], dir, media))
      g_object_class_install_property(klass, props[i].id, prop_spec(&props[i]));
}

void gst_mtl_session_add_pad(GstElementClass* element, const char* name,
                             GstPadDirection dir, enum mtl_session_media media) {
  GstCaps* caps = NULL;

  if (media == MTL_SESSION_VIDEO)
    caps = gst_mtl_video_caps(dir == GST_PAD_SINK ? MTL_SESSION_TX : MTL_SESSION_RX);
  else if (media == MTL_SESSION_AUDIO)
    caps = gst_caps_from_string(
        "audio/x-raw, format = (string) { S24BE, S16BE, S8 }, layout = (string) "
        "interleaved, channels = (int) [ 1, 64 ], rate = (int) { 48000, 96000, 44100 }");
  else
    caps = gst_caps_new_any();
  gst_element_class_add_pad_template(
      element, gst_pad_template_new(name, dir, GST_PAD_ALWAYS, caps));
  gst_caps_unref(caps);
}

void gst_mtl_session_init(GstMtlSession* s, GstElement* element, enum mtl_session_dir dir,
                          enum mtl_session_media media) {
  s->element = element;
  s->dir = dir;
  s->media = media;
  for (guint i = 0; i < G_N_ELEMENTS(props); i++) {
    const struct prop* p = &props[i];
    if (!PROP_IS_OF(p, dir, media)) continue;
    GParamSpec* spec = g_object_class_find_property(G_OBJECT_GET_CLASS(element), p->name);
    g_value_init(&s->props[p->id], G_PARAM_SPEC_VALUE_TYPE(spec));
    g_param_value_set_default(spec, &s->props[p->id]);
    g_value_init(&s->used[p->id], G_PARAM_SPEC_VALUE_TYPE(spec));
  }
}

void gst_mtl_session_clear(GstMtlSession* s) {
  gst_mtl_video_clear(s); /* a create that failed leaves it */
  for (guint i = 0; i < PROP_MAX; i++)
    if (G_IS_VALUE(&s->props[i])) {
      g_value_unset(&s->props[i]);
      g_value_unset(&s->used[i]);
    }
}

void gst_mtl_session_set(GstMtlSession* s, guint id, const GValue* value) {
  GST_OBJECT_LOCK(s->element);
  g_value_copy(value, &s->props[id]);
  GST_OBJECT_UNLOCK(s->element);
}

void gst_mtl_session_get(GstMtlSession* s, guint id, GValue* value) {
  GST_OBJECT_LOCK(s->element);
  g_value_copy(&s->props[id], value);
  GST_OBJECT_UNLOCK(s->element);
}

const char* gst_mtl_session_text(const GstMtlSession* s, guint id) {
  const char* text = g_value_get_string(&s->used[id]);
  return text && *text ? text : NULL;
}

/* ---- MTL ---- */

/* They stay as they are now, also if the application sets them again. */
static gboolean take_properties(GstMtlSession* s) {
  GST_OBJECT_LOCK(s->element);
  for (guint i = 0; i < PROP_MAX; i++)
    if (G_IS_VALUE(&s->props[i])) g_value_copy(&s->props[i], &s->used[i]);
  GST_OBJECT_UNLOCK(s->element);
  for (guint id = PROP_UDP_PORT; id <= PROP_UDP_PORT_RED; id++) {
    if (PROP_UINT(s, id) <= G_MAXUINT16) continue;
    MTL_SETTING_ERROR(s, "udp-port%s is %u: it is at most %u",
                      id == PROP_UDP_PORT ? "" : "-red", PROP_UINT(s, id), G_MAXUINT16);
    return FALSE;
  }
  if (s->dir == MTL_SESSION_TX && PROP_UINT(s, PROP_PTS_OFFSET) &&
      !PROP_BOOL(s, PROP_USE_PTS)) {
    MTL_SETTING_ERROR(s, "pts-pacing-offset needs use-pts-for-pacing=true");
    return FALSE;
  }
  return TRUE;
}

static gboolean add_port(GstMtlSession* s, GString* ports, guint port_id, guint ip_id) {
  const char* port = gst_mtl_session_text(s, port_id);
  const char* ip = gst_mtl_session_text(s, ip_id);

  if (!port && ip) {
    MTL_SETTING_ERROR(s, "The address %s has no port: set %s", ip,
                      port_id == PROP_DEV_PORT ? "dev-port" : "dev-port-red");
    return FALSE;
  }
  if (!port) return TRUE;
  if (ports->len) g_string_append_c(ports, ',');
  g_string_append(ports, port);
  if (ip) g_string_append_printf(ports, "=%s", ip);
  return TRUE;
}

gboolean gst_mtl_session_open(GstMtlSession* s) {
  GString* ports;
  int ret = -EINVAL;

  if (!take_properties(s)) return FALSE;
  ports = g_string_new(NULL);
  if (add_port(s, ports, PROP_DEV_PORT, PROP_DEV_IP) &&
      add_port(s, ports, PROP_DEV_PORT_RED, PROP_DEV_IP_RED)) {
    ret = mtl_open(ports->len ? ports->str : NULL, &s->mt);
    if (ret == -EBUSY)
      MTL_SETTING_ERROR(s,
                        "%s. All elements mtl_session_* of a program share one MTL, with "
                        "the ports of the first one. The elements mtl_st20p_*, "
                        "mtl_st30p_* and mtl_st40p_* cannot run in the same program",
                        mtl_last_error());
    else if (ret < 0)
      MTL_ERROR(s);
  }
  g_string_free(ports, TRUE);
  if (ret < 0) return FALSE;
  mtl_set_log_level(s->mt, PROP_UINT(s, PROP_LOG_LEVEL));
  return TRUE;
}

void gst_mtl_session_close(GstMtlSession* s) {
  if (s->mt && mtl_close(s->mt) < 0) GST_ERROR_OBJECT(s->element, "%s", mtl_last_error());
  s->mt = NULL;
}

/* ---- the configuration ---- */

static void set_leg(GstMtlSession* s, struct mtl_session_leg* leg, guint ip, guint udp,
                    guint port, guint dev_port) {
  leg->ip = gst_mtl_session_text(s, ip);
  leg->port = gst_mtl_session_text(s, port);
  if (!leg->ip) return; /* dev-port-red can be for others */
  if (!leg->port) leg->port = gst_mtl_session_text(s, dev_port);
  leg->udp_port = udp;
}

/* 0: not known. MTL explains what is wrong with a rate that ST 2110 does not have. */
static struct mtl_rate rate_of(gint num, gint den) {
  struct mtl_rate rate = mtl_rate_nearest((double)num / den);
  return rate.num ? rate : mtl_rate_of(num, den);
}

static struct mtl_rate rate_property(GstMtlSession* s) {
  const GValue* v = &s->used[PROP_FPS];
  gint num = gst_value_get_fraction_numerator(v);
  return num ? rate_of(num, gst_value_get_fraction_denominator(v)) : mtl_rate_of(0, 0);
}

static gboolean video_from_properties(GstMtlSession* s) {
  const char* name = gst_mtl_session_text(s, PROP_PIXEL_FORMAT);
  gboolean interlaced = PROP_BOOL(s, PROP_INTERLACED);
  GstVideoFormat format = GST_VIDEO_FORMAT_v210;

  if (!g_strcmp0(name, "YUV422PLANAR10LE")) name = "I422_10LE";
  if (name) format = gst_video_format_from_string(name);
  if (!gst_video_info_set_interlaced_format(
          &s->video, format,
          interlaced ? GST_VIDEO_INTERLACE_MODE_ALTERNATE
                     : GST_VIDEO_INTERLACE_MODE_PROGRESSIVE,
          PROP_UINT(s, PROP_WIDTH), PROP_UINT(s, PROP_HEIGHT))) {
    MTL_SETTING_ERROR(s, "No video has rx-width=%u rx-height=%u rx-pixel-format=%s",
                      PROP_UINT(s, PROP_WIDTH), PROP_UINT(s, PROP_HEIGHT),
                      name ? name : "v210");
    return FALSE;
  }
  s->config.video.fps = rate_property(s);
  /* GStreamer counts frames, and rx-fps the fields */
  s->video.fps_n = (gint)s->config.video.fps.num;
  s->video.fps_d = (gint)s->config.video.fps.den * (interlaced ? 2 : 1);
  return TRUE;
}

static gboolean video_from_caps(GstMtlSession* s, GstCaps* caps) {
  GstVideoInterlaceMode mode;

  if (!gst_video_info_from_caps(&s->video, caps)) {
    MTL_SETTING_ERROR(s, "The caps are no video: %" GST_PTR_FORMAT, caps);
    return FALSE;
  }
  mode = GST_VIDEO_INFO_INTERLACE_MODE(&s->video);
  if (mode == GST_VIDEO_INTERLACE_MODE_MIXED || mode == GST_VIDEO_INTERLACE_MODE_FIELDS) {
    MTL_SETTING_ERROR(s,
                      "interlace-mode is %s: it is progressive, interleaved or alternate",
                      gst_video_interlace_mode_to_string(mode));
    return FALSE;
  }
  s->config.video.fps =
      rate_of(s->video.fps_n * (mode == GST_VIDEO_INTERLACE_MODE_PROGRESSIVE ? 1 : 2),
              s->video.fps_d);
  return TRUE;
}

static gboolean configure_video(GstMtlSession* s, GstCaps* caps) {
  struct mtl_session_video* v = &s->config.video;

  if (caps ? !video_from_caps(s, caps) : !video_from_properties(s)) return FALSE;
  v->width = GST_VIDEO_INFO_WIDTH(&s->video);
  v->height = GST_VIDEO_INFO_HEIGHT(&s->video);
  v->interlaced = GST_VIDEO_INFO_IS_INTERLACED(&s->video);
  if (gst_mtl_video_configure(s, v)) return TRUE;
  MTL_SETTING_ERROR(s, "rx-pixel-format is %s: gst-inspect-1.0 shows the formats",
                    GST_VIDEO_INFO_NAME(&s->video));
  return FALSE;
}

/* The packet times of ST 2110-30 have whole numbers of samples: 1.09 ms are 48. */
static gboolean set_ptime(GstMtlSession* s, struct mtl_session_audio* a) {
  const char* text = gst_mtl_session_text(s, PROP_PTIME);
  char* unit = NULL;
  double ms = text ? g_ascii_strtod(text, &unit) : 0;

  if (!text) return TRUE; /* the default of MTL */
  if (!strcmp(unit, "us")) ms /= 1000;
  a->packet_samples = ms > 0 && ms < 100 ? (guint)(ms * a->sample_rate / 1000 + 0.5) : 0;
  if (a->packet_samples && (!strcmp(unit, "us") || !strcmp(unit, "ms"))) return TRUE;
  MTL_SETTING_ERROR(s, "%s-ptime is \"%s\": it is for example 1ms or 125us",
                    s->dir == MTL_SESSION_TX ? "tx" : "rx", text);
  return FALSE;
}

static gboolean configure_audio(GstMtlSession* s, GstCaps* caps) {
  static const struct {
    const char* name;
    GstAudioFormat format;
    enum mtl_audio_fmt fmt;
  } formats[] = {
      {"PCM16", GST_AUDIO_FORMAT_S16BE, MTL_AUDIO_PCM16},
      {"PCM8", GST_AUDIO_FORMAT_S8, MTL_AUDIO_PCM8},
      {"PCM24", GST_AUDIO_FORMAT_S24BE, MTL_AUDIO_PCM24},
  };
  struct mtl_session_audio* a = &s->config.audio;
  const char* name = caps ? NULL : gst_mtl_session_text(s, PROP_AUDIO_FORMAT);
  guint i = 0;

  if (caps && !gst_audio_info_from_caps(&s->audio, caps)) {
    MTL_SETTING_ERROR(s, "The caps are no audio: %" GST_PTR_FORMAT, caps);
    return FALSE;
  }
  while (i < G_N_ELEMENTS(formats) &&
         (caps ? formats[i].format != GST_AUDIO_INFO_FORMAT(&s->audio)
               : name && strcmp(name, formats[i].name)))
    i++;
  if (i == G_N_ELEMENTS(formats)) {
    MTL_SETTING_ERROR(s, "The audio format is \"%s\": it is PCM8, PCM16 or PCM24",
                      name ? name : GST_AUDIO_INFO_NAME(&s->audio));
    return FALSE;
  }
  a->fmt = formats[i].fmt;
  if (caps) {
    a->channels = GST_AUDIO_INFO_CHANNELS(&s->audio);
    a->sample_rate = GST_AUDIO_INFO_RATE(&s->audio);
  } else {
    a->channels = PROP_UINT(s, PROP_CHANNELS);
    a->sample_rate = PROP_UINT(s, PROP_SAMPLING);
    /* else MTL says what is wrong */
    if (a->channels && a->channels <= 64 && a->sample_rate)
      gst_audio_info_set_format(&s->audio, formats[i].format, (gint)a->sample_rate,
                                (gint)a->channels, NULL);
  }
  return set_ptime(s, a);
}

static void configure_anc(GstMtlSession* s) {
  struct mtl_session_anc* a = &s->config.anc;
  guint size = PROP_UINT(s, PROP_MAX_UDW);

  a->interlaced = PROP_BOOL(s, PROP_INTERLACED);
  a->fps = rate_property(s);
  if (s->dir == MTL_SESSION_RX) s->config.flags = MTL_SESSION_FLAG_INCOMPLETE;
  /* 0: that of MTL. The source allowed more than fits into a frame. */
  a->max_size = s->dir == MTL_SESSION_RX && size > G_MAXUINT16 ? 0 : size;
}

gboolean gst_mtl_session_configure(GstMtlSession* s, GstCaps* caps) {
  static const guint8 payload_types[] = {
      [MTL_SESSION_VIDEO] = 112, [MTL_SESSION_AUDIO] = 111, [MTL_SESSION_ANC] = 113};
  struct mtl_session_config* c = &s->config;
  guint udp, udp_red;

  if (!take_properties(s)) return FALSE;
  udp = PROP_UINT(s, PROP_UDP_PORT);
  udp_red = PROP_UINT(s, PROP_UDP_PORT_RED);
  *c = mtl_session_config_of(s->dir, s->media);
  set_leg(s, &c->leg[0], PROP_IP, udp, PROP_PORT, PROP_DEV_PORT);
  set_leg(s, &c->leg[1], PROP_IP_RED, udp_red ? udp_red : udp + 1, PROP_PORT_RED,
          PROP_DEV_PORT_RED);
  c->payload_type = PROP_UINT(s, PROP_PAYLOAD_TYPE);
  if (!c->payload_type && s->dir == MTL_SESSION_TX)
    c->payload_type = payload_types[s->media];
  c->frame_count = PROP_UINT(s, PROP_FRAMES);

  if (s->media == MTL_SESSION_VIDEO) return configure_video(s, caps);
  if (s->media == MTL_SESSION_AUDIO) return configure_audio(s, caps);
  configure_anc(s);
  return TRUE;
}

/* ---- the session ---- */

gboolean gst_mtl_session_create(GstMtlSession* s) {
  mtl_session_handle handle;
  char name[32]; /* the most that MTL takes */

  g_strlcpy(name, GST_OBJECT_NAME(s->element), sizeof(name));
  s->config.name = name;
  if (mtl_session_create(s->mt, &s->config, &handle) < 0) {
    MTL_ERROR(s);
    return FALSE;
  }
  mtl_session_get_info(handle, &s->info, sizeof(s->info));
  s->frame_ns = mtl_media_time(s->info.rate, s->info.index_step);
  memset(&s->status, 0, sizeof(s->status));
  s->problems = 0;
  GST_OBJECT_LOCK(s->element);
  s->handle = handle;
  if (s->stopped) mtl_session_stop(handle);
  GST_OBJECT_UNLOCK(s->element);
  return TRUE;
}

void gst_mtl_session_interrupt(GstMtlSession* s, gboolean stop) {
  GST_OBJECT_LOCK(s->element);
  g_atomic_int_set(&s->stopped, stop);
  if (stop)
    mtl_session_stop(s->handle);
  else
    mtl_session_resume(s->handle);
  GST_OBJECT_UNLOCK(s->element);
}

void gst_mtl_session_check(GstMtlSession* s) {
  int problems = mtl_session_check(s->handle, &s->status, sizeof(s->status));

  if (problems < 0) return;
  if (problems & ~s->problems)
    GST_ELEMENT_WARNING(s->element, RESOURCE, FAILED, ("%s", s->status.text), (NULL));
  else if (!problems && s->problems) /* gst-launch-1.0 prints only the second one */
    GST_ELEMENT_INFO(s->element, RESOURCE, FAILED, ("%s", s->status.text),
                     ("%s", s->status.text));
  s->problems = problems;
}

/* The caller has released its frame. */
void gst_mtl_session_free(GstMtlSession* s) {
  mtl_session_handle handle = s->handle;

  if (!handle) return;
  mtl_session_check(handle, &s->status, sizeof(s->status));
  GST_INFO_OBJECT(s->element,
                  "frames: %" G_GUINT64_FORMAT " ok, %" G_GUINT64_FORMAT " bad. %s",
                  s->status.frames_ok, s->status.frames_bad, s->status.text);
  GST_OBJECT_LOCK(s->element);
  s->handle = NULL;
  GST_OBJECT_UNLOCK(s->element);
  if (mtl_session_free(handle) < 0) GST_ERROR_OBJECT(s->element, "%s", mtl_last_error());
  gst_mtl_video_clear(s);
}

/* ---- the plugin ---- */

/* No rank: autovideosink must not take an element that sends to the network. */
static gboolean plugin_init(GstPlugin* plugin) {
  GST_DEBUG_CATEGORY_INIT(gst_mtl_session_debug, "mtl_session", 0,
                          "ST 2110 with mtl_session.h");
  return gst_element_register(
             plugin, "mtl_session_video_tx", GST_RANK_NONE,
             gst_mtl_session_sink_type("GstMtlSessionVideoTx", MTL_SESSION_VIDEO)) &&
         gst_element_register(
             plugin, "mtl_session_audio_tx", GST_RANK_NONE,
             gst_mtl_session_sink_type("GstMtlSessionAudioTx", MTL_SESSION_AUDIO)) &&
         gst_element_register(
             plugin, "mtl_session_anc_tx", GST_RANK_NONE,
             gst_mtl_session_sink_type("GstMtlSessionAncTx", MTL_SESSION_ANC)) &&
         gst_element_register(
             plugin, "mtl_session_video_rx", GST_RANK_NONE,
             gst_mtl_session_src_type("GstMtlSessionVideoRx", MTL_SESSION_VIDEO)) &&
         gst_element_register(
             plugin, "mtl_session_audio_rx", GST_RANK_NONE,
             gst_mtl_session_src_type("GstMtlSessionAudioRx", MTL_SESSION_AUDIO)) &&
         gst_element_register(
             plugin, "mtl_session_anc_rx", GST_RANK_NONE,
             gst_mtl_session_src_type("GstMtlSessionAncRx", MTL_SESSION_ANC));
}

GST_PLUGIN_DEFINE(GST_VERSION_MAJOR, GST_VERSION_MINOR, mtl_session,
                  "SMPTE ST 2110 with the session API of MTL", plugin_init,
                  PACKAGE_VERSION, "LGPL", "Media Transport Library",
                  "https://github.com/OpenVisualCloud/Media-Transport-Library")
