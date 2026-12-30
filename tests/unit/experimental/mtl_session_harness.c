/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st_session.c on stubs of the pipelines, which record the calls and hand out frames in
 * the order in which the test makes them ready.
 */

#include <stdlib.h>

/* Before the headers, so that they declare the stubs. */
#define st20p_tx_create ut_st20p_tx_create
#define st20p_tx_free ut_st20p_tx_free
#define st20p_tx_media_status ut_st20p_tx_media_status
#define st20p_tx_create_media ut_st20p_tx_create_media
#define st20p_tx_media_frame ut_st20p_tx_media_frame
#define st20p_tx_get_frame ut_st20p_tx_get_frame
#define st20p_tx_put_frame ut_st20p_tx_put_frame
#define st20p_tx_put_frame_abort ut_st20p_tx_put_frame_abort
#define st20p_tx_set_block_timeout ut_st20p_tx_set_block_timeout
#define st20p_tx_wake_block ut_st20p_tx_wake_block
#define st20p_tx_update_destination ut_st20p_tx_update_destination
#define st20p_rx_create ut_st20p_rx_create
#define st20p_rx_free ut_st20p_rx_free
#define st20p_rx_media_status ut_st20p_rx_media_status
#define st20p_rx_get_frame ut_st20p_rx_get_frame
#define st20p_rx_put_frame ut_st20p_rx_put_frame
#define st20p_rx_put_frame_abort ut_st20p_rx_put_frame_abort
#define st20p_rx_set_block_timeout ut_st20p_rx_set_block_timeout
#define st20p_rx_wake_block ut_st20p_rx_wake_block
#define st20p_rx_update_source ut_st20p_rx_update_source
#define st22p_tx_create ut_st22p_tx_create
#define st22p_tx_free ut_st22p_tx_free
#define st22p_tx_media_status ut_st22p_tx_media_status
#define st22p_tx_create_media ut_st22p_tx_create_media
#define st22p_tx_media_frame ut_st22p_tx_media_frame
#define st22p_tx_get_frame ut_st22p_tx_get_frame
#define st22p_tx_put_frame ut_st22p_tx_put_frame
#define st22p_tx_put_frame_abort ut_st22p_tx_put_frame_abort
#define st22p_tx_set_block_timeout ut_st22p_tx_set_block_timeout
#define st22p_tx_wake_block ut_st22p_tx_wake_block
#define st22p_tx_update_destination ut_st22p_tx_update_destination
#define st22p_rx_create ut_st22p_rx_create
#define st22p_rx_free ut_st22p_rx_free
#define st22p_rx_media_status ut_st22p_rx_media_status
#define st22p_rx_get_frame ut_st22p_rx_get_frame
#define st22p_rx_put_frame ut_st22p_rx_put_frame
#define st22p_rx_put_frame_abort ut_st22p_rx_put_frame_abort
#define st22p_rx_set_block_timeout ut_st22p_rx_set_block_timeout
#define st22p_rx_wake_block ut_st22p_rx_wake_block
#define st22p_rx_update_source ut_st22p_rx_update_source
#define st30p_tx_create ut_st30p_tx_create
#define st30p_tx_free ut_st30p_tx_free
#define st30p_tx_media_status ut_st30p_tx_media_status
#define st30p_tx_create_media ut_st30p_tx_create_media
#define st30p_tx_media_frame ut_st30p_tx_media_frame
#define st30p_tx_get_frame ut_st30p_tx_get_frame
#define st30p_tx_put_frame ut_st30p_tx_put_frame
#define st30p_tx_put_frame_abort ut_st30p_tx_put_frame_abort
#define st30p_tx_set_block_timeout ut_st30p_tx_set_block_timeout
#define st30p_tx_wake_block ut_st30p_tx_wake_block
#define st30p_tx_update_destination ut_st30p_tx_update_destination
#define st30p_rx_create ut_st30p_rx_create
#define st30p_rx_free ut_st30p_rx_free
#define st30p_rx_media_status ut_st30p_rx_media_status
#define st30p_rx_get_frame ut_st30p_rx_get_frame
#define st30p_rx_put_frame ut_st30p_rx_put_frame
#define st30p_rx_put_frame_abort ut_st30p_rx_put_frame_abort
#define st30p_rx_set_block_timeout ut_st30p_rx_set_block_timeout
#define st30p_rx_wake_block ut_st30p_rx_wake_block
#define st30p_rx_update_source ut_st30p_rx_update_source
#define st40p_tx_create ut_st40p_tx_create
#define st40p_tx_free ut_st40p_tx_free
#define st40p_tx_media_status ut_st40p_tx_media_status
#define st40p_tx_create_media ut_st40p_tx_create_media
#define st40p_tx_media_frame ut_st40p_tx_media_frame
#define st40p_tx_get_frame ut_st40p_tx_get_frame
#define st40p_tx_put_frame ut_st40p_tx_put_frame
#define st40p_tx_put_frame_abort ut_st40p_tx_put_frame_abort
#define st40p_tx_set_block_timeout ut_st40p_tx_set_block_timeout
#define st40p_tx_wake_block ut_st40p_tx_wake_block
#define st40p_tx_update_destination ut_st40p_tx_update_destination
#define st40p_rx_create ut_st40p_rx_create
#define st40p_rx_free ut_st40p_rx_free
#define st40p_rx_media_status ut_st40p_rx_media_status
#define st40p_rx_get_frame ut_st40p_rx_get_frame
#define st40p_rx_put_frame ut_st40p_rx_put_frame
#define st40p_rx_put_frame_abort ut_st40p_rx_put_frame_abort
#define st40p_rx_set_block_timeout ut_st40p_rx_set_block_timeout
#define st40p_rx_wake_block ut_st40p_rx_wake_block
#define st40p_rx_update_source ut_st40p_rx_update_source

