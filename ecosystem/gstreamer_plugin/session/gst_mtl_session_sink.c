/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright(c) 2026 Intel Corporation
 */

/* The sinks. A buffer goes into frames of MTL, and each frame gets a time, in tai_of():
 *
 *   by default          the next free moment. The sender then sets the speed.
 *   sync=true           the running time, on the clock of MTL
 *   use-pts-for-pacing  the PTS, which is a time of TAI already */

#include <gst/base/gstbasesink.h>

#include "gst_mtl_session.h"

/* With sync=true a buffer comes at its media time. So its frame leaves so many frame
 * times later: one for the rounding, and one to fill it. */
#define SYNC_DELAY_FRAMES 2

/* Audio follows a PTS that jitters by less than 1 / JITTER s without a gap. */
#define JITTER 200

typedef struct {
  GstBaseSink parent;
  GstMtlSession s;
  struct mtl_frame* frame; /* the one that is being filled */
  gsize filled;            /* audio: so many bytes of it */
  guint64 frame_index;     /* audio: of its first sample */
  guint64 next_index;      /* of the frame that should come next, or of the sample */
  gboolean timed;          /* audio: the samples have a time */
  gboolean sync;           /* that of the base class when the session began */
  gboolean refused;        /* the caps, with an error */
} GstMtlSink;

typedef struct {
  GstBaseSinkClass parent;
  enum mtl_session_media media;
} GstMtlSinkClass;

static GstBaseSinkClass* parent_class;

/* ---- frames ---- */

static void release_frame(GstMtlSink* self) {
  if (self->frame && mtl_frame_release(self->frame) < 0)
    GST_ERROR_OBJECT(self, "%s", mtl_last_error());
  self->frame = NULL;
}

/* While the pipeline is paused, this waits. Not GST_FLOW_OK: give up the buffer. */
static GstFlowReturn acquire_frame(GstMtlSink* self) {
  guint seconds =
      self->s.media == MTL_SESSION_VIDEO ? PROP_UINT(&self->s, PROP_RETRY) : 0;
  guint waited = 0;

  seconds = seconds ? MAX(seconds, 3) : 10;
  self->filled = self->frame ? self->filled : 0;
  while (!self->frame) {
    int ret = mtl_frame_acquire(self->s.handle, &self->frame, MTL_MS(1000));
    if (ret == -ECANCELED) {
      GstFlowReturn flow = gst_base_sink_wait_preroll(&self->parent);
      if (flow != GST_FLOW_OK) return flow;
    } else if (ret < 0 && (ret != -ETIMEDOUT || ++waited >= seconds)) {
      MTL_ERROR(&self->s);
      return GST_FLOW_ERROR;
    }
    gst_mtl_session_check(&self->s);
  }
  return GST_FLOW_OK;
}

static GstFlowReturn send_frame(GstMtlSink* self, guint64 media_time) {
  int ret;

  /* too early: MTL takes a frame at most 0.9 s before it leaves */
  while ((ret = mtl_frame_submit(self->s.handle, self->frame, media_time)) == -ERANGE) {
    if (g_atomic_int_get(&self->s.stopped)) {
      GstFlowReturn flow = gst_base_sink_wait_preroll(&self->parent);
      if (flow != GST_FLOW_OK) return flow;
    }
    gst_mtl_session_check(&self->s);
    g_usleep(20000);
  }
  if (ret < 0) {
    MTL_ERROR(&self->s);
    return GST_FLOW_ERROR;
  }
  release_frame(self);
  return GST_FLOW_OK;
}

/* Video and ANC. MTL takes the nearest frame number of each time. If the PTS jitters
 * between two of them, one would come twice: so first the number that should be next. */
