/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "gst_st20p_harness.h"

#define gst_mtl_common_init_handle ut_gst_mtl_common_init_handle
#define gst_mtl_common_deinit_handle ut_gst_mtl_common_deinit_handle
#define st20p_rx_create ut_st20p_rx_create
#define st20p_rx_free ut_st20p_rx_free
#define st20p_rx_frame_size ut_st20p_rx_frame_size
#define st20p_rx_get_frame ut_st20p_rx_get_frame
#define st20p_rx_put_frame ut_st20p_rx_put_frame
#define gst_buffer_new_allocate ut_gst_buffer_new_allocate
static GstBuffer* ut_gst_buffer_new_allocate(GstAllocator* allocator, gsize size,
                                             GstAllocationParams* params);
#include "../gst_mtl_st20p_rx.c"
#undef gst_buffer_new_allocate

static struct st20p_rx_ops ops;
static struct st_frame* frame;
static uint8_t* wire_frame;
static int no_frame;
static int live_buffers;

static void ut_buffer_released(gpointer data, GstMiniObject* buf) {
  (void)data;
  (void)buf;
  live_buffers--;
}

static GstBuffer* ut_gst_buffer_new_allocate(GstAllocator* allocator, gsize size,
                                             GstAllocationParams* params) {
  GstBuffer* buf = gst_buffer_new_allocate(allocator, size, params);

  live_buffers++;
  gst_mini_object_weak_ref(GST_MINI_OBJECT(buf), ut_buffer_released, NULL);
  return buf;
}

void ut_gst_st20p_rx_set_no_frame(int no) {
  no_frame = no;
}

int ut_gst_st20p_rx_live_buffers(void) {
  return live_buffers;
}

mtl_handle ut_gst_mtl_common_init_handle(GeneralArgs* args, gboolean force) {
  (void)args;
  (void)force;
  return (mtl_handle)&ops; /* the stubs do not use it */
}

gint ut_gst_mtl_common_deinit_handle(mtl_handle* handle) {
  *handle = NULL;
  return 0;
}

st20p_rx_handle ut_st20p_rx_create(mtl_handle mt, struct st20p_rx_ops* rx_ops) {
  (void)mt;
  ops = *rx_ops;
  frame =
      st_frame_create_by_malloc(ops.output_fmt, ops.width, ops.height, ops.interlaced);
  return (st20p_rx_handle)frame;
}

int ut_st20p_rx_free(st20p_rx_handle handle) {
  (void)handle;
  return st_frame_free(frame);
}

size_t ut_st20p_rx_frame_size(st20p_rx_handle handle) {
  (void)handle;
  return frame->buffer_size;
}

struct st_frame* ut_st20p_rx_get_frame(st20p_rx_handle handle) {
  static struct st_frame dst;
  struct st_ext_frame ext_frame = {0};
  struct st_frame src = *frame;

  (void)handle;
  if (no_frame) return NULL;
  dst = *frame;
  if (ops.flags & ST20P_RX_FLAG_EXT_FRAME) {
    if (ops.query_ext_frame(ops.priv, &ext_frame, NULL) < 0) return NULL;
    for (int plane = 0; plane < st_frame_fmt_planes(dst.fmt); plane++) {
      dst.addr[plane] = ext_frame.addr[plane];
      dst.linesize[plane] = ext_frame.linesize[plane];
    }
    dst.opaque = ext_frame.opaque;
  }
  src.fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  src.addr[0] = wire_frame;
  src.linesize[0] = st_frame_least_linesize(src.fmt, src.width, 0);
  st_frame_convert(&src, &dst);
  return &dst;
}

int ut_st20p_rx_put_frame(st20p_rx_handle handle, struct st_frame* f) {
  (void)handle;
  (void)f;
  return 0;
}

GstBuffer* ut_gst_st20p_rx(const char* pixel_format, int width, int height,
                           int interlaced, uint8_t* wire) {
  Gst_Mtl_St20p_Rx* src;
  GstBuffer* buf = NULL;

  gst_init(NULL, NULL);
  src = gst_object_ref_sink(g_object_new(
      GST_TYPE_MTL_ST20P_RX, "dev-port", "kernel:lo", "ip", "127.0.0.1", "udp-port",
      20000, "payload-type", 112, "rx-width", width, "rx-height", height, "rx-interlaced",
      interlaced, "rx-pixel-format", pixel_format, NULL));
  wire_frame = wire;
  if (gst_mtl_st20p_rx_start(GST_BASE_SRC(src)))
    gst_mtl_st20p_rx_chain(GST_BASE_SRC(src), 0, 0, &buf);
  gst_object_unref(src);
  return buf;
}