#undef MTL_HAS_USDT
#include "experimental/mtl_session_harness.h"
#include "st2110/pipeline/st_session.c"
#include "st2110/st_convert.h"

enum ut_frame_state { UT_READY = 0, UT_HELD, UT_AWAY };

struct ut_frame {
  union {
    struct st_frame video;
    struct st30_frame audio;
    struct st40_frame_info anc;
  } u; /* first: the layer sees only this */
  uint8_t bytes[UT_PIPE_BYTES];
  struct st40_meta meta[ST40_MAX_META];
  struct st_tx_media_frame media;
  enum ut_frame_state state;
};

struct ut_waiter {
  struct ut_waiter* next;
  bool woken;
};

static struct {
  struct ut_pipe_calls calls;
  struct ut_frame frames[UT_PIPE_FRAMES];
  int count;
  struct st_tx_media media;
  struct st_media_status status;
  void (*on_status)(void* arg);
  void* on_status_arg;
  void (*on_put)(void* arg);
  void* on_put_arg;
  bool fail_put;
  pthread_mutex_t lock;
  pthread_cond_t cond;
  struct ut_waiter* waiters;
  void (*on_get)(void* arg);
  void* on_get_arg;
  void (*on_wait)(void* arg);
  void* on_wait_arg;
  void (*on_wake)(void* arg);
  void* on_wake_arg;
  bool fatal_in_create;
  bool tx;
  bool auto_done;
  uint64_t block_ns;
  const char* fail_create;
  int fail_update;
  int fail_update_times;
  void* priv;
  int (*available)(void* priv);
  int (*event)(void* priv, enum st_event event, void* args);
  struct st_tx_dest_info dest;
  struct st_rx_source_info source;
  struct st20p_tx_ops st20p_tx;
  struct st20p_rx_ops st20p_rx;
  struct st22p_tx_ops st22p_tx;
  struct st22p_rx_ops st22p_rx;
  struct st30p_tx_ops st30p_tx;
  struct st30p_rx_ops st30p_rx;
  struct st40p_tx_ops st40p_tx;
  struct st40p_rx_ops st40p_rx;
} g_pipe = {.lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};

static struct mtl_main_impl* g_impl;

