/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright(c) 2026 Intel Corporation
 */

/* The sources. Each frame of MTL is copied into a buffer and goes back at once, so a
 * program can hold its buffers as long as it likes. The PTS is the media time on the
 * clock of the pipeline: a frame that is lost is a gap. */

#include <gst/base/gstpushsrc.h>

#include "gst_mtl_session.h"

/* A frame that is so much later or earlier than the others for 1 s: a clock had a step.
 */
#define STEP_NS ((gint64)MTL_MS(40))

typedef struct {
  GstPushSrc parent;
  GstMtlSession s;
  gboolean fresh;       /* PLAYING begins: what MTL has is old */
  GstClock* clock;      /* of MTL, follows that of the pipeline */
  GstMtlSender* sender; /* its clock */
  gint64 late;          /* how long after its time a frame arrives */
  gint64 step_since;    /* arrival of the first frame that does not fit, or 0 */
  GstClockTime latency; /* protected by the object lock */
  GstCaps* tai;         /* what the reference timestamp of a buffer is */
} GstMtlSrc;

typedef struct {
  GstPushSrcClass parent;
  enum mtl_session_media media;
} GstMtlSrcClass;

static GstPushSrcClass* parent_class;

/* ---- time ---- */

static void take_sender(GstMtlSrc* self, const struct mtl_frame* frame, gboolean step) {
  GstMtlSender* old = self->sender;

  self->sender = gst_mtl_sender_join(step ? old : NULL, (gint64)frame->media_time,
                                     (gint64)frame->arrival_time, &self->late);
  if (old) gst_mtl_sender_leave(old);
  self->step_since = 0;
}

/* The first frame, also of a sender that starts again: it tells the latency. */
static void begin_stream(GstMtlSrc* self, const struct mtl_frame* frame) {
  guint64 frame_ns = self->s.frame_ns ? self->s.frame_ns : MTL_MS(40);

  take_sender(self, frame, FALSE);
  GST_OBJECT_LOCK(self);
  self->latency = MAX(self->late, 0) + 2 * frame_ns;
  GST_OBJECT_UNLOCK(self);
  gst_element_post_message(GST_ELEMENT(self), gst_message_new_latency(GST_OBJECT(self)));
}

static gint64 time_of_sender(GstMtlSrc* self, const struct mtl_frame* frame,
                             GstBuffer* buf) {
  gint64 media_time = (gint64)frame->media_time, arrival = (gint64)frame->arrival_time;
  gint64 time = gst_mtl_sender_time(self->sender, media_time);

  if (ABS(arrival - time - self->late) < STEP_NS) {
    self->step_since = 0;
    if (!frame->cause) /* else MTL waited for more packets */
      gst_mtl_sender_measure(self->sender, media_time, arrival, self->late);
  } else if (!self->step_since) {
    self->step_since = arrival;
  } else if (arrival - self->step_since > (gint64)MTL_NS_PER_S) {
    take_sender(self, frame, TRUE);
    GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DISCONT);
    time = arrival - self->late;
  }
  return time;
}

/* FALSE: the frame is from before the start of the pipeline. */
static gboolean set_time(GstMtlSrc* self, const struct mtl_frame* frame, GstBuffer* buf) {
  gint64 time, pts;

  if (self->fresh) {
    GstClock* clock = gst_element_get_clock(GST_ELEMENT(self));
    g_clear_pointer(&self->clock, gst_mtl_clock_release);
    if (clock) self->clock = gst_mtl_clock_follow(self->s.mt, clock);
    gst_clear_object(&clock);
  }
  if (self->fresh || frame->new_start) begin_stream(self, frame);
  time = time_of_sender(self, frame, buf);
  if (self->fresh || frame->new_start || frame->missing_before)
    GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DISCONT);
  self->fresh = FALSE;
  gst_buffer_add_reference_timestamp_meta(buf, self->tai, frame->media_time,
                                          GST_CLOCK_TIME_NONE);
  if (!self->clock) return TRUE;
  pts = gst_mtl_clock_convert(self->clock, time) -
        (gint64)gst_element_get_base_time(GST_ELEMENT(self));
  if (pts < 0) return FALSE;
  GST_BUFFER_PTS(buf) = pts;
  return TRUE;
}

/* ---- frames ---- */