static GstFlowReturn send_picture(GstMtlSink* self, guint64 tai) {
  struct mtl_rate rate = self->s.info.rate;
  guint64 frame_ns = self->s.frame_ns, index = self->next_index;

  if (tai && ABS((gint64)(tai - mtl_media_time(rate, index))) > (gint64)frame_ns * 3 / 4)
    index = mtl_index_at(rate, tai - frame_ns / 2);
  /* the second fields have the odd numbers. A buffer of ANC does not tell its field */
  if (self->s.media == MTL_SESSION_ANC)
    self->frame->second_field = self->s.config.anc.interlaced && index % 2;
  else if (self->s.config.video.interlaced && index % 2 != self->frame->second_field)
    index++;
  self->next_index = index + 1;
  return send_frame(self, tai ? mtl_media_time(rate, index) : 0);
}

/* ---- buffers ---- */

static GstFlowReturn tai_of(GstMtlSink* self, GstBuffer* buf, guint64* tai) {
  GstBaseSink* sink = &self->parent;
  gboolean use_pts = PROP_BOOL(&self->s, PROP_USE_PTS);
  GstClockTime pts = GST_BUFFER_PTS(buf), running;
  GstClock* clock;

  *tai = 0;
  if (!use_pts && !self->sync) return GST_FLOW_OK;
  if (!GST_CLOCK_TIME_IS_VALID(pts)) {
    if (!use_pts) return GST_FLOW_OK; /* the base class does not wait for it either */
    GST_ELEMENT_ERROR(self, STREAM, FORMAT,
                      ("use-pts-for-pacing needs buffers with a PTS"), (NULL));
    return GST_FLOW_ERROR;
  }
  if (use_pts) {
    *tai = pts + PROP_UINT(&self->s, PROP_PTS_OFFSET);
    return GST_FLOW_OK;
  }
  running = gst_segment_to_running_time(&sink->segment, GST_FORMAT_TIME, pts);
  clock = gst_element_get_clock(GST_ELEMENT(self));
  if (clock && GST_CLOCK_TIME_IS_VALID(running))
    /* all sinks of a pipeline get the same time for the same running time */
    *tai = mtl_ptp_read_time(self->s.mt) - gst_clock_get_time(clock) +
           gst_element_get_base_time(GST_ELEMENT(self)) + running +
           gst_base_sink_get_latency(sink) + gst_base_sink_get_ts_offset(sink);
  g_clear_pointer(&clock, gst_object_unref);
  return GST_FLOW_OK;
}

/* A buffer has a picture, or one field of it (alternate), or both fields (interleaved).
 * The bottom field is the second one of ST 2110, also if it is the first one in time. */
static GstFlowReturn render_video(GstMtlSink* self, GstBuffer* buf, guint64 tai) {
  GstVideoInterlaceMode mode = GST_VIDEO_INFO_INTERLACE_MODE(&self->s.video);
  gboolean both = mode == GST_VIDEO_INTERLACE_MODE_INTERLEAVED;
  gboolean bottom = both ? GST_VIDEO_INFO_FIELD_ORDER(&self->s.video) ==
                               GST_VIDEO_FIELD_ORDER_BOTTOM_FIELD_FIRST
                         : mode == GST_VIDEO_INTERLACE_MODE_ALTERNATE &&
                               GST_VIDEO_BUFFER_IS_BOTTOM_FIELD(buf);
  GstFlowReturn flow = GST_FLOW_OK;

  for (gint i = 0; flow == GST_FLOW_OK && i <= both; i++, bottom = !bottom) {
    flow = acquire_frame(self);
    if (flow != GST_FLOW_OK) return flow;
    self->frame->second_field = bottom;
    if (!gst_mtl_video_copy(&self->s, self->frame, buf, both ? bottom : -1))
      return GST_FLOW_ERROR;
    flow = send_picture(self, tai ? tai + i * self->s.frame_ns : 0);
  }
  return flow;
}

/* With silence after the last samples */
static GstFlowReturn send_audio(GstMtlSink* self) {
  struct mtl_frame* f = self->frame;

  if (!f || !self->filled) return GST_FLOW_OK;
  memset((guint8*)f->addr[0] + self->filled, 0, f->buffer_size - self->filled);
  return send_frame(
      self, self->timed ? mtl_media_time(self->s.info.rate, self->frame_index) : 0);
}