enum st_frame_fmt ut_session_wire_frame_fmt(enum st20_fmt wire) {
  return st_frame_fmt_from_transport(wire);
}

bool ut_session_converts(enum st_frame_fmt fmt, enum st20_fmt wire) {
  struct st_frame_converter converter;
  return st_frame_get_converter(st_frame_fmt_from_transport(wire), fmt, &converter) == 0;
}

bool ut_session_converts_back(enum st_frame_fmt fmt, enum st20_fmt wire) {
  struct st_frame_converter converter;
  return st_frame_get_converter(fmt, st_frame_fmt_from_transport(wire), &converter) == 0;
}

static uint64_t g_clock;

static uint64_t ut_session_clock(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)impl;
  (void)port;
  return g_clock;
}

void ut_session_set_clock(uint64_t now) {
  g_clock = now;
}

mtl_handle ut_session_mt(int num_ports) {
  if (!g_impl) g_impl = calloc(1, sizeof(*g_impl));
  if (!g_impl) return NULL;
  struct mtl_init_params* p = mt_get_user_params(g_impl);
  g_impl->type = MT_HANDLE_MAIN;
  p->num_ports = num_ports;
  p->num_dma_dev_port = 0;
  p->flags = 0;
  for (int i = 0; i < num_ports; i++) {
    snprintf(p->port[i], sizeof(p->port[i]), "0000:af:01.%d", i);
    uint8_t ip[] = {192, 168, 85, 60 + i};
    memcpy(p->sip_addr[i], ip, sizeof(ip));
    g_impl->inf[i].socket_id = 1;
    g_impl->inf[i].ptp_get_time_fn = ut_session_clock;
  }
  return g_impl;
}

void ut_session_set_dma(int num, uint64_t flags) {
  mt_get_user_params(g_impl)->num_dma_dev_port = num;
  mt_get_user_params(g_impl)->flags = flags;
}

mtl_handle ut_session_not_mt(void) {
  static struct mtl_main_impl* other;
  if (!other) other = calloc(1, sizeof(*other));
  return other;
}

void ut_pipe_reset(void) {
  memset(&g_pipe.calls, 0, sizeof(g_pipe.calls));
  g_pipe.auto_done = false;
  g_pipe.fail_create = NULL;
  g_pipe.fail_update_times = 0;
  g_pipe.fail_put = false;
  g_pipe.on_status = g_pipe.on_put = NULL;
  g_pipe.on_get = g_pipe.on_wait = g_pipe.on_wake = NULL;
  g_pipe.fatal_in_create = false;
  memset(&g_pipe.status, 0, sizeof(g_pipe.status));
}

const struct ut_pipe_calls* ut_pipe_calls(void) {
  return &g_pipe.calls;
}

int ut_pipe_gets(void) {
  pthread_mutex_lock(&g_pipe.lock);
  int gets = g_pipe.calls.get;
  pthread_mutex_unlock(&g_pipe.lock);
  return gets;
}

void ut_pipe_fail_create(const char* log_line) {
  g_pipe.fail_create = log_line;
}

void ut_pipe_fail_update(int ret, int times) {
  g_pipe.fail_update = ret;
  g_pipe.fail_update_times = times;
}

void ut_pipe_auto_done(bool on) {
  g_pipe.auto_done = on;
}

struct ut_pipe_media ut_pipe_media_of(int i) {
  const struct st_tx_media* m = &g_pipe.media;
  const struct st_tx_media_frame* f = &g_pipe.frames[i].media;
  return (struct ut_pipe_media){m->on,       m->any,  m->delay_slots, m->frame_samples,
                                m->delay_ns, f->time, f->index};
}

void ut_pipe_set_numbers(const struct ut_pipe_numbers* n) {
  struct st_media_status* m = &g_pipe.status;
  memcpy(m->leg, n->leg, sizeof(m->leg));
  m->frames_ready = n->ready;
  m->frames_no_buffer = n->no_buffer;
  m->frames_incomplete = n->incomplete;
  m->frames_codec = n->codec;
  m->pkts_no_buffer = n->pkts_no_buffer;
  m->pkts_unrecovered = n->unrecovered;
}

