/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "gst_st20p_harness.h"

#define st20p_tx_create ut_st20p_tx_create
#define st20p_tx_free ut_st20p_tx_free
#define st20p_tx_frame_size ut_st20p_tx_frame_size
#define st20p_tx_get_frame ut_st20p_tx_get_frame
#define st20p_tx_put_frame ut_st20p_tx_put_frame
#define st20p_tx_put_ext_frame ut_st20p_tx_put_ext_frame
#define st20p_tx_notify_ext_frame_free ut_st20p_tx_notify_ext_frame_free
#define malloc ut_malloc
static void* ut_malloc(size_t size) __attribute__((noinline));
#include "../gst_mtl_st20p_tx.c"
#undef malloc

static struct st20p_tx_ops ops;
static struct st_frame* frame;
static uint8_t* wire_frame;
static int frames_put;
static Gst_Mtl_St20p_Tx* sink;
static int ready_before_size;
static int no_frame;
static int late_done;
static struct st_frame sent[4];
static int sent_waiting;
static int malloc_fails;

static void* ut_malloc(size_t size) {
  if (malloc_fails && !--malloc_fails) return NULL;
  return malloc(size);
}

int ut_gst_st20p_tx_fail_malloc(int call) {
  int left = malloc_fails;

  malloc_fails = call;
  return left != 0;
}

st20p_tx_handle ut_st20p_tx_create(mtl_handle mt, struct st20p_tx_ops* tx_ops) {
  (void)mt;
  ops = *tx_ops;
  frame = st_frame_create_by_malloc(ops.input_fmt, ops.width, ops.height, ops.interlaced);
  return (st20p_tx_handle)frame;
}

int ut_st20p_tx_free(st20p_tx_handle handle) {
  (void)handle;
  return st_frame_free(frame);
}

size_t ut_st20p_tx_frame_size(st20p_tx_handle handle) {
  (void)handle;
  ready_before_size = sink->session_ready;
  return frame->buffer_size;
}

struct st_frame* ut_st20p_tx_get_frame(st20p_tx_handle handle) {
  (void)handle;
  return no_frame ? NULL : frame;
}

static int ut_send(struct st_frame* src) {
  struct st_frame dst = *src;

  dst.fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  dst.addr[0] = wire_frame;
  dst.linesize[0] = st_frame_least_linesize(dst.fmt, dst.width, 0);
  frames_put++;
  return st_frame_convert(src, &dst);
}

int ut_st20p_tx_put_frame(st20p_tx_handle handle, struct st_frame* src) {
  (void)handle;
  return ut_send(src);
}

int ut_st20p_tx_put_ext_frame(st20p_tx_handle handle, struct st_frame* f,
                              struct st_ext_frame* ext_frame) {
  struct st_frame src = *f;
  int ret;

  (void)handle;
  for (int plane = 0; plane < st_frame_fmt_planes(src.fmt); plane++) {
    src.addr[plane] = ext_frame->addr[plane];
    src.linesize[plane] = ext_frame->linesize[plane];
  }
  src.opaque = ext_frame->opaque;
  ret = ut_send(&src);
  if (late_done)
    sent[sent_waiting++] = src;
  else
    ops.notify_frame_done(ops.priv, &src);
  return ret;
}

int ut_st20p_tx_notify_ext_frame_free(st20p_tx_handle handle, struct st_frame* f) {
  (void)handle;
  (void)f;
  return 0;
}

void ut_gst_st20p_tx_set_late_done(int late) {
  late_done = late;
}

void ut_gst_st20p_tx_set_no_frame(int no) {
  no_frame = no;
}

int ut_gst_st20p_tx_ready_before_size(void) {
  return ready_before_size;
}

int ut_gst_st20p_tx(GstCaps* caps, GstBuffer* buf, uint8_t* wire) {
  GstFlowReturn ret = GST_FLOW_ERROR;

  gst_init(NULL, NULL);
  sink = gst_object_ref_sink(g_object_new(
      GST_TYPE_MTL_ST20P_TX, "dev-port", "kernel:lo", "ip", "127.0.0.1", "udp-port",
      20000, "payload-type", 112, "async-session-create", TRUE, NULL));
  pthread_mutex_init(&sink->session_mutex, NULL);
  wire_frame = wire;
  frames_put = 0;
  sink->mtl_lib_handle = (mtl_handle)sink; /* the stubs do not use it */
  if (gst_mtl_st20p_tx_session_create(sink, caps))
    ret = gst_mtl_st20p_tx_chain(NULL, GST_OBJECT(sink), buf);
  while (sent_waiting) ops.notify_frame_done(ops.priv, &sent[--sent_waiting]);
  sink->mtl_lib_handle = NULL;
  gst_object_unref(sink);
  return ret == GST_FLOW_OK ? frames_put : -1;
}