/* A buffer has any number of samples, a frame of MTL about 10 ms. The number of a sample
 * says in which frame it is, and where: what no buffer fills is silence. */
static GstFlowReturn render_audio(GstMtlSink* self, GstBuffer* buf, guint64 tai) {
  const guint bpf = GST_AUDIO_INFO_BPF(&self->s.audio);
  const struct mtl_rate rate = self->s.info.rate;
  const guint64 length = self->s.info.index_step;
  gsize size = gst_buffer_get_size(buf);

  if (size % bpf) {
    GST_ELEMENT_ERROR(self, STREAM, FORMAT,
                      ("The buffer has %" G_GSIZE_FORMAT
                       " bytes: that is no whole number of samples of %u",
                       size, bpf),
                      (NULL));
    return GST_FLOW_ERROR;
  }
  if (tai) {
    guint64 index = mtl_index_at(rate, tai);
    if (ABS((gint64)(index - self->next_index)) > rate.num / JITTER)
      self->next_index = index;
  }
  self->timed = tai != 0;
  for (gsize done = 0, part; done < size; done += part) {
    gsize at = self->next_index % length * bpf;
    guint64 frame_index = self->next_index - self->next_index % length;
    GstFlowReturn flow = GST_FLOW_OK;

    if (frame_index != self->frame_index || at < self->filled) flow = send_audio(self);
    if (flow == GST_FLOW_OK) flow = acquire_frame(self);
    if (flow != GST_FLOW_OK) return flow;
    self->frame_index = frame_index;
    part = MIN(size - done, self->frame->buffer_size - at);
    memset((guint8*)self->frame->addr[0] + self->filled, 0, at - self->filled);
    gst_buffer_extract(buf, done, (guint8*)self->frame->addr[0] + at, part);
    self->filled = at + part;
    self->next_index += part / bpf;
    if (self->filled == self->frame->buffer_size) flow = send_audio(self);
    if (flow != GST_FLOW_OK) return flow;
  }
  return GST_FLOW_OK;
}

/* raw-udw: a buffer of more than 255 bytes takes several frames. Else it is one frame. */
static GstFlowReturn render_anc(GstMtlSink* self, GstBuffer* buf, guint64 tai) {
  enum gst_mtl_anc_format format = PROP_BOOL(&self->s, PROP_PARSE_8331)
                                       ? ANC_RFC8331_PACKED
                                       : PROP_ENUM(&self->s, PROP_INPUT_FORMAT);
  gsize part = format == ANC_RAW_UDW ? MIN(255, self->s.config.anc.max_size) : G_MAXSIZE;
  GstFlowReturn flow = GST_FLOW_OK;
  GstMapInfo map;

  if (!gst_buffer_map(buf, &map, GST_MAP_READ)) {
    GST_ELEMENT_ERROR(self, RESOURCE, READ, ("The buffer cannot be mapped"), (NULL));
    return GST_FLOW_ERROR;
  }
  for (gsize done = 0; flow == GST_FLOW_OK && done < map.size;) {
    gsize size = MIN(part, map.size - done);
    flow = acquire_frame(self);
    if (flow != GST_FLOW_OK) break;
    if (gst_mtl_anc_read(&self->s, self->frame, map.data + done, size, format))
      flow = send_picture(self, tai);
    else
      flow = GST_FLOW_ERROR;
    if (tai) tai += self->s.frame_ns;
    done += size;
  }
  gst_buffer_unmap(buf, &map);
  return flow;
}

static GstFlowReturn sink_render(GstBaseSink* sink, GstBuffer* buf) {
  GstMtlSink* self = (GstMtlSink*)sink;
  GstFlowReturn flow;
  guint64 tai;

  if (!self->s.handle) return GST_FLOW_NOT_NEGOTIATED;
  flow = tai_of(self, buf, &tai);
  if (flow != GST_FLOW_OK) return flow;
  if (self->s.media == MTL_SESSION_VIDEO) return render_video(self, buf, tai);
  if (self->s.media == MTL_SESSION_AUDIO) return render_audio(self, buf, tai);
  return render_anc(self, buf, tai);
}