void ut_pipe_on_status(void (*hook)(void* arg), void* arg) {
  g_pipe.on_status = hook;
  g_pipe.on_status_arg = arg;
}

void ut_pipe_on_put(void (*hook)(void* arg), void* arg) {
  g_pipe.on_put = hook;
  g_pipe.on_put_arg = arg;
}

void ut_pipe_on_get(void (*hook)(void* arg), void* arg) {
  g_pipe.on_get_arg = arg;
  g_pipe.on_get = hook;
}

void ut_pipe_on_wait(void (*hook)(void* arg), void* arg) {
  g_pipe.on_wait_arg = arg;
  g_pipe.on_wait = hook;
}

void ut_pipe_on_wake(void (*hook)(void* arg), void* arg) {
  g_pipe.on_wake_arg = arg;
  g_pipe.on_wake = hook;
}

void ut_pipe_fatal_in_create(void) {
  g_pipe.fatal_in_create = true;
}

int ut_pipe_waiters(void) {
  int n = 0;
  pthread_mutex_lock(&g_pipe.lock);
  for (struct ut_waiter* w = g_pipe.waiters; w; w = w->next) n++;
  pthread_mutex_unlock(&g_pipe.lock);
  return n;
}

static void pipe_hook(void (**hook)(void* arg), void* arg) {
  void (*run)(void* arg) = *hook;
  if (!run) return;
  *hook = NULL;
  run(arg);
}

static void pipe_status(struct st_media_status* m) {
  *m = g_pipe.status;
  pipe_hook(&g_pipe.on_status, g_pipe.on_status_arg);
}

void ut_pipe_fail_put(void) {
  g_pipe.fail_put = true;
}

void ut_pipe_result(int i, enum mtl_cause cause, int64_t margin_ns) {
  struct st_tx_media_frame* f = &g_pipe.frames[i].media;
  st_tx_media_end(&g_pipe.media, f, cause);
  f->margin_ns = margin_ns;
}

int ut_pipe_done(int count) {
  int done = 0;

  pthread_mutex_lock(&g_pipe.lock);
  for (int i = 0; i < g_pipe.count && done < count; i++) {
    if (g_pipe.frames[i].state != UT_AWAY) continue;
    g_pipe.frames[i].state = UT_READY;
    done++;
  }
  /* inside the lock: after the free of a real pipeline none of these runs */
  for (int i = 0; i < done; i++) {
    g_pipe.available(g_pipe.priv);
    pthread_cond_signal(&g_pipe.cond);
  }
  pthread_mutex_unlock(&g_pipe.lock);
  return done;
}

void ut_pipe_fatal(void) {
  g_pipe.event(g_pipe.priv, ST_EVENT_FATAL_ERROR, NULL);
}

void* ut_pipe_frame(int i) {
  return &g_pipe.frames[i].u;
}

const struct st_tx_dest_info* ut_pipe_dest(void) {
  return &g_pipe.dest;
}

const struct st_rx_source_info* ut_pipe_source(void) {
  return &g_pipe.source;
}

const struct st20p_tx_ops* ut_pipe_st20p_tx_ops(void) {
  return &g_pipe.st20p_tx;
}

const struct st20p_rx_ops* ut_pipe_st20p_rx_ops(void) {
  return &g_pipe.st20p_rx;
}

const struct st30p_tx_ops* ut_pipe_st30p_tx_ops(void) {
  return &g_pipe.st30p_tx;
}

const struct st30p_rx_ops* ut_pipe_st30p_rx_ops(void) {
  return &g_pipe.st30p_rx;
}

const struct st40p_tx_ops* ut_pipe_st40p_tx_ops(void) {
  return &g_pipe.st40p_tx;
}

const struct st40p_rx_ops* ut_pipe_st40p_rx_ops(void) {
  return &g_pipe.st40p_rx;
}

const struct st22p_tx_ops* ut_pipe_st22p_tx_ops(void) {
  return &g_pipe.st22p_tx;
}

