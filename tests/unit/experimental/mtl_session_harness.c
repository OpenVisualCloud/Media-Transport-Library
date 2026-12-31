/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st_session.c on stubs of the pipelines, which record the calls and hand out frames in
 * the order in which the test makes them ready.
 */

#include <stdlib.h>

/* Before the headers, so that they declare the stubs. */
#define st20p_tx_free ut_st20p_tx_free
#define st20p_tx_idle ut_st20p_tx_idle
#define st20p_tx_drop_at_free ut_st20p_tx_drop_at_free
#define st20p_tx_media_status ut_st20p_tx_media_status
#define st20p_tx_create_media ut_st20p_tx_create_media
#define st20p_tx_media_frame ut_st20p_tx_media_frame
#define st20p_tx_get_frame ut_st20p_tx_get_frame
#define st20p_tx_put_frame ut_st20p_tx_put_frame
#define st20p_tx_put_frame_abort ut_st20p_tx_put_frame_abort
#define st20p_tx_update_destination ut_st20p_tx_update_destination
#define st20p_rx_create_media ut_st20p_rx_create_media
#define st20p_rx_media ut_st20p_rx_media
#define st20p_rx_media_frame ut_st20p_rx_media_frame
#define st20p_rx_free ut_st20p_rx_free
#define st20p_rx_media_status ut_st20p_rx_media_status
#define st20p_rx_get_frame ut_st20p_rx_get_frame
#define st20p_rx_put_frame ut_st20p_rx_put_frame
#define st20p_rx_put_frame_abort ut_st20p_rx_put_frame_abort
#define st20p_rx_update_source ut_st20p_rx_update_source
#define st22p_tx_free ut_st22p_tx_free
#define st22p_tx_idle ut_st22p_tx_idle
#define st22p_tx_drop_at_free ut_st22p_tx_drop_at_free
#define st22p_tx_media_status ut_st22p_tx_media_status
#define st22p_tx_create_media ut_st22p_tx_create_media
#define st22p_tx_media_frame ut_st22p_tx_media_frame
#define st22p_tx_get_frame ut_st22p_tx_get_frame
#define st22p_tx_put_frame ut_st22p_tx_put_frame
#define st22p_tx_put_frame_abort ut_st22p_tx_put_frame_abort
#define st22p_tx_update_destination ut_st22p_tx_update_destination
#define st22p_rx_create_media ut_st22p_rx_create_media
#define st22p_rx_media ut_st22p_rx_media
#define st22p_rx_media_frame ut_st22p_rx_media_frame
#define st22p_rx_free ut_st22p_rx_free
#define st22p_rx_media_status ut_st22p_rx_media_status
#define st22p_rx_get_frame ut_st22p_rx_get_frame
#define st22p_rx_put_frame ut_st22p_rx_put_frame
#define st22p_rx_put_frame_abort ut_st22p_rx_put_frame_abort
#define st22p_rx_update_source ut_st22p_rx_update_source
#define st30p_tx_free ut_st30p_tx_free
#define st30p_tx_idle ut_st30p_tx_idle
#define st30p_tx_drop_at_free ut_st30p_tx_drop_at_free
#define st30p_tx_media_status ut_st30p_tx_media_status
#define st30p_tx_create_media ut_st30p_tx_create_media
#define st30p_tx_media_frame ut_st30p_tx_media_frame
#define st30p_tx_get_frame ut_st30p_tx_get_frame
#define st30p_tx_put_frame ut_st30p_tx_put_frame
#define st30p_tx_put_frame_abort ut_st30p_tx_put_frame_abort
#define st30p_tx_update_destination ut_st30p_tx_update_destination
#define st30p_rx_create_media ut_st30p_rx_create_media
#define st30p_rx_media ut_st30p_rx_media
#define st30p_rx_media_frame ut_st30p_rx_media_frame
#define st30p_rx_free ut_st30p_rx_free
#define st30p_rx_media_status ut_st30p_rx_media_status
#define st30p_rx_get_frame ut_st30p_rx_get_frame
#define st30p_rx_put_frame ut_st30p_rx_put_frame
#define st30p_rx_put_frame_abort ut_st30p_rx_put_frame_abort
#define st30p_rx_update_source ut_st30p_rx_update_source
#define st40p_tx_free ut_st40p_tx_free
#define st40p_tx_idle ut_st40p_tx_idle
#define st40p_tx_drop_at_free ut_st40p_tx_drop_at_free
#define st40p_tx_media_status ut_st40p_tx_media_status
#define st40p_tx_create_media ut_st40p_tx_create_media
#define st40p_tx_media_frame ut_st40p_tx_media_frame
#define st40p_tx_get_frame ut_st40p_tx_get_frame
#define st40p_tx_put_frame ut_st40p_tx_put_frame
#define st40p_tx_put_frame_abort ut_st40p_tx_put_frame_abort
#define st40p_tx_update_destination ut_st40p_tx_update_destination
#define st40p_rx_create_media ut_st40p_rx_create_media
#define st40p_rx_media ut_st40p_rx_media
#define st40p_rx_media_frame ut_st40p_rx_media_frame
#define st40p_rx_free ut_st40p_rx_free
#define st40p_rx_media_status ut_st40p_rx_media_status
#define st40p_rx_get_frame ut_st40p_rx_get_frame
#define st40p_rx_put_frame ut_st40p_rx_put_frame
#define st40p_rx_put_frame_abort ut_st40p_rx_put_frame_abort
#define st40p_rx_update_source ut_st40p_rx_update_source