/* ---- the session ---- */

/* Everything that the sink got leaves. A stop does not end a drain, so it waits in parts.
 * While the pipeline is paused, this waits. */
static GstFlowReturn finish(GstMtlSink* self) {
  GstFlowReturn flow =
      self->s.media == MTL_SESSION_AUDIO ? send_audio(self) : GST_FLOW_OK;

  while (flow == GST_FLOW_OK &&
         mtl_session_drain(self->s.handle, MTL_MS(20)) == -ETIMEDOUT) {
    gst_mtl_session_check(&self->s);
    if (g_atomic_int_get(&self->s.stopped))
      flow = gst_base_sink_wait_preroll(&self->parent);
  }
  return flow;
}

static void free_session(GstMtlSink* self) {
  release_frame(self);
  self->next_index = 0;
  gst_mtl_session_free(&self->s);
}

static gboolean start_session(GstMtlSink* self, GstCaps* caps) {
  GstMtlSession* s = &self->s;

  (void)finish(self); /* the old caps */
  free_session(self);
  if (!gst_mtl_session_configure(s, caps)) return FALSE;
  self->sync = gst_base_sink_get_sync(&self->parent);
  if (self->sync) {
    const struct mtl_session_config* c = &s->config;
    struct mtl_rate fps = s->media == MTL_SESSION_ANC ? c->anc.fps : c->video.fps;
    if (PROP_BOOL(s, PROP_USE_PTS)) {
      MTL_SETTING_ERROR(s, "sync=true and use-pts-for-pacing=true exclude each other");
      return FALSE;
    }
    s->config.delay_ns =
        SYNC_DELAY_FRAMES *
        (s->media == MTL_SESSION_AUDIO ? MTL_MS(10) : mtl_media_time(fps, 1));
  }
  return gst_mtl_session_create(s);
}

static gboolean sink_set_caps(GstBaseSink* sink, GstCaps* caps) {
  GstMtlSink* self = (GstMtlSink*)sink;

  if (self->s.media == MTL_SESSION_ANC) return TRUE;
  /* GStreamer tries again with each buffer, but one error is enough */
  if (!self->refused) self->refused = !start_session(self, caps);
  return !self->refused;
}

static GstStateChangeReturn sink_change_state(GstElement* element, GstStateChange t) {
  GstMtlSink* self = (GstMtlSink*)element;
  GstStateChangeReturn ret;

  if (t == GST_STATE_CHANGE_NULL_TO_READY && !gst_mtl_session_open(&self->s))
    return GST_STATE_CHANGE_FAILURE;
  if (t == GST_STATE_CHANGE_READY_TO_PAUSED) self->refused = FALSE;
  /* the source of ANC may have no caps. A failure here leaves the element in READY */
  if (t == GST_STATE_CHANGE_READY_TO_PAUSED && self->s.media == MTL_SESSION_ANC &&
      !start_session(self, NULL))
    return GST_STATE_CHANGE_FAILURE;
  ret = GST_ELEMENT_CLASS(parent_class)->change_state(element, t);
  if (t == GST_STATE_CHANGE_PAUSED_TO_READY ||
      (t == GST_STATE_CHANGE_READY_TO_PAUSED && ret == GST_STATE_CHANGE_FAILURE))
    free_session(self);
  if (t == GST_STATE_CHANGE_READY_TO_NULL) gst_mtl_session_close(&self->s);
  return ret;
}

/* A buffer can have any padding if it says so. */
static gboolean sink_propose_allocation(GstBaseSink* sink, GstQuery* query) {
  if (((GstMtlSink*)sink)->s.media == MTL_SESSION_VIDEO)
    gst_query_add_allocation_meta(query, GST_VIDEO_META_API_TYPE, NULL);
  return TRUE;
}

