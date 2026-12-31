/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright(c) 2026 Intel Corporation
 */

/* The elements mtl_session_video/audio/anc_tx and _rx, which use only mtl_session.h.
 * All sinks are one class with three media, and so are all sources. This is what both
 * have in common. */

#ifndef __GST_MTL_SESSION_H__
#define __GST_MTL_SESSION_H__

#include <gst/audio/audio.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <mtl/experimental/mtl_session.h>

G_BEGIN_DECLS

GST_DEBUG_CATEGORY_EXTERN(gst_mtl_session_debug);
#define GST_CAT_DEFAULT gst_mtl_session_debug

enum {
  PROP_0,
  PROP_LOG_LEVEL,
  PROP_DEV_PORT,
  PROP_DEV_PORT_RED,
  PROP_DEV_IP,
  PROP_DEV_IP_RED,
  PROP_PORT,
  PROP_PORT_RED,
  PROP_IP,
  PROP_IP_RED,
  PROP_UDP_PORT,
  PROP_UDP_PORT_RED,
  PROP_PAYLOAD_TYPE,
  PROP_RETRY,
  PROP_FRAMES, /* it has another name in each element */
  PROP_USE_PTS,
  PROP_PTS_OFFSET,
  PROP_PTIME,
  PROP_FPS,
  PROP_INTERLACED,
  PROP_WIDTH,
  PROP_HEIGHT,
  PROP_PIXEL_FORMAT,
  PROP_CHANNELS,
  PROP_SAMPLING,
  PROP_AUDIO_FORMAT,
  PROP_DID,
  PROP_SDID,
  PROP_INPUT_FORMAT,
  PROP_PARSE_8331,
  PROP_MAX_UDW,
  PROP_TIMEOUT,
  PROP_OUTPUT_FORMAT,
  PROP_MAX,
};

enum gst_mtl_anc_format {
  ANC_RAW_UDW,
  ANC_RFC8331_PACKED, /* sink only: as on the network, with 10 bit */
  ANC_RFC8331,        /* 8 bytes in front of the data of each packet */
};

typedef struct {
  GstElement* element;
  enum mtl_session_dir dir;
  enum mtl_session_media media;
  /* by the enum above, not set if the element has no such one */
  GValue props[PROP_MAX]; /* protected by the object lock: an application may set them */
  GValue used[PROP_MAX];  /* those of the last open or configure */

  mtl_handle mt;
  mtl_session_handle handle;
  struct mtl_session_config config;
  struct mtl_session_info info;
  struct mtl_session_status status; /* of the last check */
  gint problems;                    /* that the bus knows */
  guint64 frame_ns;                 /* of a frame, or of a field */
  gint stopped;                     /* the element wants its thread back */

  GstVideoInfo video;      /* of a buffer */
  GstVideoInfo frame_info; /* of a frame, or of a field */
  GstVideoConverter* converter;
  GstAudioInfo audio;
} GstMtlSession;

/* gst_mtl_session.c */
void gst_mtl_session_class_init(GObjectClass* klass, enum mtl_session_dir dir,
                                enum mtl_session_media media);
void gst_mtl_session_add_pad(GstElementClass* element, const char* name,
                             GstPadDirection dir, enum mtl_session_media media);
void gst_mtl_session_init(GstMtlSession* s, GstElement* element, enum mtl_session_dir dir,
                          enum mtl_session_media media);
void gst_mtl_session_clear(GstMtlSession* s);
void gst_mtl_session_set(GstMtlSession* s, guint id, const GValue* value);
void gst_mtl_session_get(GstMtlSession* s, guint id, GValue* value);

#define PROP_UINT(s, id) g_value_get_uint(&(s)->used[id])
#define PROP_BOOL(s, id) g_value_get_boolean(&(s)->used[id])
#define PROP_ENUM(s, id) g_value_get_enum(&(s)->used[id])
/* NULL instead of "" */
const char* gst_mtl_session_text(const GstMtlSession* s, guint id);

/* These post one error message if they fail. */
gboolean gst_mtl_session_open(GstMtlSession* s);
void gst_mtl_session_close(GstMtlSession* s);
/* Fills in s->config: from the caps, or from the properties if caps is NULL */
gboolean gst_mtl_session_configure(GstMtlSession* s, GstCaps* caps);
gboolean gst_mtl_session_create(GstMtlSession* s);
void gst_mtl_session_free(GstMtlSession* s);

/* unlock() and unlock_stop() of the base classes. An acquire that waits returns. */
void gst_mtl_session_interrupt(GstMtlSession* s, gboolean stop);
/* A warning on the bus when trouble begins, and an info when it is over */
void gst_mtl_session_check(GstMtlSession* s);

/* The last call of mtl_session.h failed. */
#define MTL_ERROR(s) \
  GST_ELEMENT_ERROR((s)->element, RESOURCE, FAILED, ("%s", mtl_last_error()), (NULL))
#define MTL_SETTING_ERROR(s, ...) \
  GST_ELEMENT_ERROR((s)->element, RESOURCE, SETTINGS, (__VA_ARGS__), (NULL))

/* gst_mtl_session_video.c */
GstCaps* gst_mtl_video_caps(enum mtl_session_dir dir);
gboolean gst_mtl_video_configure(GstMtlSession* s, struct mtl_session_video* video);
void gst_mtl_video_clear(GstMtlSession* s);
gboolean gst_mtl_video_copy(GstMtlSession* s, struct mtl_frame* frame, GstBuffer* buf,
                            gint field);

/* gst_mtl_session_anc.c */
gboolean gst_mtl_anc_read(GstMtlSession* s, struct mtl_frame* frame, const guint8* data,
                          gsize size, enum gst_mtl_anc_format format);
GstBuffer* gst_mtl_anc_write(const struct mtl_frame* frame,
                             enum gst_mtl_anc_format format);

/* gst_mtl_session_clock.c */
GstClock* gst_mtl_clock_follow(mtl_handle mt, GstClock* pipeline);
void gst_mtl_clock_release(GstClock* clock);
gint64 gst_mtl_clock_convert(GstClock* clock, guint64 time);
typedef struct GstMtlSender GstMtlSender;
GstMtlSender* gst_mtl_sender_join(GstMtlSender* old, gint64 media_time, gint64 arrival,
                                  gint64* late);
gint64 gst_mtl_sender_time(GstMtlSender* self, gint64 media_time);
void gst_mtl_sender_leave(GstMtlSender* self);
void gst_mtl_sender_measure(GstMtlSender* self, gint64 media_time, gint64 arrival,
                            gint64 late);

/* gst_mtl_session_sink.c and gst_mtl_session_src.c */
GType gst_mtl_session_sink_type(const char* name, enum mtl_session_media media);
GType gst_mtl_session_src_type(const char* name, enum mtl_session_media media);

G_END_DECLS

#endif