#undef MTL_HAS_USDT
#include "dev/mt_dev.h"
#include "experimental/mtl_session_harness.h"
#include "mt_util.h"
#include "st2110/pipeline/st_session.h"
#include "st2110/st_convert.h"

static uint64_t ut_session_monotonic(void);
static int ut_session_arp(struct mtl_main_impl* impl, int num_port,
                          char port[][MTL_PORT_MAX_LEN], uint8_t ip[][MTL_IP_ADDR_LEN],
                          uint8_t user_mac[][MTL_MAC_ADDR_LEN], uint32_t user_mac_mask,
                          int timeout_ms, struct rte_ether_addr* mac);
static bool ut_session_link_down(struct mtl_main_impl* impl, enum mtl_port port);

#define mt_get_monotonic_time ut_session_monotonic
#define mt_dst_macs ut_session_arp
#define mt_dev_link_down ut_session_link_down
#include "st2110/pipeline/st_session.c"
#include "st2110/pipeline/st_session_check.c"
#include "st2110/pipeline/st_session_config.c"
#undef mt_get_monotonic_time
#undef mt_dst_macs
#undef mt_dev_link_down

enum ut_frame_kind { UT_VIDEO = 0, UT_AUDIO, UT_ANC };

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
  struct st_rx_media_frame arrival;
  enum ut_frame_state state;
};

static struct {
  struct ut_pipe_calls calls;
  struct ut_frame frames[UT_PIPE_FRAMES];
  int count;
  struct st_tx_media media;
  struct st_rx_media news;
  struct st_media_status status;
  void (*on_status)(void* arg);
  void* on_status_arg;
  void (*on_put)(void* arg);
  void* on_put_arg;
  bool fail_put;
  pthread_mutex_t lock;
  void (*on_get)(void* arg);
  void* on_get_arg;
  int fail_free;
  bool fatal_in_create;
  bool tx;
  bool auto_done;
  const char* fail_create;
  int fail_update;
  int fail_update_times;
  void* priv;
  enum ut_frame_kind kind;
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
} g_pipe = {.lock = PTHREAD_MUTEX_INITIALIZER};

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

static _Atomic uint64_t g_clock;
static _Atomic uint64_t g_skipped;
static int g_arp_ms; /* until the answer */
static int g_arp_calls;
static _Atomic bool g_arp_block;
static _Atomic bool g_arp_waits;
static _Atomic bool g_link_down[MTL_PORT_MAX];