static gboolean sink_event(GstBaseSink* sink, GstEvent* event) {
  GstMtlSink* self = (GstMtlSink*)sink;

  if (GST_EVENT_TYPE(event) == GST_EVENT_EOS && finish(self) != GST_FLOW_OK) {
    /* The base class would wait for the end of a flush that is over, without end. */
    gst_event_unref(event);
    return FALSE;
  }
  if (GST_EVENT_TYPE(event) == GST_EVENT_FLUSH_STOP) release_frame(self);
  return parent_class->event(sink, event);
}

static gboolean sink_unlock(GstBaseSink* sink) {
  gst_mtl_session_interrupt(&((GstMtlSink*)sink)->s, TRUE);
  return TRUE;
}

static gboolean sink_unlock_stop(GstBaseSink* sink) {
  gst_mtl_session_interrupt(&((GstMtlSink*)sink)->s, FALSE);
  return TRUE;
}

/* ---- the class ---- */

static void sink_set_property(GObject* object, guint id, const GValue* value,
                              GParamSpec* spec) {
  (void)spec;
  gst_mtl_session_set(&((GstMtlSink*)object)->s, id, value);
}

static void sink_get_property(GObject* object, guint id, GValue* value,
                              GParamSpec* spec) {
  (void)spec;
  gst_mtl_session_get(&((GstMtlSink*)object)->s, id, value);
}

static void sink_finalize(GObject* object) {
  gst_mtl_session_clear(&((GstMtlSink*)object)->s);
  G_OBJECT_CLASS(parent_class)->finalize(object);
}

static void sink_class_init(gpointer klass, gpointer media_data) {
  static const char* const names[][2] = {
      [MTL_SESSION_VIDEO] = {"ST 2110-20 sender", "Sink/Network/Video"},
      [MTL_SESSION_AUDIO] = {"ST 2110-30 sender", "Sink/Network/Audio"},
      [MTL_SESSION_ANC] = {"ST 2110-40 sender", "Sink/Network/Metadata"},
  };
  enum mtl_session_media media = GPOINTER_TO_UINT(media_data);
  GObjectClass* object = klass;
  GstElementClass* element = klass;
  GstBaseSinkClass* sink = klass;

  parent_class = g_type_class_peek_parent(klass);
  ((GstMtlSinkClass*)klass)->media = media;
  object->set_property = sink_set_property;
  object->get_property = sink_get_property;
  object->finalize = sink_finalize;
  gst_mtl_session_class_init(object, MTL_SESSION_TX, media);
  gst_mtl_session_add_pad(element, "sink", GST_PAD_SINK, media);
  gst_element_class_set_static_metadata(element, names[media][0], names[media][1],
                                        "Send with the session API of MTL",
                                        "Intel Corporation");
  element->change_state = sink_change_state;
  sink->set_caps = sink_set_caps;
  sink->render = sink_render;
  sink->event = sink_event;
  sink->propose_allocation = sink_propose_allocation;
  sink->unlock = sink_unlock;
  sink->unlock_stop = sink_unlock_stop;
}

static void sink_init(GTypeInstance* instance, gpointer klass) {
  GstMtlSink* self = (GstMtlSink*)instance;

  gst_mtl_session_init(&self->s, GST_ELEMENT(self), MTL_SESSION_TX,
                       ((GstMtlSinkClass*)klass)->media);
  gst_base_sink_set_sync(&self->parent, FALSE);
  /* captions can come late, and the other sinks must not wait for them */
  if (self->s.media == MTL_SESSION_ANC)
    gst_base_sink_set_async_enabled(&self->parent, FALSE);
}

GType gst_mtl_session_sink_type(const char* name, enum mtl_session_media media) {
  const GTypeInfo info = {.class_size = sizeof(GstMtlSinkClass),
                          .class_init = sink_class_init,
                          .class_data = GUINT_TO_POINTER(media),
                          .instance_size = sizeof(GstMtlSink),
                          .instance_init = sink_init};
  return g_type_register_static(GST_TYPE_BASE_SINK, name, &info, 0);
}