static GstBuffer* buffer_of(GstMtlSrc* self, struct mtl_frame* frame) {
  GstMtlSession* s = &self->s;
  GstBuffer* buf = NULL;

  if (s->media == MTL_SESSION_ANC) {
    buf = gst_mtl_anc_write(frame, PROP_ENUM(s, PROP_OUTPUT_FORMAT));
    if (frame->cause) GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_CORRUPTED);
    return buf;
  }
  if (s->media == MTL_SESSION_AUDIO) {
    buf = gst_buffer_new_memdup(frame->addr[0], frame->data_size);
  } else {
    /* from the pool of the next element, if it has one */
    if (GST_BASE_SRC_CLASS(parent_class)
            ->alloc(GST_BASE_SRC(self), 0, GST_VIDEO_INFO_SIZE(&s->video), &buf) !=
        GST_FLOW_OK)
      return NULL;
    if (!gst_mtl_video_copy(s, frame, buf, -1)) {
      gst_buffer_unref(buf);
      return NULL;
    }
    if (s->config.video.interlaced)
      GST_BUFFER_FLAG_SET(buf, frame->second_field ? GST_VIDEO_BUFFER_FLAG_BOTTOM_FIELD
                                                   : GST_VIDEO_BUFFER_FLAG_TOP_FIELD);
  }
  GST_BUFFER_DURATION(buf) = s->frame_ns;
  return buf;
}

static void drop_old_frames(GstMtlSrc* self) {
  struct mtl_frame* frame;

  for (guint i = 0;
       i < self->s.info.frame_count && !mtl_frame_acquire(self->s.handle, &frame, 0); i++)
    (void)mtl_frame_release(frame);
}

static GstFlowReturn wait_frame(GstMtlSrc* self, struct mtl_frame** frame) {
  GstMtlSession* s = &self->s;
  guint seconds = PROP_UINT(s, PROP_TIMEOUT);

  for (guint i = 0; !seconds || i < seconds; i++) {
    int ret = mtl_frame_acquire(s->handle, frame, MTL_MS(1000));
    if (ret == -ECANCELED) return GST_FLOW_FLUSHING;
    gst_mtl_session_check(s);
    if (!ret) return GST_FLOW_OK;
    if (ret != -ETIMEDOUT) {
      MTL_ERROR(s);
      return GST_FLOW_ERROR;
    }
  }
  GST_ELEMENT_WARNING(self, RESOURCE, READ,
                      ("No frame came in %u s: the stream ends", seconds), (NULL));
  return GST_FLOW_EOS;
}

static GstFlowReturn src_create(GstPushSrc* src, GstBuffer** out) {
  GstMtlSrc* self = (GstMtlSrc*)src;
  struct mtl_frame* frame;
  gboolean in_time = FALSE;

  if (self->fresh) drop_old_frames(self);
  while (!in_time) {
    GstFlowReturn flow = wait_frame(self, &frame);
    if (flow != GST_FLOW_OK) return flow;
    *out = buffer_of(self, frame);
    in_time = *out && set_time(self, frame, *out);
    mtl_frame_release(frame);
    if (!*out)
      return g_atomic_int_get(&self->s.stopped) ? GST_FLOW_FLUSHING : GST_FLOW_ERROR;
    if (!in_time) gst_clear_buffer(out);
  }
  return GST_FLOW_OK;
}

/* ---- the session ---- */

static gboolean start_session(GstMtlSrc* self) {
  if (!gst_mtl_session_configure(&self->s, NULL) || !gst_mtl_session_create(&self->s))
    return FALSE;
  self->latency = 2 * self->s.frame_ns; /* until the first frame comes */
  return TRUE;
}

static void stop_session(GstMtlSrc* self) {
  gst_mtl_session_free(&self->s);
  g_clear_pointer(&self->clock, gst_mtl_clock_release);
  g_clear_pointer(&self->sender, gst_mtl_sender_leave);
}

static GstStateChangeReturn src_change_state(GstElement* element, GstStateChange t) {
  GstMtlSrc* self = (GstMtlSrc*)element;
  GstStateChangeReturn ret;

  if (t == GST_STATE_CHANGE_NULL_TO_READY && !gst_mtl_session_open(&self->s))
    return GST_STATE_CHANGE_FAILURE;
  /* not in the start() of the base class: that posts a second error */
  if (t == GST_STATE_CHANGE_READY_TO_PAUSED && !start_session(self))
    return GST_STATE_CHANGE_FAILURE;
  if (t == GST_STATE_CHANGE_PAUSED_TO_PLAYING) self->fresh = TRUE;
  ret = GST_ELEMENT_CLASS(parent_class)->change_state(element, t);
  if (t == GST_STATE_CHANGE_PAUSED_TO_READY ||
      (t == GST_STATE_CHANGE_READY_TO_PAUSED && ret == GST_STATE_CHANGE_FAILURE))
    stop_session(self);
  if (t == GST_STATE_CHANGE_READY_TO_NULL) gst_mtl_session_close(&self->s);
  return ret;
}