static uint64_t ut_session_monotonic(void) {
  return mt_get_monotonic_time() + g_skipped;
}

void ut_session_skip(uint64_t ns) {
  g_skipped += ns;
}

/* NOLINTNEXTLINE(readability-non-const-parameter): the type of mt_dst_macs() */
static int ut_session_arp(struct mtl_main_impl* impl, int num_port,
                          char port[][MTL_PORT_MAX_LEN], uint8_t ip[][MTL_IP_ADDR_LEN],
                          uint8_t user_mac[][MTL_MAC_ADDR_LEN], uint32_t user_mac_mask,
                          int timeout_ms, struct rte_ether_addr* mac) {
  (void)num_port;
  (void)port;
  (void)ip;
  (void)user_mac;
  (void)user_mac_mask;
  (void)mac;
  g_arp_calls++;
  if (atomic_exchange(&g_arp_block, false)) {
    atomic_store(&g_arp_waits, true);
    for (int i = 0; i < 5000 && !mt_aborted(impl); i++) usleep(1000);
    atomic_store(&g_arp_waits, false);
    return mt_aborted(impl) ? -ECANCELED : -EIO;
  }
  if (g_arp_ms < 0) {
    err("%s, no route\n", __func__);
    return -EIO;
  }
  ut_session_skip(MTL_MS(RTE_MIN(g_arp_ms, timeout_ms)));
  return g_arp_ms > timeout_ms ? -EIO : 0;
}

void ut_session_set_arp(int ms) {
  g_arp_ms = ms;
  g_arp_calls = 0;
}

void ut_session_block_arp(void) {
  atomic_store(&g_arp_block, true);
}

bool ut_session_arp_waits(void) {
  return atomic_load(&g_arp_waits);
}

int ut_session_arps(void) {
  return g_arp_calls;
}

static bool ut_session_link_down(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)impl;
  return g_link_down[port];
}

void ut_session_set_link(int port, bool up) {
  g_link_down[port] = !up;
}

void ut_session_set_kernel(bool on) {
  for (int i = 0; i < MTL_PORT_MAX; i++)
    mt_get_user_params(g_impl)->pmd[i] = on ? MTL_PMD_KERNEL_SOCKET : MTL_PMD_DPDK_USER;
}

void ut_session_watch(void) {
  st_session_watch_all(g_impl);
}

void ut_session_look_after(uint64_t ns) {
  ut_session_skip(ns);
  ut_session_watch();
}

void ut_session_fork(bool child) {
  atomic_store(&g_in_child, child);
}

static uint64_t ut_session_clock(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)impl;
  (void)port;
  return g_clock;
}

void ut_session_set_clock(uint64_t now) {
  g_clock = now;
}

void ut_session_set_mask(uint8_t bytes, const char* gateway) {
  struct mtl_init_params* p = mt_get_user_params(g_impl);
  memset(p->netmask[0], 0, sizeof(p->netmask[0]));
  memset(p->netmask[0], 0xff, bytes);
  inet_pton(AF_INET, gateway, p->gateway[0]);
}

mtl_handle ut_session_mt(int num_ports) {
  if (!g_impl) g_impl = calloc(1, sizeof(*g_impl));
  if (!g_impl) return NULL;
  struct mtl_init_params* p = mt_get_user_params(g_impl);
  g_impl->type = MT_HANDLE_MAIN;
  rte_atomic32_set(&g_impl->instance_started, 1);
  p->num_ports = num_ports;
  p->num_dma_dev_port = 0;
  p->flags = 0;
  ut_session_set_mask(0, "0.0.0.0");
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
  g_pipe.on_get = NULL;
  g_pipe.fail_free = 0;
  g_arp_ms = g_arp_calls = 0;
  for (int i = 0; i < MTL_PORT_MAX; i++) g_link_down[i] = false;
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
  m->frames_unseen = n->unseen;
  m->pkts_lost = n->lost;
  m->uncounted = n->uncounted;
  m->no_room = n->no_room;
  memcpy(m->hung, n->hung, sizeof(m->hung));
  m->restarts = n->restarts;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) m->arrived[i] = n->arrived[i];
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