const struct st22p_rx_ops* ut_pipe_st22p_rx_ops(void) {
  return &g_pipe.st22p_rx;
}

static void* pipe_create(bool tx, int count) {
  g_pipe.calls.create++;
  if (g_pipe.fail_create) {
    err("%s\n", g_pipe.fail_create);
    return NULL;
  }
  if (count > UT_PIPE_FRAMES) {
    err("%s, raise UT_PIPE_FRAMES to %d\n", __func__, count);
    return NULL;
  }
  memset(g_pipe.frames, 0, sizeof(g_pipe.frames));
  g_pipe.count = count;
  g_pipe.tx = tx;
  for (int i = 0; i < count; i++) g_pipe.frames[i].state = tx ? UT_READY : UT_AWAY;
  if (g_pipe.fatal_in_create) ut_pipe_fatal();
  return &g_pipe;
}

static void* pipe_claim(void) {
  for (int i = 0; i < g_pipe.count; i++) {
    if (g_pipe.frames[i].state != UT_READY) continue;
    g_pipe.frames[i].state = UT_HELD;
    return &g_pipe.frames[i].u;
  }
  return NULL;
}

/* As the real ones: look, and only then take the lock for the wait. A wake ends the wait
 * of one thread, and any can be the one. Here it is the last that came. */
static void* pipe_get(void) {
  pthread_mutex_lock(&g_pipe.lock);
  g_pipe.calls.get++;
  void* frame = pipe_claim();
  pthread_mutex_unlock(&g_pipe.lock);
  if (frame) return frame;
  pipe_hook(&g_pipe.on_get, g_pipe.on_get_arg);

  struct ut_waiter me = {.next = NULL};
  struct timespec end;
  pthread_mutex_lock(&g_pipe.lock);
  me.next = g_pipe.waiters;
  g_pipe.waiters = &me;
  g_pipe.calls.block_ns = g_pipe.block_ns;
  (void)clock_gettime(CLOCK_REALTIME, &end);
  timespec_add_ns(&end, g_pipe.block_ns);
  pthread_mutex_unlock(&g_pipe.lock);
  pipe_hook(&g_pipe.on_wait, g_pipe.on_wait_arg);

  pthread_mutex_lock(&g_pipe.lock);
  while (!(frame = pipe_claim()) && !me.woken &&
         !pthread_cond_timedwait(&g_pipe.cond, &g_pipe.lock, &end));
  struct ut_waiter** at = &g_pipe.waiters;
  while (*at != &me) at = &(*at)->next;
  *at = me.next;
  pthread_mutex_unlock(&g_pipe.lock);
  return frame;
}

static int pipe_return(void* pipe_frame, bool put) {
  struct ut_frame* frame = pipe_frame;
  int ret = 0;

  pthread_mutex_lock(&g_pipe.lock);
  if (frame->state != UT_HELD || (put && g_pipe.fail_put)) ret = -EIO;
  if (put)
    g_pipe.calls.put++;
  else
    g_pipe.calls.abort++;
  /* an empty frame of a receiver waits for the network */
  frame->state = (g_pipe.auto_done || (g_pipe.tx && !put)) ? UT_READY : UT_AWAY;
  if (g_pipe.tx && !put) {
    g_pipe.available(g_pipe.priv);
    pthread_cond_signal(&g_pipe.cond);
  }
  pthread_mutex_unlock(&g_pipe.lock);
  if (put) pipe_hook(&g_pipe.on_put, g_pipe.on_put_arg);
  return ret;
}

static int pipe_set_block_timeout(uint64_t ns) {
  pthread_mutex_lock(&g_pipe.lock);
  g_pipe.block_ns = g_pipe.calls.last_block_ns = ns;
  g_pipe.calls.max_block_ns = RTE_MAX(g_pipe.calls.max_block_ns, ns);
  pthread_mutex_unlock(&g_pipe.lock);
  return 0;
}

