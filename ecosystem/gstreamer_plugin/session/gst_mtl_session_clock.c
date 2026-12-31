/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright(c) 2026 Intel Corporation
 */

/* Two steps from the media time of a sender to the clock of the pipeline. GStreamer
 * calculates both, with its linear regression:
 * - the clock of MTL is a GstClock that follows the clock of the pipeline.
 * - the clock of a sender without PTP drifts away from that of MTL. When its frames
 *   arrive tells how fast. */

#include <mtl/mtl_api.h>

#include "gst_mtl_session.h"

typedef struct {
  GstClock parent;
  mtl_handle mt; /* valid until the process ends */
  guint users;
} GstMtlClock;

static GstClockTime clock_internal_time(GstClock* clock) {
  return mtl_ptp_read_time(((GstMtlClock*)clock)->mt);
}

static void clock_class_init(gpointer klass, gpointer data) {
  (void)data;
  ((GstClockClass*)klass)->get_internal_time = clock_internal_time;
}

static void clock_init(GTypeInstance* instance, gpointer klass) {
  (void)klass;
  GST_OBJECT_FLAG_SET(instance, GST_CLOCK_FLAG_CAN_SET_MASTER);
}

static GType clock_type(void) {
  static gsize type = 0;

  if (g_once_init_enter(&type)) {
    const GTypeInfo info = {.class_size = sizeof(GstClockClass),
                            .class_init = clock_class_init,
                            .instance_size = sizeof(GstMtlClock),
                            .instance_init = clock_init};
    g_once_init_leave(
        &type, g_type_register_static(GST_TYPE_CLOCK, "GstMtlSessionClock", &info, 0));
  }
  return type;
}

static GMutex shared_lock;
static GstMtlClock* shared; /* the newest one */

/* All sources of a pipeline get the same one, so sound and picture stay together. */
GstClock* gst_mtl_clock_follow(mtl_handle mt, GstClock* pipeline) {
  GstClock* master = NULL;
  GstMtlClock* self;

  g_mutex_lock(&shared_lock);
  if (shared) master = gst_clock_get_master(GST_CLOCK(shared));
  if (!shared || master != pipeline) {
    shared = gst_object_ref_sink(g_object_new(clock_type(), NULL));
    shared->mt = mt;
    /* until there are enough measurements */
    gst_clock_set_calibration(GST_CLOCK(shared), mtl_ptp_read_time(mt),
                              gst_clock_get_time(pipeline), 1, 1);
    gst_clock_set_master(GST_CLOCK(shared), pipeline);
  }
  self = shared;
  self->users++;
  gst_clear_object(&master);
  g_mutex_unlock(&shared_lock);
  return GST_CLOCK(self);
}

/* The measurements hold the clock too: the last user ends them. */
void gst_mtl_clock_release(GstClock* clock) {
  GstMtlClock* self = (GstMtlClock*)clock;

  if (!self) return;
  g_mutex_lock(&shared_lock);
  if (!--self->users) {
    gst_clock_set_master(clock, NULL);
    if (shared == self) shared = NULL;
    gst_object_unref(clock);
  }
  g_mutex_unlock(&shared_lock);
}

/* What the other clock has at this time: the pipeline at a time of MTL, or MTL at a media
 * time of the sender. */
gint64 gst_mtl_clock_convert(GstClock* clock, guint64 time) {
  GstClockTime internal, external, num, den;

  gst_clock_get_calibration(clock, &internal, &external, &num, &den);
  return (gint64)gst_clock_adjust_with_calibration(clock, time, internal, external, num,
                                                   den);
}

/* ---- the clock of a sender ---- */

#define MOST_AWAY_NS ((gint64)MTL_NS_PER_S) /* more: its clock has another time */
#define SAME_SENDER_NS ((gint64)MTL_MS(100))
#define DRIFT_NS ((gint64)MTL_MS(10)) /* less can be the network */
#define MEASURE_NS ((gint64)MTL_MS(250))
#define CATCH_UP_NS ((gint64)MTL_NS_PER_S * 8)

/* One for all streams with the same clock, so sound and picture stay together. */
struct GstMtlSender {
  GstClock* clock; /* only for its calibration: from media time to the time of MTL */
  gint64 late;     /* of the stream that was first */
  gint64 measured; /* the last media time */
  gint64 offset;   /* to the time of MTL, as long as it does not drift */
  gboolean drifts;
  guint users;
};

static GList* senders; /* protected by shared_lock */

/* late: how long after its time a frame of this stream arrives. With old, the stream does
 * not fit to that sender any more: it gets another one, and its time goes on. */
GstMtlSender* gst_mtl_sender_join(GstMtlSender* old, gint64 media_time, gint64 arrival,
                                  gint64* late) {
  GstMtlSender* self = NULL;

  g_mutex_lock(&shared_lock);
  for (GList* l = senders; l && !self; l = l->next) {
    GstMtlSender* s = l->data;
    gint64 its_late = arrival - gst_mtl_clock_convert(s->clock, media_time);
    if (s == old || ABS(its_late - s->late) > SAME_SENDER_NS) continue;
    self = s;
    *late = its_late;
  }
  if (!self) {
    if (!old) *late = arrival - media_time;
    if (!old && ABS(*late) > MOST_AWAY_NS) *late = 0; /* the first frame counts as now */
    self = g_new0(GstMtlSender, 1);
    self->late = *late;
    self->offset = arrival - *late - media_time;
    self->clock = g_object_new(GST_TYPE_SYSTEM_CLOCK, "window-threshold", 8, NULL);
    gst_object_ref_sink(self->clock);
    gst_clock_set_calibration(self->clock, media_time, arrival - *late, 1, 1);
    senders = g_list_prepend(senders, self);
  }
  self->users++;
  g_mutex_unlock(&shared_lock);
  return self;
}

/* The media time on the clock of MTL */
gint64 gst_mtl_sender_time(GstMtlSender* self, gint64 media_time) {
  return gst_mtl_clock_convert(self->clock, media_time);
}

void gst_mtl_sender_leave(GstMtlSender* self) {
  g_mutex_lock(&shared_lock);
  if (!--self->users) {
    senders = g_list_remove(senders, self);
    gst_object_unref(self->clock);
    g_free(self);
  }
  g_mutex_unlock(&shared_lock);
}

/* A frame arrived. The stamps never jump: the new line begins where the old one is now,
 * and meets the measured one later. */
void gst_mtl_sender_measure(GstMtlSender* self, gint64 media_time, gint64 arrival,
                            gint64 late) {
  GstClockTime x, y, num, den;
  gdouble r_squared;

  g_mutex_lock(&shared_lock);
  if (ABS(media_time - self->measured) >= MEASURE_NS) {
    self->measured = media_time;
    if (gst_clock_add_observation_unapplied(self->clock, media_time, arrival - late,
                                            &r_squared, &x, &y, &num, &den)) {
      gint64 now = gst_mtl_clock_convert(self->clock, media_time);
      gint64 measured = (gint64)gst_clock_adjust_with_calibration(self->clock, media_time,
                                                                  x, y, num, den);
      gint64 exact = media_time + self->offset, later = exact + CATCH_UP_NS;

      self->drifts = ABS(measured - exact) > (self->drifts ? DRIFT_NS / 2 : DRIFT_NS);
      if (self->drifts)
        later = (gint64)gst_clock_adjust_with_calibration(
            self->clock, media_time + CATCH_UP_NS, x, y, num, den);
      gst_clock_set_calibration(self->clock, media_time, now, later - now, CATCH_UP_NS);
    }
  }
  g_mutex_unlock(&shared_lock);
}
