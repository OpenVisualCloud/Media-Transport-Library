/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Copyright(c) 2026 Intel Corporation
 */

/* The three formats of ancillary data in a buffer. */

#include <mtl/st40_api.h>

#include "gst_mtl_session.h"

#define RFC8331_HEADER 8

static gboolean add_packet(GstMtlSession* s, struct mtl_frame* frame,
                           const struct st40_meta* meta, const guint8* data) {
  struct st40_meta* m = &frame->anc_meta[frame->anc_meta_num];

  if (frame->anc_meta_num == ST40_MAX_META ||
      frame->data_size + meta->udw_size > frame->buffer_size) {
    GST_ELEMENT_ERROR(s->element, STREAM, FORMAT,
                      ("The buffer has more than %d ANC packets, or more data than "
                       "max-combined-udw-size, %" G_GSIZE_FORMAT,
                       ST40_MAX_META, frame->buffer_size),
                      (NULL));
    return FALSE;
  }
  *m = *meta;
  m->udw_offset = frame->data_size;
  memcpy((guint8*)frame->addr[0] + frame->data_size, data, m->udw_size);
  frame->data_size += m->udw_size;
  frame->anc_meta_num++;
  return TRUE;
}

static gboolean read_rfc8331(GstMtlSession* s, struct mtl_frame* frame,
                             const guint8* data, gsize size) {
  while (size) {
    struct st40_meta m;

    if (size < RFC8331_HEADER || size - RFC8331_HEADER < data[7]) {
      GST_ELEMENT_ERROR(s->element, STREAM, FORMAT,
                        ("The buffer ends within an ANC packet"), (NULL));
      return FALSE;
    }
    m = (struct st40_meta){.line_number = GST_READ_UINT16_BE(data),
                           .hori_offset = GST_READ_UINT16_BE(data + 2),
                           .c = data[4] >> 7,
                           .s = data[4] >> 6 & 1,
                           .stream_num = data[4] & 0x3f,
                           .did = data[5],
                           .sdid = data[6],
                           .udw_size = data[7]};
    if (!add_packet(s, frame, &m, data + RFC8331_HEADER)) return FALSE;
    data += RFC8331_HEADER + m.udw_size;
    size -= RFC8331_HEADER + m.udw_size;
  }
  return TRUE;
}

/* The payload header of RFC 8331 from ANC_Count on, and the ANC packets */
static gboolean read_rfc8331_packed(GstMtlSession* s, struct mtl_frame* frame,
                                    const guint8* data, gsize size) {
  guint count = size < 4 ? 0 : data[0];
  guint field = size < 4 ? 0 : data[1] >> 6;
  gboolean ok = size >= 4 && !field;
  guint32 used = 4;

  if (field == 1) { /* the RFC: ignore it */
    GST_WARNING_OBJECT(s->element, "Not sent: field F of the RFC 8331 data is 1");
    return TRUE;
  }
  for (guint i = 0; ok && i < count; i++) {
    struct st40_meta m;
    guint8 udw[255];

    data += used;
    size -= used;
    ok = !st40_rfc8331_decode_packet(data, size, &m, udw, sizeof(udw), &used);
    if (ok && !add_packet(s, frame, &m, udw)) return FALSE;
  }
  if (ok) return TRUE;
  GST_ELEMENT_ERROR(s->element, STREAM, FORMAT,
                    ("The buffer is no RFC 8331 data: it is too short, has a field F of "
                     "%u, or a wrong parity or checksum",
                     field),
                    (NULL));
  return FALSE;
}

/* One buffer into one frame. Nothing in it: anc_meta_num stays 0. */
gboolean gst_mtl_anc_read(GstMtlSession* s, struct mtl_frame* frame, const guint8* data,
                          gsize size, enum gst_mtl_anc_format format) {
  const struct st40_meta m = {
      .did = PROP_UINT(s, PROP_DID), .sdid = PROP_UINT(s, PROP_SDID), .udw_size = size};

  if (format == ANC_RFC8331) return read_rfc8331(s, frame, data, size);
  if (format == ANC_RFC8331_PACKED) return read_rfc8331_packed(s, frame, data, size);
  return add_packet(s, frame, &m, data);
}

/* A frame without any ANC packet is a buffer of 0 bytes. */
GstBuffer* gst_mtl_anc_write(const struct mtl_frame* frame,
                             enum gst_mtl_anc_format format) {
  gboolean raw = format == ANC_RAW_UDW;
  gsize size = frame->data_size + (raw ? 0 : frame->anc_meta_num * RFC8331_HEADER);
  GstBuffer* buf = gst_buffer_new_allocate(NULL, size, NULL);
  gsize at = 0;

  if (raw) gst_buffer_fill(buf, 0, frame->addr[0], size);
  for (guint i = 0; !raw && i < frame->anc_meta_num; i++) {
    const struct st40_meta* m = &frame->anc_meta[i];
    const guint8 header[RFC8331_HEADER] = {m->line_number >> 8,
                                           m->line_number,
                                           m->hori_offset >> 8,
                                           m->hori_offset,
                                           m->c << 7 | m->s << 6 | (m->stream_num & 0x3f),
                                           m->did,
                                           m->sdid,
                                           m->udw_size};
    at += gst_buffer_fill(buf, at, header, sizeof(header));
    at += gst_buffer_fill(buf, at, (guint8*)frame->addr[0] + m->udw_offset, m->udw_size);
  }
  return buf;
}
