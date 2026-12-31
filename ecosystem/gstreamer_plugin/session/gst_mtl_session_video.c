/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright(c) 2026 Intel Corporation
 */

/* The pixel formats, and the copy between a buffer of GStreamer, whose lines can have any
 * padding, and a frame of MTL, which has none. MTL converts to the format of the network.
 */

#include "gst_mtl_session.h"

/* What MTL converts, and the format on the network. GStreamer prefers the first one. */
static const struct {
  GstVideoFormat format;
  enum st_frame_fmt frame_fmt;
  enum st20_fmt wire_fmt;
  gboolean rx_only;
} formats[] = {
    {GST_VIDEO_FORMAT_I422_10LE, ST_FRAME_FMT_YUV422PLANAR10LE, ST20_FMT_YUV_422_10BIT,
     FALSE},
    {GST_VIDEO_FORMAT_v210, ST_FRAME_FMT_V210, ST20_FMT_YUV_422_10BIT, FALSE},
    {GST_VIDEO_FORMAT_Y210, ST_FRAME_FMT_Y210, ST20_FMT_YUV_422_10BIT, FALSE},
    {GST_VIDEO_FORMAT_UYVY, ST_FRAME_FMT_UYVY, ST20_FMT_YUV_422_8BIT, FALSE},
    {GST_VIDEO_FORMAT_I422_12LE, ST_FRAME_FMT_YUV422PLANAR12LE, ST20_FMT_YUV_422_12BIT,
     FALSE},
    {GST_VIDEO_FORMAT_Y444_10LE, ST_FRAME_FMT_YUV444PLANAR10LE, ST20_FMT_YUV_444_10BIT,
     FALSE},
    {GST_VIDEO_FORMAT_Y444_12LE, ST_FRAME_FMT_YUV444PLANAR12LE, ST20_FMT_YUV_444_12BIT,
     FALSE},
    {GST_VIDEO_FORMAT_GBR_10LE, ST_FRAME_FMT_GBRPLANAR10LE, ST20_FMT_RGB_10BIT, FALSE},
    {GST_VIDEO_FORMAT_GBR_12LE, ST_FRAME_FMT_GBRPLANAR12LE, ST20_FMT_RGB_12BIT, FALSE},
    {GST_VIDEO_FORMAT_RGB, ST_FRAME_FMT_RGB8, ST20_FMT_RGB_8BIT, FALSE},
    {GST_VIDEO_FORMAT_Y42B, ST_FRAME_FMT_YUV422PLANAR8, ST20_FMT_YUV_422_10BIT, TRUE},
    {GST_VIDEO_FORMAT_I420, ST_FRAME_FMT_YUV420PLANAR8, ST20_FMT_YUV_422_10BIT, TRUE},
};

/* A buffer with a field alone has a feature of its own. */
GstCaps* gst_mtl_video_caps(enum mtl_session_dir dir) {
  static const char rest[] =
      "width = (int) [ 1, 32767 ], height = (int) [ 1, 32767 ], "
      "framerate = (fraction) [ 1, MAX ]";
  GString* names = g_string_new(NULL);
  char* text;
  GstCaps* caps;

  for (guint i = 0; i < G_N_ELEMENTS(formats); i++)
    if (dir == MTL_SESSION_RX || !formats[i].rx_only)
      g_string_append_printf(names, "%s%s", i ? ", " : "",
                             gst_video_format_to_string(formats[i].format));
  text = g_strdup_printf(
      "video/x-raw, format = { %s }, %s; video/x-raw(%s), format = "
      "{ %s }, %s",
      names->str, rest, GST_CAPS_FEATURE_FORMAT_INTERLACED, names->str, rest);
  caps = gst_caps_from_string(text);
  g_free(text);
  g_string_free(names, TRUE);
  return caps;
}

void gst_mtl_video_clear(GstMtlSession* s) {
  g_clear_pointer(&s->converter, gst_video_converter_free);
}

/* MTL has v210 only in whole groups of 6 pixels. For 1280 GStreamer makes I422_10LE of
 * it, or the other way round, without a loss. */
static void init_converter(GstMtlSession* s) {
  GstVideoInfo buffer;
  gboolean tx = s->dir == MTL_SESSION_TX;

  gst_video_info_set_format(&buffer, GST_VIDEO_INFO_FORMAT(&s->video),
                            GST_VIDEO_INFO_WIDTH(&s->video),
                            GST_VIDEO_INFO_HEIGHT(&s->frame_info));
  s->converter = gst_video_converter_new(
      tx ? &buffer : &s->frame_info, tx ? &s->frame_info : &buffer,
      gst_structure_new("options", GST_VIDEO_CONVERTER_OPT_DITHER_METHOD,
                        GST_TYPE_VIDEO_DITHER_METHOD, GST_VIDEO_DITHER_NONE,
                        GST_VIDEO_CONVERTER_OPT_CHROMA_MODE, GST_TYPE_VIDEO_CHROMA_MODE,
                        GST_VIDEO_CHROMA_MODE_NONE, NULL));
}