static int pipe_wake(void) {
  pipe_hook(&g_pipe.on_wake, g_pipe.on_wake_arg);
  pthread_mutex_lock(&g_pipe.lock);
  g_pipe.calls.wake++;
  struct ut_waiter* w = g_pipe.waiters;
  while (w && w->woken) w = w->next;
  if (w) w->woken = true;
  pthread_cond_broadcast(&g_pipe.cond);
  pthread_mutex_unlock(&g_pipe.lock);
  return 0;
}

static int pipe_update_result(void) {
  g_pipe.calls.update++;
  if (!g_pipe.fail_update_times) return 0;
  g_pipe.fail_update_times--;
  return g_pipe.fail_update;
}

#define UT_PIPE(p, p_handle, frame_type)                              \
  void p##_media_status(p_handle handle, struct st_media_status* m) { \
    (void)handle;                                                     \
    pipe_status(m);                                                   \
  }                                                                   \
  int p##_free(p_handle handle) {                                     \
    (void)handle;                                                     \
    g_pipe.calls.free++;                                              \
    return 0;                                                         \
  }                                                                   \
  frame_type p##_get_frame(p_handle handle) {                         \
    (void)handle;                                                     \
    return pipe_get();                                                \
  }                                                                   \
  int p##_put_frame(p_handle handle, frame_type frame) {              \
    (void)handle;                                                     \
    return pipe_return(frame, true);                                  \
  }                                                                   \
  int p##_put_frame_abort(p_handle handle, frame_type frame) {        \
    (void)handle;                                                     \
    return pipe_return(frame, false);                                 \
  }                                                                   \
  int p##_wake_block(p_handle handle) {                               \
    (void)handle;                                                     \
    return pipe_wake();                                               \
  }                                                                   \
  int p##_set_block_timeout(p_handle handle, uint64_t timedwait) {    \
    (void)handle;                                                     \
    return pipe_set_block_timeout(timedwait);                         \
  }

#define UT_TX_PIPE(p, p_handle, frame_type)                                \
  UT_PIPE(p, p_handle, frame_type)                                         \
  struct st_tx_media_frame* p##_media_frame(void* frame) {                 \
    return &((struct ut_frame*)frame)->media;                              \
  }                                                                        \
  int p##_update_destination(p_handle handle, struct st_tx_dest_info* d) { \
    (void)handle;                                                          \
    g_pipe.dest = *d;                                                      \
    return pipe_update_result();                                           \
  }

#define UT_RX_PIPE(p, p_handle, frame_type)                             \
  UT_PIPE(p, p_handle, frame_type)                                      \
  int p##_update_source(p_handle handle, struct st_rx_source_info* s) { \
    (void)handle;                                                       \
    g_pipe.source = *s;                                                 \
    return pipe_update_result();                                        \
  }

static void pipe_video_frame(int i, enum st_frame_fmt fmt, uint32_t width,
                             uint32_t height) {
  struct st_frame* f = &g_pipe.frames[i].u.video;

  f->addr[0] = g_pipe.frames[i].bytes;
  f->fmt = fmt;
  f->width = width;
  f->height = height;
  f->linesize[0] = st_frame_least_linesize(fmt, width, 0);
  f->buffer_size = f->data_size = st_frame_size(fmt, width, height, false);
}

UT_TX_PIPE(st20p_tx, st20p_tx_handle, struct st_frame*)
UT_RX_PIPE(st20p_rx, st20p_rx_handle, struct st_frame*)

st20p_tx_handle st20p_tx_create_media(mtl_handle mt, struct st20p_tx_ops* ops,
                                      const struct st_tx_media* media) {
  (void)mt;
  g_pipe.media = *media;
  g_pipe.st20p_tx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  g_pipe.event = ops->notify_event;
  void* pipe = pipe_create(true, ops->framebuff_cnt);
  for (int i = 0; pipe && i < g_pipe.count; i++)
    pipe_video_frame(i, ops->input_fmt, ops->width, ops->height);
  return pipe;
}