static GstCaps* src_get_caps(GstBaseSrc* src, GstCaps* filter) {
  GstMtlSrc* self = (GstMtlSrc*)src;
  GstCaps* caps = NULL;

  if (self->s.handle && self->s.media == MTL_SESSION_VIDEO)
    caps = gst_video_info_to_caps(&self->s.video);
  if (self->s.handle && self->s.media == MTL_SESSION_AUDIO)
    caps = gst_audio_info_to_caps(&self->s.audio);
  if (!caps) return GST_BASE_SRC_CLASS(parent_class)->get_caps(src, filter);
  if (filter) {
    GstCaps* both = gst_caps_intersect_full(filter, caps, GST_CAPS_INTERSECT_FIRST);
    gst_caps_unref(caps);
    caps = both;
  }
  return caps;
}

static gboolean src_query(GstBaseSrc* src, GstQuery* query) {
  GstMtlSrc* self = (GstMtlSrc*)src;
  GstClockTime latency;

  if (GST_QUERY_TYPE(query) != GST_QUERY_LATENCY)
    return GST_BASE_SRC_CLASS(parent_class)->query(src, query);
  GST_OBJECT_LOCK(self);
  latency = self->latency;
  GST_OBJECT_UNLOCK(self);
  gst_query_set_latency(query, TRUE, latency,
                        latency + self->s.info.frame_count * self->s.frame_ns);
  return TRUE;
}

static gboolean src_unlock(GstBaseSrc* src) {
  gst_mtl_session_interrupt(&((GstMtlSrc*)src)->s, TRUE);
  return TRUE;
}

static gboolean src_unlock_stop(GstBaseSrc* src) {
  gst_mtl_session_interrupt(&((GstMtlSrc*)src)->s, FALSE);
  return TRUE;
}

/* ---- the class ---- */

static void src_set_property(GObject* object, guint id, const GValue* value,
                             GParamSpec* spec) {
  (void)spec;
  gst_mtl_session_set(&((GstMtlSrc*)object)->s, id, value);
}

static void src_get_property(GObject* object, guint id, GValue* value, GParamSpec* spec) {
  (void)spec;
  gst_mtl_session_get(&((GstMtlSrc*)object)->s, id, value);
}

static void src_finalize(GObject* object) {
  gst_mtl_session_clear(&((GstMtlSrc*)object)->s);
  gst_caps_unref(((GstMtlSrc*)object)->tai);
  G_OBJECT_CLASS(parent_class)->finalize(object);
}

static void src_class_init(gpointer klass, gpointer media_data) {
  static const char* const names[][2] = {
      [MTL_SESSION_VIDEO] = {"ST 2110-20 receiver", "Source/Network/Video"},
      [MTL_SESSION_AUDIO] = {"ST 2110-30 receiver", "Source/Network/Audio"},
      [MTL_SESSION_ANC] = {"ST 2110-40 receiver", "Source/Network/Metadata"},
  };
  enum mtl_session_media media = GPOINTER_TO_UINT(media_data);
  GObjectClass* object = klass;
  GstElementClass* element = klass;
  GstBaseSrcClass* src = klass;

  parent_class = g_type_class_peek_parent(klass);
  ((GstMtlSrcClass*)klass)->media = media;
  object->set_property = src_set_property;
  object->get_property = src_get_property;
  object->finalize = src_finalize;
  gst_mtl_session_class_init(object, MTL_SESSION_RX, media);
  gst_mtl_session_add_pad(element, "src", GST_PAD_SRC, media);
  gst_element_class_set_static_metadata(element, names[media][0], names[media][1],
                                        "Receive with the session API of MTL",
                                        "Intel Corporation");
  element->change_state = src_change_state;
  src->get_caps = src_get_caps;
  src->query = src_query;
  src->unlock = src_unlock;
  src->unlock_stop = src_unlock_stop;
  ((GstPushSrcClass*)klass)->create = src_create;
}

static void src_init(GTypeInstance* instance, gpointer klass) {
  GstMtlSrc* self = (GstMtlSrc*)instance;

  gst_mtl_session_init(&self->s, GST_ELEMENT(self), MTL_SESSION_RX,
                       ((GstMtlSrcClass*)klass)->media);
  self->tai = gst_caps_new_empty_simple("timestamp/x-ptp");
  gst_base_src_set_live(GST_BASE_SRC(self), TRUE);
  gst_base_src_set_format(GST_BASE_SRC(self), GST_FORMAT_TIME);
}

GType gst_mtl_session_src_type(const char* name, enum mtl_session_media media) {
  const GTypeInfo info = {.class_size = sizeof(GstMtlSrcClass),
                          .class_init = src_class_init,
                          .class_data = GUINT_TO_POINTER(media),
                          .instance_size = sizeof(GstMtlSrc),
                          .instance_init = src_init};
  return g_type_register_static(GST_TYPE_PUSH_SRC, name, &info, 0);
}