void ut_pipe_fatal_in_create(void) {
  g_pipe.fatal_in_create = true;
}

void ut_pipe_fail_free(int times) {
  g_pipe.fail_free = times;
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
    if (!g_pipe.tx) g_pipe.frames[i].arrival.taken = g_clock;
    done++;
  }
  /* inside the lock: after the free of a real pipeline none of these runs */
  for (int i = 0; i < done; i++) g_pipe.available(g_pipe.priv);
  pthread_mutex_unlock(&g_pipe.lock);
  return done;
}

void ut_pipe_fatal(void) {
  g_pipe.event(g_pipe.priv, ST_EVENT_FATAL_ERROR, NULL);
}

void ut_pipe_recovered(void) {
  g_pipe.event(g_pipe.priv, ST_EVENT_RECOVERY_ERROR, NULL);
}

void* ut_pipe_frame(int i) {
  return &g_pipe.frames[i].u;
}

int ut_pipe_count(void) {
  return g_pipe.count;
}

static void** pipe_memory(int i) {
  if (g_pipe.kind == UT_AUDIO) return &g_pipe.frames[i].u.audio.addr;
  if (g_pipe.kind == UT_ANC) return (void**)&g_pipe.frames[i].u.anc.udw_buff_addr;
  return &g_pipe.frames[i].u.video.addr[0];
}

void ut_pipe_swap_memory(int a, int b) {
  void* memory = *pipe_memory(a);
  *pipe_memory(a) = *pipe_memory(b);
  *pipe_memory(b) = memory;
}

void ut_pipe_set_arrival(int i, const struct ut_pipe_arrival* a) {
  struct st_rx_media_frame* f = &g_pipe.frames[i].arrival;
  f->missing = a->missing;
  f->pkts_missing = a->pkts_missing;
  f->new_start = a->new_start;
}

struct ut_pipe_news_of ut_pipe_news(void) {
  const struct st_rx_media* r = &g_pipe.news;
  return (struct ut_pipe_news_of){r->clock, r->mul, r->den, r->samples};
}

uint64_t ut_pipe_hidden(void) {
  return atomic_load(&g_pipe.news.dropped);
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
  g_pipe.kind = UT_VIDEO;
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

static void* pipe_get(void) {
  pthread_mutex_lock(&g_pipe.lock);
  g_pipe.calls.get++;
  void* frame = pipe_claim();
  pthread_mutex_unlock(&g_pipe.lock);
  if (!frame) pipe_hook(&g_pipe.on_get, g_pipe.on_get_arg);
  return frame;
}

static bool pipe_idle(void) {
  bool idle = true;
  pthread_mutex_lock(&g_pipe.lock);
  for (int i = 0; i < g_pipe.count; i++) idle &= g_pipe.frames[i].state != UT_AWAY;
  pthread_mutex_unlock(&g_pipe.lock);
  return idle;
}

static int pipe_drop(void) {
  int dropped = 0;
  g_pipe.calls.drop++;
  for (int i = 0; i < g_pipe.count; i++) dropped += g_pipe.frames[i].state == UT_AWAY;
  return dropped;
}

static int pipe_free(void) {
  g_pipe.calls.free++;
  return g_pipe.fail_free-- > 0 ? -EBUSY : 0;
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
  if (g_pipe.tx && !put) g_pipe.available(g_pipe.priv);
  pthread_mutex_unlock(&g_pipe.lock);
  if (put) pipe_hook(&g_pipe.on_put, g_pipe.on_put_arg);
  return ret;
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
    return pipe_free();                                               \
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
  }

#define UT_TX_PIPE(p, p_handle, frame_type)                                \
  UT_PIPE(p, p_handle, frame_type)                                         \
  struct st_tx_media_frame* p##_media_frame(void* frame) {                 \
    return &((struct ut_frame*)frame)->media;                              \
  }                                                                        \
  bool p##_idle(p_handle handle) {                                         \
    (void)handle;                                                          \
    return pipe_idle();                                                    \
  }                                                                        \
  int p##_drop_at_free(p_handle handle) {                                  \
    (void)handle;                                                          \
    return pipe_drop();                                                    \
  }                                                                        \
  int p##_update_destination(p_handle handle, struct st_tx_dest_info* d) { \
    (void)handle;                                                          \
    g_pipe.dest = *d;                                                      \
    return pipe_update_result();                                           \
  }