gboolean gst_mtl_video_configure(GstMtlSession* s, struct mtl_session_video* video) {
  const GstVideoInfo* info = &s->video;
  GstVideoFormat format = GST_VIDEO_INFO_FORMAT(info);
  gboolean split = format == GST_VIDEO_FORMAT_v210 && GST_VIDEO_INFO_WIDTH(info) % 6;
  guint i = 0;

  if (split) format = GST_VIDEO_FORMAT_I422_10LE;
  while (i < G_N_ELEMENTS(formats) && formats[i].format != format) i++;
  if (i == G_N_ELEMENTS(formats)) return FALSE;
  video->frame_fmt = formats[i].frame_fmt;
  video->wire_fmt = formats[i].wire_fmt;
  gst_video_info_set_format(&s->frame_info, format, GST_VIDEO_INFO_WIDTH(info),
                            GST_VIDEO_INFO_HEIGHT(info) / (video->interlaced ? 2 : 1));
  gst_mtl_video_clear(s);
  if (split) init_converter(s);
  return TRUE;
}

/* GStreamer looks only at the first byte of each plane. */
static gboolean plane_fits(const GstMtlSession* s, const GstVideoFrame* b,
                           const GstVideoFrame* m, guint i) {
  const GstMapInfo* map = &b->map[b->meta ? i : 0];
  gsize left = map->data + map->size - (guint8*)b->data[i];
  gint stride = GST_VIDEO_FRAME_PLANE_STRIDE(b, i);
  gint line = s->converter ? (GST_VIDEO_FRAME_WIDTH(b) + 5) / 6 * 16
                           : GST_VIDEO_FRAME_PLANE_STRIDE(m, i);

  return stride >= line &&
         (gsize)stride * (GST_VIDEO_FRAME_COMP_HEIGHT(b, i) - 1) + line <= left;
}

/* field: only the lines 0, 2, 4... or 1, 3, 5... of the buffer. -1: all of them. */
gboolean gst_mtl_video_copy(GstMtlSession* s, struct mtl_frame* frame, GstBuffer* buf,
                            gint field) {
  gboolean tx = s->dir == MTL_SESSION_TX, mapped, ok;
  GstVideoFrame m = {.info = s->frame_info}, b;

  for (guint i = 0; i < GST_VIDEO_FRAME_N_PLANES(&m); i++) {
    m.data[i] = frame->addr[i];
    GST_VIDEO_FRAME_PLANE_STRIDE(&m, i) = (gint)frame->linesize[i];
  }
  mapped = gst_video_frame_map(&b, &s->video, buf, tx ? GST_MAP_READ : GST_MAP_WRITE);
  ok = mapped && GST_VIDEO_FRAME_FORMAT(&b) == GST_VIDEO_INFO_FORMAT(&s->video) &&
       GST_VIDEO_FRAME_WIDTH(&b) == GST_VIDEO_INFO_WIDTH(&s->video) &&
       GST_VIDEO_FRAME_HEIGHT(&b) == GST_VIDEO_INFO_HEIGHT(&s->video);
  for (guint i = 0; ok && i < GST_VIDEO_FRAME_N_PLANES(&b); i++) {
    ok = plane_fits(s, &b, &m, i);
    if (!ok || field < 0) continue;
    b.data[i] = (guint8*)b.data[i] + (gssize)field * GST_VIDEO_FRAME_PLANE_STRIDE(&b, i);
    GST_VIDEO_FRAME_PLANE_STRIDE(&b, i) *= 2;
  }
  if (ok) {
    b.info.height = GST_VIDEO_FRAME_HEIGHT(&m);
    b.info.interlace_mode = GST_VIDEO_INTERLACE_MODE_PROGRESSIVE;
    if (s->converter)
      gst_video_converter_frame(s->converter, tx ? &b : &m, tx ? &m : &b);
    else
      ok = gst_video_frame_copy(tx ? &m : &b, tx ? &b : &m);
  }
  if (mapped) gst_video_frame_unmap(&b);
  if (!ok)
    GST_ELEMENT_ERROR(s->element, STREAM, FORMAT,
                      ("The buffer has %" G_GSIZE_FORMAT
                       " bytes, and no picture of %s %dx%d with whole lines in them",
                       gst_buffer_get_size(buf), GST_VIDEO_INFO_NAME(&s->video),
                       GST_VIDEO_INFO_WIDTH(&s->video), GST_VIDEO_INFO_HEIGHT(&s->video)),
                      (NULL));
  return ok;
}