st20p_rx_handle st20p_rx_create(mtl_handle mt, struct st20p_rx_ops* ops) {
  (void)mt;
  g_pipe.st20p_rx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  g_pipe.event = ops->notify_event;
  void* pipe = pipe_create(false, ops->framebuff_cnt);
  for (int i = 0; pipe && i < g_pipe.count; i++)
    pipe_video_frame(i, ops->output_fmt, ops->width, ops->height);
  return pipe;
}

static void* pipe_audio_frames(void* pipe, uint32_t size) {
  for (int i = 0; pipe && i < g_pipe.count; i++) {
    struct st30_frame* f = &g_pipe.frames[i].u.audio;
    f->addr = g_pipe.frames[i].bytes;
    f->buffer_size = f->data_size = size;
  }
  return pipe;
}

UT_TX_PIPE(st30p_tx, st30p_tx_handle, struct st30_frame*)
UT_RX_PIPE(st30p_rx, st30p_rx_handle, struct st30_frame*)

st30p_tx_handle st30p_tx_create_media(mtl_handle mt, struct st30p_tx_ops* ops,
                                      const struct st_tx_media* media) {
  (void)mt;
  g_pipe.media = *media;
  g_pipe.st30p_tx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  return pipe_audio_frames(pipe_create(true, ops->framebuff_cnt), ops->framebuff_size);
}

st30p_rx_handle st30p_rx_create(mtl_handle mt, struct st30p_rx_ops* ops) {
  (void)mt;
  g_pipe.st30p_rx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  return pipe_audio_frames(pipe_create(false, ops->framebuff_cnt), ops->framebuff_size);
}

static void* pipe_anc_frames(void* pipe, uint32_t size) {
  for (int i = 0; pipe && i < g_pipe.count; i++) {
    struct st40_frame_info* f = &g_pipe.frames[i].u.anc;
    f->udw_buff_addr = g_pipe.frames[i].bytes;
    f->udw_buffer_size = size;
    f->meta = g_pipe.frames[i].meta;
  }
  return pipe;
}

UT_TX_PIPE(st40p_tx, st40p_tx_handle, struct st40_frame_info*)
UT_RX_PIPE(st40p_rx, st40p_rx_handle, struct st40_frame_info*)

st40p_tx_handle st40p_tx_create_media(mtl_handle mt, struct st40p_tx_ops* ops,
                                      const struct st_tx_media* media) {
  (void)mt;
  g_pipe.media = *media;
  g_pipe.st40p_tx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  return pipe_anc_frames(pipe_create(true, ops->framebuff_cnt), ops->max_udw_buff_size);
}

st40p_rx_handle st40p_rx_create(mtl_handle mt, struct st40p_rx_ops* ops) {
  (void)mt;
  g_pipe.st40p_rx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  return pipe_anc_frames(pipe_create(false, ops->framebuff_cnt), ops->max_udw_buff_size);
}

static void* pipe_codestream_frames(void* pipe, size_t size) {
  for (int i = 0; pipe && i < g_pipe.count; i++) {
    struct st_frame* f = &g_pipe.frames[i].u.video;
    f->addr[0] = g_pipe.frames[i].bytes;
    f->buffer_size = f->data_size = size;
  }
  return pipe;
}

UT_TX_PIPE(st22p_tx, st22p_tx_handle, struct st_frame*)
UT_RX_PIPE(st22p_rx, st22p_rx_handle, struct st_frame*)

st22p_tx_handle st22p_tx_create_media(mtl_handle mt, struct st22p_tx_ops* ops,
                                      const struct st_tx_media* media) {
  (void)mt;
  g_pipe.media = *media;
  g_pipe.st22p_tx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  g_pipe.event = ops->notify_event;
  return pipe_codestream_frames(pipe_create(true, ops->framebuff_cnt),
                                ops->codestream_size);
}

st22p_rx_handle st22p_rx_create(mtl_handle mt, struct st22p_rx_ops* ops) {
  (void)mt;
  g_pipe.st22p_rx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  g_pipe.event = ops->notify_event;
  return pipe_codestream_frames(pipe_create(false, ops->framebuff_cnt),
                                ops->max_codestream_size);
}