#define UT_RX_PIPE(p, p_handle, frame_type)                             \
  UT_PIPE(p, p_handle, frame_type)                                      \
  struct st_rx_media* p##_media(void* pipe) {                           \
    (void)pipe;                                                         \
    return &g_pipe.news;                                                \
  }                                                                     \
  struct st_rx_media_frame* p##_media_frame(void* frame) {              \
    return &((struct ut_frame*)frame)->arrival;                         \
  }                                                                     \
  int p##_update_source(p_handle handle, struct st_rx_source_info* s) { \
    (void)handle;                                                       \
    g_pipe.source = *s;                                                 \
    return pipe_update_result();                                        \
  }

static void pipe_video_frame(int i, enum st_frame_fmt fmt, uint32_t width,
                             uint32_t height, bool interlaced) {
  struct st_frame* f = &g_pipe.frames[i].u.video;

  f->addr[0] = g_pipe.frames[i].bytes;
  f->fmt = fmt;
  f->width = width;
  f->height = height;
  f->linesize[0] = st_frame_least_linesize(fmt, width, 0);
  f->buffer_size = f->data_size = st_frame_size(fmt, width, height, interlaced);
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
    pipe_video_frame(i, ops->input_fmt, ops->width, ops->height, ops->interlaced);
  return pipe;
}

st20p_rx_handle st20p_rx_create_media(mtl_handle mt, struct st20p_rx_ops* ops,
                                      const struct st_rx_media* media) {
  (void)mt;
  g_pipe.news = *media;
  g_pipe.st20p_rx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  g_pipe.event = ops->notify_event;
  void* pipe = pipe_create(false, ops->framebuff_cnt);
  for (int i = 0; pipe && i < g_pipe.count; i++)
    pipe_video_frame(i, ops->output_fmt, ops->width, ops->height, ops->interlaced);
  return pipe;
}

static void* pipe_audio_frames(void* pipe, uint32_t size) {
  g_pipe.kind = UT_AUDIO;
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
  g_pipe.event = ops->notify_event;
  return pipe_audio_frames(pipe_create(true, ops->framebuff_cnt), ops->framebuff_size);
}

st30p_rx_handle st30p_rx_create_media(mtl_handle mt, struct st30p_rx_ops* ops,
                                      const struct st_rx_media* media) {
  (void)mt;
  g_pipe.news = *media;
  g_pipe.st30p_rx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  return pipe_audio_frames(pipe_create(false, ops->framebuff_cnt), ops->framebuff_size);
}

static void* pipe_anc_frames(void* pipe, uint32_t size) {
  g_pipe.kind = UT_ANC;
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
  g_pipe.event = ops->notify_event;
  return pipe_anc_frames(pipe_create(true, ops->framebuff_cnt), ops->max_udw_buff_size);
}

st40p_rx_handle st40p_rx_create_media(mtl_handle mt, struct st40p_rx_ops* ops,
                                      const struct st_rx_media* media) {
  (void)mt;
  g_pipe.news = *media;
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

st22p_rx_handle st22p_rx_create_media(mtl_handle mt, struct st22p_rx_ops* ops,
                                      const struct st_rx_media* media) {
  (void)mt;
  g_pipe.news = *media;
  g_pipe.st22p_rx = *ops;
  g_pipe.priv = ops->priv;
  g_pipe.available = ops->notify_frame_available;
  g_pipe.event = ops->notify_event;
  return pipe_codestream_frames(pipe_create(false, ops->framebuff_cnt),
                                ops->max_codestream_size);
}
