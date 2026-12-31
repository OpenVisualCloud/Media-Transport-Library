/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* mtl_session.h on top of the pipelines: it translates the configuration and the frame,
 * and the pipeline below does the work. It has no thread, no queue and no timing: for the
 * media time see st_media_time.h, for the end of a session "sessions" below. */

#include "st_session.h"

#include <fcntl.h>

#include "../../mt_util.h"
#include "../st_fmt.h"
#include "../st_tx_drain.h"
#include "st20_pipeline_tx.h"
#include "st22_pipeline_tx.h"
#include "st30_pipeline_tx.h"
#include "st40_pipeline_tx.h"

/* The default of the sessions. With 0 they take it too, but after they made a packet pool
 * that is too small for it, and the sender stops after about 1000 packets. */
#define SESSION_RETRANSMIT_PKTS (1024)
/* More frame structs than the pipeline has frames, see struct session_frame. */
#define SESSION_SPARE_FRAMES (64)
/* A handle is a place and a generation: never a pointer, and none comes back. */
#define SESSION_PLACE_BITS (12)
#define SESSION_PLACES (1u << SESSION_PLACE_BITS)

MT_TAILQ_HEAD(session_list, mtl_session_impl);
static pthread_mutex_t g_sessions_lock = PTHREAD_MUTEX_INITIALIZER;
static struct session_list g_sessions = TAILQ_HEAD_INITIALIZER(g_sessions);
static struct session_list g_sessions_gone = TAILQ_HEAD_INITIALIZER(g_sessions_gone);
static _Atomic(struct mtl_session_impl*) g_places[SESSION_PLACES];
static uint32_t g_num_places; /* used ones */
static _Atomic bool g_in_child;

/* ---- a child of fork() ---- */

static void session_on_fork(void) {
  atomic_store(&g_in_child, true);
}

static void session_watch_forks_once(void) {
#ifndef WINDOWSENV
  if (pthread_atfork(NULL, NULL, session_on_fork))
    warn("%s, a child of fork() will not find out\n", __func__);
#endif
}

void st_session_watch_forks(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, session_watch_forks_once);
}

bool st_session_in_child(void) {
  if (!atomic_load_explicit(&g_in_child, memory_order_relaxed)) return false;
  SESSION_BAD(
      "This is a child of fork(), and MTL runs only in the parent: start the child "
      "before "
      "mtl_open(), or use exec()");
  return true;
}

/* Before the frame goes on, so that a reader that sees it there sees the number too. */
static inline void session_count(_Atomic uint64_t* counter) {
  atomic_fetch_add_explicit(counter, 1, memory_order_release);
}

/* ---- the callbacks of the pipelines ---- */
/* In a tasklet, in the thread of a codec plugin, or in the one that gives a frame back
 * unsent. */

void st_session_poke(const struct mtl_session_impl* s) {
  uint64_t one = 1;

  /* the descriptor does not block. It is full only if nobody reads: then it is awake */
  if (s->wake_fd < 0 || write(s->wake_fd, &one, sizeof(one)) == sizeof(one)) return;
}

static int session_frame_available(void* priv) {
  struct mtl_session_impl* s = priv;

  mt_event_wake(&s->event, false);
  st_session_poke(s);
  return 0;
}

static void session_fail(struct mtl_session_impl* s) {
  atomic_store(&s->failed, true);
  mt_event_wake(&s->event, true);
  st_session_poke(s);
}

static bool session_on_kernel(const struct mtl_session_impl* s) {
  for (int i = 0; i < s->num_leg; i++)
    if (!mt_pmd_is_kernel_based(s->mt, mt_port_by_name(s->mt, s->cfg.port[i])))
      return false;
  return true;
}

static int session_event(void* priv, enum st_event event, void* args) {
  struct mtl_session_impl* s = priv;
  MTL_MAY_UNUSED(args);

  if (event == ST_EVENT_FATAL_ERROR) session_fail(s);
  /* the name is wrong: it had an error, and goes on with a new queue. A kernel port has
   * no other one, and session_watch.hung tells of it */
  if (event == ST_EVENT_RECOVERY_ERROR && !session_on_kernel(s))
    atomic_fetch_add_explicit(&s->restarts, 1, memory_order_relaxed);
  return 0;
}

/* ---- what the pipelines have in common ---- */

static void session_tx_port(const struct mtl_session_config* c, struct st_tx_port* p) {
  memset(p, 0, sizeof(*p));
  p->num_port = st_session_num_leg(c);
  p->payload_type = c->payload_type;
  for (int i = 0; i < RTE_MIN(p->num_port, MTL_SESSION_PORT_MAX); i++) {
    inet_pton(AF_INET, c->leg[i].ip, p->dip_addr[i]);
    snprintf(p->port[i], sizeof(p->port[i]), "%s", c->leg[i].port);
    p->udp_port[i] = c->leg[i].udp_port;
  }
}

static void session_rx_port(const struct mtl_session_config* c, struct st_rx_port* p) {
  memset(p, 0, sizeof(*p));
  p->num_port = st_session_num_leg(c);
  p->payload_type = c->payload_type;
  for (int i = 0; i < RTE_MIN(p->num_port, MTL_SESSION_PORT_MAX); i++) {
    inet_pton(AF_INET, c->leg[i].ip, p->ip_addr[i]);
    if (c->leg[i].source_ip[0])
      inet_pton(AF_INET, c->leg[i].source_ip, p->mcast_sip_addr[i]);
    snprintf(p->port[i], sizeof(p->port[i]), "%s", c->leg[i].port);
    p->udp_port[i] = c->leg[i].udp_port;
  }
}

static inline enum mtl_cause session_rx_cause(enum st_frame_status status) {
  return st_is_frame_complete(status) ? MTL_CAUSE_NONE : MTL_CAUSE_PACKET_LOSS;
}

/* Of video and audio: only a codestream can be shorter than the buffer. */
static int session_size_check(const struct mtl_session_impl* s,
                              const struct mtl_frame* f) {
  if (!st_frame_fmt_is_codestream(s->cfg.c.video.frame_fmt)) {
    if (f->data_size == f->buffer_size) return 0;
    return SESSION_BAD("frame.data_size is %zu: it must be buffer_size, %zu",
                       f->data_size, f->buffer_size);
  }
  if (!f->data_size || f->data_size > f->buffer_size)
    return SESSION_BAD("frame.data_size is %zu: it is 1 to buffer_size, %zu",
                       f->data_size, f->buffer_size);
  return 0;
}

/* The pipelines have the same functions under other names. */
#define SESSION_PIPE_CALLS(p, frame_type)                                   \
  static void* session_##p##_get(void* pipe) {                              \
    return p##_get_frame(pipe);                                             \
  }                                                                         \
  static int session_##p##_put(void* pipe, void* pipe_frame) {              \
    return p##_put_frame(pipe, (frame_type*)pipe_frame);                    \
  }                                                                         \
  static int session_##p##_abort(void* pipe, void* pipe_frame) {            \
    return p##_put_frame_abort(pipe, (frame_type*)pipe_frame);              \
  }                                                                         \
  static void session_##p##_status(void* pipe, struct st_media_status* m) { \
    p##_media_status(pipe, m);                                              \
  }                                                                         \
  static int session_##p##_free(void* pipe) {                               \
    return p##_free(pipe);                                                  \
  }

#define SESSION_TX_CALLS(p, frame_type)        \
  SESSION_PIPE_CALLS(p, frame_type)            \
  static int session_##p##_drop(void* pipe) {  \
    return p##_drop_at_free(pipe);             \
  }                                            \
  static bool session_##p##_idle(void* pipe) { \
    return p##_idle(pipe);                     \
  }

#define SESSION_TX_UPDATE(p)                                                        \
  static int session_##p##_update(void* pipe, const struct mtl_session_config* c) { \
    struct st_tx_port port;                                                         \
    struct st_tx_dest_info d;                                                       \
    session_tx_port(c, &port);                                                      \
    memset(&d, 0, sizeof(d));                                                       \
    memcpy(d.dip_addr, port.dip_addr, sizeof(d.dip_addr));                          \
    memcpy(d.udp_port, port.udp_port, sizeof(d.udp_port));                          \
    return p##_update_destination(pipe, &d);                                        \
  }

#define SESSION_RX_UPDATE(p)                                                        \
  static int session_##p##_update(void* pipe, const struct mtl_session_config* c) { \
    struct st_rx_port port;                                                         \
    struct st_rx_source_info d;                                                     \
    session_rx_port(c, &port);                                                      \
    memset(&d, 0, sizeof(d));                                                       \
    memcpy(d.ip_addr, port.ip_addr, sizeof(d.ip_addr));                             \
    memcpy(d.mcast_sip_addr, port.mcast_sip_addr, sizeof(d.mcast_sip_addr));        \
    memcpy(d.udp_port, port.udp_port, sizeof(d.udp_port));                          \
    return p##_update_source(pipe, &d);                                             \
  }

/* What all create functions do, and those of video. */
#define SESSION_COMMON_OPS(s, ops)                           \
  do {                                                       \
    (ops)->name = (s)->cfg.name;                             \
    (ops)->framebuff_cnt = (s)->cfg.c.frame_count;           \
    (ops)->priv = (s);                                       \
    (ops)->notify_frame_available = session_frame_available; \
  } while (0)
#define SESSION_VIDEO_OPS(s, ops)                      \
  do {                                                 \
    SESSION_COMMON_OPS(s, ops);                        \
    (ops)->width = (s)->cfg.c.video.width;             \
    (ops)->height = (s)->cfg.c.video.height;           \
    (ops)->fps = st_session_fps((s)->cfg.c.video.fps); \
    (ops)->interlaced = (s)->cfg.c.video.interlaced;   \
    (ops)->device = ST_PLUGIN_DEVICE_AUTO;             \
    (ops)->notify_event = session_event;               \
  } while (0)

/* The media time makes the start and the RTP timestamp, see st_media_time.h. */
#define SESSION_TX_FLAGS(P) (P##_TX_FLAG_USER_PACING | P##_TX_FLAG_USER_TIMESTAMP)

#define SESSION_PIPE_OPS(p)                                                         \
  .get = session_##p##_get, .put = session_##p##_put, .abort = session_##p##_abort, \
  .free = session_##p##_free, .update = session_##p##_update,                       \
  .create = session_create_##p, .status = session_##p##_status
#define SESSION_TX_OPS(p)                                                      \
  SESSION_PIPE_OPS(p), .drop = session_##p##_drop, .idle = session_##p##_idle, \
      .media = p##_media_frame
#define SESSION_RX_OPS(p) \
  SESSION_PIPE_OPS(p), .news = p##_media, .arrival = p##_media_frame

/* ---- video ---- */

SESSION_TX_CALLS(st20p_tx, struct st_frame)
SESSION_TX_UPDATE(st20p_tx)
SESSION_PIPE_CALLS(st20p_rx, struct st_frame)
SESSION_RX_UPDATE(st20p_rx)

/* The watcher finds out when it was: a clock costs more than all else here. */
static void session_note_clock(struct mtl_session_impl* s, int64_t off) {
  uint32_t notes = atomic_load_explicit(&s->clock_notes, memory_order_relaxed);
  atomic_store_explicit(&s->clock_off, off, memory_order_relaxed);
  atomic_store_explicit(&s->clock_notes, notes + 1, memory_order_relaxed);
}

/* The RTP timestamp starts again after some hours: take the time nearest to its arrival.
 */
static void session_rx_time(struct mtl_session_impl* s, void* pipe_frame, uint32_t rtp,
                            struct mtl_frame* f) {
  const struct st_tx_media* m = &s->media;
  bool audio = s->cfg.c.media == MTL_SESSION_AUDIO;
  uint32_t clock = audio ? m->mul : ST10_VIDEO_SAMPLING_RATE_90K;
  struct st_rx_media_frame* a = s->ops->arrival(pipe_frame);
  uint64_t tick = st_tai_to_epoch(a->taken, clock, 1);

  st_rx_media_given(s->ops->news(s->pipe), a);
  f->arrival_time = a->taken;
  f->missing_before = a->missing;
  f->new_start = a->new_start;
  f->pkts_missing = a->pkts_missing;

  tick += (int32_t)(rtp - (uint32_t)tick);
  f->media_time = st_epoch_to_tai(tick, clock, 1);
  session_note_clock(s, (int64_t)(f->media_time - a->taken));
  if (audio) f->media_index = tick;
  if (audio || !m->mul) return; /* ANC without fps */

  f->media_index = st_tai_to_nearest_epoch(f->media_time, m->mul, m->den);
  /* a sender can round down, also twice, or to the nearest tick */
  if (tick + 1 - st_media_tick(f->media_index, m->mul, m->den) <= 2)
    f->media_time = st_epoch_to_tai(f->media_index, m->mul, m->den);
}

/* What an RX pipeline needs for this, from the settings of the media time. */
static struct st_rx_media session_rx_news(const struct mtl_session_impl* s) {
  const struct st_tx_media* m = &s->media;
  struct st_rx_media news;

  memset(&news, 0, sizeof(news));
  news.clock = m->frame_samples ? m->mul : ST10_VIDEO_SAMPLING_RATE_90K;
  news.mul = m->mul;
  news.den = m->den;
  news.samples = m->frame_samples;
  news.same_pkts =
      s->cfg.c.media == MTL_SESSION_VIDEO || s->cfg.c.media == MTL_SESSION_COMPRESSED;
  return news;
}

static void session_video_lines(const struct mtl_session_video* v, struct mtl_frame* f) {
  bool less = st_frame_fmt_get_sampling(v->frame_fmt) == ST_FRAME_SAMPLING_420;
  uint32_t lines = v->interlaced ? v->height / 2 : v->height;

  if (st_frame_fmt_is_codestream(v->frame_fmt)) {
    f->lines[0] = 1;
    return;
  }
  for (int i = 0; i < st_frame_fmt_planes(v->frame_fmt); i++)
    f->lines[i] = i && less ? lines / 2 : lines;
}

static void session_video_fill(struct mtl_session_impl* s, void* pipe_frame,
                               struct mtl_frame* f) {
  const struct st_frame* p = pipe_frame;
  struct st_frame planes;

  if (st_frame_fmt_planes(p->fmt) > 1 && !p->addr[1]) {
    /* without a conversion the pipeline knows only the first plane */
    planes = *p;
    st_frame_init_plane_single_src(&planes, p->addr[0], p->iova[0]);
    p = &planes;
  }
  memcpy(f->addr, p->addr, sizeof(f->addr));
  memcpy(f->linesize, p->linesize, sizeof(f->linesize));
  /* the pipeline gives half of a chroma line here */
  if (p->fmt == ST_FRAME_FMT_YUV420PLANAR8)
    f->linesize[1] = f->linesize[2] = p->linesize[0] / 2;
  f->buffer_size = p->buffer_size;
  session_video_lines(&s->cfg.c.video, f);
  f->data_size = f->buffer_size;
  f->second_field = p->second_field;
  if (session_is_tx(s)) return;
  f->data_size = p->data_size;
  f->cause = session_rx_cause(p->status);
  session_rx_time(s, pipe_frame, p->rtp_timestamp, f);
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) f->timing[i] = p->tp[i];
}

static void session_video_apply(const struct mtl_session_impl* s, void* pipe_frame,
                                const struct mtl_frame* f) {
  struct st_frame* p = pipe_frame;

  p->second_field = f->second_field;
  if (st_frame_fmt_is_codestream(s->cfg.c.video.frame_fmt)) p->data_size = f->data_size;
}

/* BPM has packets of one size, which V210 does not fill with whole groups of pixels. */
static enum st20_packing session_packing(const struct mtl_session_video* v) {
  struct st20_pgroup group = {0};

  st20_get_pgroup(v->wire_fmt, &group);
  if (v->packing == ST20_PACKING_BPM && group.size && ST_VIDEO_BPM_SIZE % group.size)
    return ST20_PACKING_GPM;
  return v->packing;
}

static void* session_create_st20p_tx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  struct st20p_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_tx_port(c, &ops.port);
  SESSION_VIDEO_OPS(s, &ops);
  ops.input_fmt = c->video.frame_fmt;
  ops.transport_fmt = c->video.wire_fmt;
  ops.transport_pacing = c->video.pacing;
  ops.transport_packing = session_packing(&c->video);
  ops.flags = SESSION_TX_FLAGS(ST20P);
  if (c->flags & MTL_SESSION_FLAG_RETRANSMIT) {
    ops.flags |= ST20P_TX_FLAG_ENABLE_RTCP;
    ops.rtcp.buffer_size = SESSION_RETRANSMIT_PKTS;
  }
  return st20p_tx_create_media(s->mt, &ops, &s->media);
}

static void* session_create_st20p_rx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  struct st20p_rx_ops ops;
  struct st_rx_media news = session_rx_news(s);

  memset(&ops, 0, sizeof(ops));
  session_rx_port(c, &ops.port);
  SESSION_VIDEO_OPS(s, &ops);
  ops.output_fmt = c->video.frame_fmt;
  ops.transport_fmt = c->video.wire_fmt;
  const struct mtl_init_params* p = mt_get_user_params(s->mt);
  if (p->num_dma_dev_port || (p->flags & MTL_FLAG_DMA_AUTO))
    ops.flags |= ST20P_RX_FLAG_DMA_OFFLOAD;
  if (c->flags & MTL_SESSION_FLAG_INCOMPLETE)
    ops.flags |= ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  if (c->flags & MTL_SESSION_FLAG_TIMING_PARSER)
    ops.flags |= ST20P_RX_FLAG_TIMING_PARSER_META;
  if (c->flags & MTL_SESSION_FLAG_RETRANSMIT) ops.flags |= ST20P_RX_FLAG_ENABLE_RTCP;
  return st20p_rx_create_media(s->mt, &ops, &news);
}

/* ---- compressed video ---- */

SESSION_TX_CALLS(st22p_tx, struct st_frame)
SESSION_TX_UPDATE(st22p_tx)
SESSION_PIPE_CALLS(st22p_rx, struct st_frame)
SESSION_RX_UPDATE(st22p_rx)

static void* session_create_st22p_tx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  struct st22p_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_tx_port(c, &ops.port);
  SESSION_VIDEO_OPS(s, &ops);
  ops.input_fmt = c->video.frame_fmt;
  ops.pack_type = ST22_PACK_CODESTREAM;
  ops.codec = c->codec.codec;
  ops.quality = c->codec.quality;
  ops.codestream_size = c->codec.codestream_size;
  ops.codec_thread_cnt = c->codec.threads;
  ops.flags = SESSION_TX_FLAGS(ST22P);
  if (c->codec.no_boxes) ops.flags |= ST22P_TX_FLAG_DISABLE_BOXES;
  if (c->flags & MTL_SESSION_FLAG_RETRANSMIT) {
    ops.flags |= ST22P_TX_FLAG_ENABLE_RTCP;
    ops.rtcp.buffer_size = SESSION_RETRANSMIT_PKTS;
  }
  return st22p_tx_create_media(s->mt, &ops, &s->media);
}

static void* session_create_st22p_rx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  struct st22p_rx_ops ops;
  struct st_rx_media news = session_rx_news(s);

  memset(&ops, 0, sizeof(ops));
  session_rx_port(c, &ops.port);
  SESSION_VIDEO_OPS(s, &ops);
  ops.output_fmt = c->video.frame_fmt;
  ops.pack_type = ST22_PACK_CODESTREAM;
  ops.codec = c->codec.codec;
  ops.max_codestream_size = c->codec.codestream_size;
  ops.codec_thread_cnt = c->codec.threads;
  if (c->codec.no_boxes) ops.flags |= ST22P_RX_FLAG_DISABLE_BOXES;
  if (c->flags & MTL_SESSION_FLAG_INCOMPLETE)
    ops.flags |= ST22P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  if (c->flags & MTL_SESSION_FLAG_RETRANSMIT) ops.flags |= ST22P_RX_FLAG_ENABLE_RTCP;
  return st22p_rx_create_media(s->mt, &ops, &news);
}

/* ---- audio ---- */

SESSION_TX_CALLS(st30p_tx, struct st30_frame)
SESSION_TX_UPDATE(st30p_tx)
SESSION_PIPE_CALLS(st30p_rx, struct st30_frame)
SESSION_RX_UPDATE(st30p_rx)

static void session_audio_fill(struct mtl_session_impl* s, void* pipe_frame,
                               struct mtl_frame* f) {
  const struct st30_frame* p = pipe_frame;

  f->addr[0] = p->addr;
  f->buffer_size = p->buffer_size;
  f->data_size = p->buffer_size;
  if (session_is_tx(s)) return;
  f->data_size = p->data_size;
  f->cause = session_rx_cause(p->status);
  session_rx_time(s, pipe_frame, p->rtp_timestamp, f);
}

static void* session_create_st30p_tx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  struct st30p_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_tx_port(c, &ops.port);
  SESSION_COMMON_OPS(s, &ops);
  ops.fmt = st_session_audio_fmt(&c->audio);
  ops.channel = c->audio.channels;
  ops.sampling = st_session_sampling(&c->audio);
  ops.ptime = st_session_ptime(&c->audio);
  ops.framebuff_size = st_session_buffer_size(c);
  ops.flags = ST30P_TX_FLAG_USER_PACING | ST30P_TX_FLAG_NOTIFY_EVENT;
  ops.notify_event = session_event;
  return st30p_tx_create_media(s->mt, &ops, &s->media);
}

static void* session_create_st30p_rx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  struct st30p_rx_ops ops;
  struct st_rx_media news = session_rx_news(s);

  memset(&ops, 0, sizeof(ops));
  session_rx_port(c, &ops.port);
  SESSION_COMMON_OPS(s, &ops);
  ops.fmt = st_session_audio_fmt(&c->audio);
  ops.channel = c->audio.channels;
  ops.sampling = st_session_sampling(&c->audio);
  ops.ptime = st_session_ptime(&c->audio);
  ops.framebuff_size = st_session_buffer_size(c);
  if (c->flags & MTL_SESSION_FLAG_INCOMPLETE)
    ops.flags |= ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  return st30p_rx_create_media(s->mt, &ops, &news);
}

/* ---- ancillary data ---- */

SESSION_TX_CALLS(st40p_tx, struct st40_frame_info)
SESSION_TX_UPDATE(st40p_tx)
SESSION_PIPE_CALLS(st40p_rx, struct st40_frame_info)
SESSION_RX_UPDATE(st40p_rx)

/* Without a gap: data did not fit or was wrong. */
static enum mtl_cause session_anc_damage(const void* pipe_frame) {
  const struct st40_frame_info* p = pipe_frame;
  if (st_is_frame_complete(p->status)) return MTL_CAUSE_NONE;
  return p->seq_discont ? MTL_CAUSE_PACKET_LOSS : MTL_CAUSE_BAD_DATA;
}

static void session_anc_fill(struct mtl_session_impl* s, void* pipe_frame,
                             struct mtl_frame* f) {
  const struct st40_frame_info* p = pipe_frame;

  f->addr[0] = p->udw_buff_addr;
  f->buffer_size = p->udw_buffer_size;
  f->data_size = 0;
  f->anc_meta = p->meta;
  f->second_field = p->second_field;
  if (session_is_tx(s)) return;
  f->data_size = p->udw_buffer_fill;
  f->anc_meta_num = p->meta_num;
  f->cause = session_anc_damage(p);
  if (!f->cause && !p->rtp_marker) f->cause = MTL_CAUSE_PACKET_LOSS;
  session_rx_time(s, pipe_frame, p->rtp_timestamp, f);
}

/* MTL would send a frame that is wrong here cut short, with bytes from behind its data,
 * or not at all, and say nothing. */
static int session_anc_check(const struct mtl_session_impl* s,
                             const struct mtl_frame* f) {
  const uint32_t most = ST_PKT_MAX_ETHER_BYTES - sizeof(struct st_rfc8331_anc_hdr);
  uint32_t bytes = 0;

  MTL_MAY_UNUSED(s);
  if (f->anc_meta_num > ST40_MAX_META)
    return SESSION_BAD("frame.anc_meta_num is %u: it is at most %d", f->anc_meta_num,
                       ST40_MAX_META);
  if (f->data_size > f->buffer_size)
    return SESSION_BAD("frame.data_size is %zu: buffer_size is %zu", f->data_size,
                       f->buffer_size);
  for (uint32_t i = 0; i < f->anc_meta_num; i++) {
    const struct st40_meta* m = &f->anc_meta[i];
    if (m->udw_size > UINT8_MAX)
      return SESSION_BAD("frame.anc_meta[%u].udw_size is %u: it is at most 255", i,
                         m->udw_size);
    if ((size_t)m->udw_offset + m->udw_size > f->data_size)
      return SESSION_BAD(
          "frame.anc_meta[%u] has its data at %u to %u, behind frame.data_size, %zu", i,
          m->udw_offset, m->udw_offset + m->udw_size, f->data_size);
    bytes += st40_rfc8331_payload_bytes(m->udw_size);
  }
  if (bytes > most)
    return SESSION_BAD(
        "frame.anc_meta needs %u bytes on the network: all of it goes into one packet "
        "of %u",
        bytes, most);
  return 0;
}

static void session_anc_apply(const struct mtl_session_impl* s, void* pipe_frame,
                              const struct mtl_frame* f) {
  struct st40_frame_info* p = pipe_frame;

  MTL_MAY_UNUSED(s);
  p->meta_num = f->anc_meta_num;
  p->udw_buffer_fill = f->data_size;
  p->second_field = f->second_field;
}

static void* session_create_st40p_tx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  struct st40p_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_tx_port(c, &ops.port);
  SESSION_COMMON_OPS(s, &ops);
  ops.fps = st_session_fps(c->anc.fps);
  ops.interlaced = c->anc.interlaced;
  ops.max_udw_buff_size = c->anc.max_size;
  ops.flags = SESSION_TX_FLAGS(ST40P) | ST40P_TX_FLAG_NOTIFY_EVENT;
  ops.notify_event = session_event;
  return st40p_tx_create_media(s->mt, &ops, &s->media);
}

static void* session_create_st40p_rx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  struct st40p_rx_ops ops;
  struct st_rx_media news = session_rx_news(s);

  memset(&ops, 0, sizeof(ops));
  session_rx_port(c, &ops.port);
  SESSION_COMMON_OPS(s, &ops);
  ops.interlaced = c->anc.interlaced;
  ops.max_udw_buff_size = c->anc.max_size;
  return st40p_rx_create_media(s->mt, &ops, &news);
}

/* ---- the media time ---- */

static void session_media_init(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg.c;
  const struct mtl_session_audio* a = &c->audio;
  bool anc = c->media == MTL_SESSION_ANC;
  struct mtl_rate fps = anc ? c->anc.fps : c->video.fps;

  if (c->media == MTL_SESSION_AUDIO)
    st_tx_media_init_audio(&s->media, a->sample_rate, a->packet_samples, a->frame_samples,
                           c->delay_ns);
  else if (fps.num)
    st_tx_media_init(&s->media, fps.num, fps.den,
                     anc ? c->anc.interlaced : c->video.interlaced, c->delay_ns);
  else /* RX of ANC */
    memset(&s->media, 0, sizeof(s->media));
}

/* What became of the frame, once. */
static void session_tell_result(struct mtl_session_impl* s, void* pipe_frame,
                                struct mtl_frame* f) {
  struct st_tx_media_frame* m = s->ops->media(pipe_frame);

  if (!m->news) return;
  m->news = false;
  f->cause = m->cause;
  f->media_index = m->index;
  f->media_time = st_epoch_to_tai(m->index, s->media.mul, s->media.den);
  if (m->time && !s->media.any && m->cause != MTL_CAUSE_CODEC)
    f->margin_ns = m->margin_ns;
  session_note_clock(s, m->cause == MTL_CAUSE_LATE ? f->margin_ns : 0);
}

/* The session below waits at most 1 s for the first packet, and a plugin needs time too.
 */
#define SESSION_AHEAD_NS (MTL_MS(900))

static int session_check_time(struct mtl_session_impl* s, const struct mtl_frame* f,
                              uint64_t media_time) {
  struct st_tx_media_frame m;

  if (media_time > INT64_MAX)
    return SESSION_BAD("media_time is %" PRIu64
                       ": it is ns since 1970, before the year "
                       "2262",
                       media_time);
  if (!media_time || s->media.any) return 0;
  st_tx_media_set(&s->media, &m, media_time);
  uint64_t now = mt_get_ptp_time(s->mt, MTL_PORT_P);
  uint64_t due = st_tx_media_due(&s->media, m.index);
  if (due > now + SESSION_AHEAD_NS) {
    /* a program that is a little early will wait: that is no wrong clock */
    if (due > now + 2 * MTL_NS_PER_S) session_note_clock(s, (int64_t)(due - now));
    return mt_set_last_error(-ERANGE,
                             "media_time plus delay_ns is %" PRIu64
                             " ms from now, and MTL waits at most 900: submit the frame "
                             "later%s",
                             (due - now) / MTL_MS(1),
                             due > now + 2 * MTL_NS_PER_S
                                 ? ". Is it of another clock than mtl_ptp_read_time()?"
                                 : "");
  }
  if (!s->media.interlaced || (m.index & 1) == f->second_field) return 0;
  return SESSION_BAD("frame.second_field is %s, but media_time is that of field %" PRIu64
                     ": the odd ones are the second fields",
                     f->second_field ? "true" : "false", m.index);
}

/* ---- the table of the pipelines ---- */

static const struct session_ops session_ops_of[MTL_SESSION_ANC + 1][MTL_SESSION_RX + 1] =
    {
        [MTL_SESSION_VIDEO][MTL_SESSION_TX] =
            {
                SESSION_TX_OPS(st20p_tx),
                .fill = session_video_fill,
                .check = session_size_check,
                .apply = session_video_apply,
            },
        [MTL_SESSION_VIDEO][MTL_SESSION_RX] =
            {
                SESSION_RX_OPS(st20p_rx),
                .fill = session_video_fill,
            },
        [MTL_SESSION_COMPRESSED][MTL_SESSION_TX] =
            {
                SESSION_TX_OPS(st22p_tx),
                .fill = session_video_fill,
                .check = session_size_check,
                .apply = session_video_apply,
            },
        [MTL_SESSION_COMPRESSED][MTL_SESSION_RX] =
            {
                SESSION_RX_OPS(st22p_rx),
                .fill = session_video_fill,
            },
        [MTL_SESSION_AUDIO][MTL_SESSION_TX] =
            {
                SESSION_TX_OPS(st30p_tx),
                .fill = session_audio_fill,
                .check = session_size_check,
            },
        [MTL_SESSION_AUDIO][MTL_SESSION_RX] =
            {
                SESSION_RX_OPS(st30p_rx),
                .fill = session_audio_fill,
            },
        [MTL_SESSION_ANC][MTL_SESSION_TX] =
            {
                SESSION_TX_OPS(st40p_tx),
                .fill = session_anc_fill,
                .check = session_anc_check,
                .apply = session_anc_apply,
            },
        [MTL_SESSION_ANC][MTL_SESSION_RX] =
            {
                SESSION_RX_OPS(st40p_rx),
                .fill = session_anc_fill,
                .damage = session_anc_damage,
            },
};

static int session_dup_wake_fd(int fd) {
#ifdef WINDOWSENV
  return mt_set_last_error(-ENOTSUP, "wake_fd is %d: Windows has no eventfd", fd);
#else
  int flags = fcntl(fd, F_GETFL);

  if (flags < 0) return SESSION_BAD("wake_fd is %d, which is not open", fd);
  /* without it a full descriptor would stop a core of MTL */
  if (!(flags & O_NONBLOCK))
    return SESSION_BAD(
        "wake_fd is %d without EFD_NONBLOCK: make it with "
        "eventfd(0, EFD_NONBLOCK)",
        fd);
  char path[64], kind[64];
  snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
  ssize_t len = readlink(path, kind, sizeof(kind) - 1);
  if (len > 0) {
    kind[len] = '\0';
    if (!strstr(kind, "[eventfd]"))
      return SESSION_BAD("wake_fd is %d, which is not an eventfd", fd);
  }
  int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (copy < 0) return mt_set_last_error(-EIO, "wake_fd: %s", strerror(errno));
  return copy;
#endif
}

/* ---- sessions ---- */

/* How a session ends. A handle names a place in a table and a generation, so an old one
 * is found by its number. session_impl.life counts the calls that run, and held the
 * frames of the program. mtl_session_free() stops the session, lets no new call in, waits
 * until the last call has left, and only then looks for frames: an acquire makes its
 * frame before it leaves. From there on nobody but the pipeline knows the session. */

static mtl_session_handle session_handle(const struct mtl_session_impl* s) {
  uint64_t generation = atomic_load_explicit(&s->life, memory_order_relaxed) >> 32;
  return (mtl_session_handle)(uintptr_t)(generation << SESSION_PLACE_BITS | s->place);
}

/* Without a text: also in a signal handler. */
static int session_try_enter(mtl_session_handle h, struct mtl_session_impl** session) {
  uint64_t value = (uintptr_t)h;
  struct mtl_session_impl* s =
      atomic_load_explicit(&g_places[value % SESSION_PLACES], memory_order_acquire);

  if (!s || atomic_load_explicit(&g_in_child, memory_order_relaxed)) return -EINVAL;
  uint64_t life = atomic_load_explicit(&s->life, memory_order_relaxed);
  do {
    if (life >> 32 != value >> SESSION_PLACE_BITS || (life & SESSION_LIFE_GONE))
      return -EINVAL;
    if (life & SESSION_LIFE_CLOSING) return -ECANCELED;
  } while (!atomic_compare_exchange_weak_explicit(
      &s->life, &life, life + 1, memory_order_acquire, memory_order_relaxed));
  *session = s;
  return 0;
}

int st_session_enter(mtl_session_handle h, struct mtl_session_impl** s) {
  int ret = session_try_enter(h, s);

  if (ret == -ECANCELED)
    return mt_set_last_error(ret, "Another thread frees the session");
  if (ret < 0 && !st_session_in_child())
    SESSION_BAD(h ? "The session was freed" : "The session is NULL");
  return ret;
}

void st_session_leave(struct mtl_session_impl* s) {
  uint64_t life = atomic_fetch_sub_explicit(&s->life, 1, memory_order_acq_rel);
  if (life & SESSION_LIFE_CLOSING) mt_event_wake(&s->event, true);
}

static int session_failed_error(void) {
  return mt_set_last_error(-EIO, "The session has failed: free it, and create a new one");
}

/* For a session without a name. */
static const char* const session_media[] = {
    [MTL_SESSION_VIDEO] = "video",
    [MTL_SESSION_COMPRESSED] = "compressed",
    [MTL_SESSION_AUDIO] = "audio",
    [MTL_SESSION_ANC] = "anc",
};

/* The oldest one that is gone and large enough, or a new one. */
static struct mtl_session_impl* session_alloc(mtl_handle mt,
                                              const struct st_session_config* cfg) {
  struct mtl_session_impl* s;
  uint32_t capacity = rte_align32pow2(cfg->c.frame_count);
  size_t frames = capacity + SESSION_SPARE_FRAMES;

  mt_pthread_mutex_lock(&g_sessions_lock);
  MT_TAILQ_FOREACH(s, &g_sessions_gone, next) {
    if (s->capacity >= capacity) break;
  }
  if (s) {
    MT_TAILQ_REMOVE(&g_sessions_gone, s, next);
  } else if (g_num_places < SESSION_PLACES) {
    s = calloc(1, sizeof(*s) + frames * sizeof(s->frames[0]));
    struct session_opaque* opaques = calloc(2 * (size_t)capacity, sizeof(*opaques));
    if (!s || !opaques) {
      free(s);
      free(opaques);
      s = NULL;
    } else {
      s->opaques = opaques;
      s->place = g_num_places++;
      s->capacity = capacity;
      atomic_init(&s->life, SESSION_LIFE_GENERATION | SESSION_LIFE_GONE);
      mt_pthread_mutex_init(&s->update_lock, NULL);
      mt_pthread_mutex_init(&s->watch.lock, NULL);
      for (size_t i = 0; i < frames; i++) s->frames[i].session = s;
      atomic_store_explicit(&g_places[s->place], s, memory_order_release);
    }
  }
  if (s) {
    s->in_use = true;
    s->mt = mt;
    st_session_copy_config(&s->cfg, cfg);
    if (!s->cfg.name[0])
      snprintf(s->cfg.name, sizeof(s->cfg.name), "%s %s %u", session_media[cfg->c.media],
               session_is_tx(s) ? "tx" : "rx", s->place);
  }
  mt_pthread_mutex_unlock(&g_sessions_lock);
  return s;
}

/* It is not in g_sessions, and no call runs. */
static void session_recycle(struct mtl_session_impl* s) {
  uint64_t life = atomic_load_explicit(&s->life, memory_order_relaxed) >> 32;

  if (s->wake_fd >= 0) close(s->wake_fd);
  s->wake_fd = -1;
  life = life == UINT32_MAX ? 1 : life + 1;
  atomic_store_explicit(&s->life, life << 32 | SESSION_LIFE_GONE, memory_order_release);
  mt_pthread_mutex_lock(&g_sessions_lock);
  s->in_use = false;
  MT_TAILQ_INSERT_TAIL(&g_sessions_gone, s, next);
  mt_pthread_mutex_unlock(&g_sessions_lock);
}

int st_session_count(mtl_handle mt, char* name, size_t size) {
  int count = 0;

  mt_pthread_mutex_lock(&g_sessions_lock);
  for (uint32_t i = 0; i < g_num_places; i++) {
    struct mtl_session_impl* s = atomic_load_explicit(&g_places[i], memory_order_relaxed);
    if (!s->in_use || s->mt != mt) continue;
    if (!count++) snprintf(name, size, "%s", s->cfg.name);
  }
  mt_pthread_mutex_unlock(&g_sessions_lock);
  return count;
}

int st_session_check_none(mtl_handle mt) {
  char name[ST_MAX_NAME_LEN];
  int count = st_session_count(mt, name, sizeof(name));

  if (!count) return 0;
  return mt_set_last_error(
      -EBUSY, "%d sessions are not freed, for example \"%s\": mtl_session_free() first",
      count, name);
}

void st_session_for_each(struct mtl_main_impl* impl,
                         void (*visit)(struct mtl_session_impl* s)) {
  struct mtl_session_impl* s;

  mt_pthread_mutex_lock(&g_sessions_lock);
  MT_TAILQ_FOREACH(s, &g_sessions, next) {
    if (s->mt == impl) visit(s);
  }
  mt_pthread_mutex_unlock(&g_sessions_lock);
}

/* An address that no packet can reach, however long MTL asks for it. */
static int session_check_route(struct mtl_main_impl* impl,
                               const struct mtl_session_config* c, int i, uint8_t* ip) {
  enum mtl_port port = mt_port_by_name(impl, c->leg[i].port);
  uint8_t* own = mt_sip_addr(impl, port);
  uint8_t* mask = mt_sip_netmask(impl, port);

  if (mt_is_lan_ip(ip, own, mask) || mt_ip_to_u32(mt_sip_gateway(impl, port))) return 0;
  return SESSION_BAD(
      "leg[%d].ip is \"%s\", which is not in the network of port %s, %u.%u.%u.%u/%d, and "
      "the port has no gateway",
      i, c->leg[i].ip, c->leg[i].port, own[0], own[1], own[2], own[3],
      __builtin_popcount(mt_ip_to_u32(mask)));
}

/* Ask for the receivers before the pipeline does, which then finds the answers: so each
 * session has its own time, no lock is held meanwhile, and the error is an own one. RX
 * with RETRANSMIT sends too. */
static int session_find_receivers(struct mtl_main_impl* impl,
                                  const struct mtl_session_config* c) {
  uint64_t start = mt_get_monotonic_time();
  struct rte_ether_addr mac;
  uint8_t ip[1][MTL_IP_ADDR_LEN];
  char port[1][MTL_PORT_MAX_LEN];

  if (c->dir == MTL_SESSION_RX && !(c->flags & MTL_SESSION_FLAG_RETRANSMIT)) return 0;
  for (int i = 0; i < st_session_num_leg(c); i++) {
    inet_pton(AF_INET, c->leg[i].ip, ip[0]);
    if (mt_is_multicast_ip(ip[0])) continue;
    int ret = session_check_route(impl, c, i, ip[0]);
    if (ret < 0) return ret;
    uint64_t gone = mt_get_monotonic_time() - start;
    uint64_t left = gone < c->arp_timeout_ns ? c->arp_timeout_ns - gone : 0;
    int ms = RTE_MIN(left / MTL_MS(1) + 1, (uint64_t)INT_MAX);
    snprintf(port[0], sizeof(port[0]), "%s", c->leg[i].port);
    mt_keep_errors();
    ret = mt_dst_macs(impl, 1, port, ip, NULL, 0, ms, &mac);
    const char* why = mt_kept_errors();
    if (ret >= 0) continue;
    if (mt_get_monotonic_time() - start < c->arp_timeout_ns)
      return mt_set_last_error(-EIO,
                               "leg[%d].ip is \"%s\", and MTL cannot send there: %s", i,
                               c->leg[i].ip, why[0] ? why : "the log says nothing");
    return mt_set_last_error(-ETIMEDOUT,
                             "leg[%d].ip is \"%s\", and nobody answers there for %" PRIu64
                             " ms: is the receiver on, and in the network of port %s?",
                             i, c->leg[i].ip, c->arp_timeout_ns / MTL_MS(1),
                             c->leg[i].port);
  }
  return 0;
}

static void session_reset(struct mtl_session_impl* s) {
  for (uint32_t i = 0; i < 2 * s->capacity; i++) {
    atomic_store_explicit(&s->opaques[i].memory, NULL, memory_order_relaxed);
    s->opaques[i].opaque = NULL;
  }
  atomic_store_explicit(&s->closing, false, memory_order_relaxed);
  for (int i = 0; i < MTL_CAUSE_SLOTS; i++)
    atomic_store_explicit(&s->frames_ended[i], 0, memory_order_relaxed);
  atomic_store_explicit(&s->frames_sent, 0, memory_order_relaxed);
  atomic_store_explicit(&s->taken, 0, memory_order_relaxed);
  atomic_store_explicit(&s->restarts, 0, memory_order_relaxed);
  atomic_store_explicit(&s->clock_off, 0, memory_order_relaxed);
  atomic_store_explicit(&s->clock_notes, 0, memory_order_relaxed);
  atomic_store_explicit(&s->starved, 0, memory_order_relaxed);
  atomic_store_explicit(&s->held, 0, memory_order_relaxed);
  atomic_store_explicit(&s->stopped, false, memory_order_relaxed);
  atomic_store_explicit(&s->failed, false, memory_order_relaxed);
  s->watch.start = 0;
  s->pipe = NULL;
}

int mtl_session_create(mtl_handle mt, const struct mtl_session_config* config,
                       mtl_session_handle* session) {
  struct mtl_main_impl* impl = mt;
  struct st_session_config cfg;
  struct mtl_session_impl* s;
  int wake_fd = -1;
  int ret;

  if (!session) return SESSION_BAD("session is NULL");
  *session = NULL;
  if (st_session_in_child()) return -EINVAL;
  if (!impl || impl->type != MT_HANDLE_MAIN)
    return SESSION_BAD("mt is not a handle of mtl_open() or mtl_init()");
  ret = st_session_read_config(impl, config, &cfg);
  if (ret < 0) return ret;
  ret = session_find_receivers(impl, &cfg.c);
  if (ret < 0) return ret;
  if (cfg.c.wake_fd) {
    wake_fd = session_dup_wake_fd(cfg.c.wake_fd);
    if (wake_fd < 0) return wake_fd;
  }

  s = session_alloc(mt, &cfg);
  if (!s) {
    if (wake_fd >= 0) close(wake_fd);
    return mt_set_last_error(
        -EIO, "No memory for the session, or there are %u sessions already",
        SESSION_PLACES);
  }
  session_reset(s);
  s->ops = &session_ops_of[cfg.c.media][cfg.c.dir];
  s->num_leg = st_session_num_leg(&s->cfg.c);
  s->wake_fd = wake_fd;
  session_media_init(s);
  s->media.ended = s->frames_ended;
  s->media.taken = &s->taken;
  st_session_watch_forks();

  mt_keep_errors();
  s->pipe = s->ops->create(s);
  const char* why = mt_kept_errors();
  if (!s->pipe) {
    session_recycle(s);
    ret = st_session_check_conversion(&cfg.c);
    if (ret < 0) return ret;
    return mt_set_last_error(-EIO, "MTL could not create the session. The log says: %s",
                             why[0] ? why : "nothing");
  }

  st_session_watch_init(s);
  mt_pthread_mutex_lock(&g_sessions_lock);
  atomic_fetch_and_explicit(&s->life, ~SESSION_LIFE_GONE, memory_order_release);
  MT_TAILQ_INSERT_TAIL(&g_sessions, s, next);
  mt_pthread_mutex_unlock(&g_sessions_lock);
  /* the frames of a sender are free from the start, and the pipeline does not tell */
  if (session_is_tx(s)) st_session_poke(s);
  *session = session_handle(s);
  return 0;
}

static void session_stop(struct mtl_session_impl* s) {
  atomic_store(&s->stopped, true);
  atomic_fetch_add(&s->stops, 1);
  mt_event_wake(&s->event, true);
  st_session_poke(s);
}

/* In a signal handler: no lock, no text, no log, and errno stays. */
int mtl_session_stop(mtl_session_handle h) {
  struct mtl_session_impl* s;
  int error = errno;
  int ret = 0;

  if (h) ret = session_try_enter(h, &s);
  if (h && !ret) {
    session_stop(s);
    st_session_leave(s);
  }
  errno = error;
  return ret == -ECANCELED ? 0 : ret; /* its free has stopped it */
}

int mtl_session_resume(mtl_session_handle h) {
  struct mtl_session_impl* s;
  int ret = st_session_enter(h, &s);

  if (ret < 0) return ret;
  if (atomic_load(&s->failed)) {
    ret = session_failed_error();
  } else {
    atomic_store(&s->stopped, false);
    st_session_poke(s); /* for what came meanwhile */
  }
  st_session_leave(s);
  return ret;
}

/* The port does not tell when it has the last packet, so this looks each ms. No
 * mt_sleep_ms(): it goes on after a signal, and with one each 50 us it never ends. And
 * not the event of the session: a new frame wakes one waiter, which must be an acquire.
 */
static int session_drain(struct mtl_session_impl* s, uint64_t timeout_ns) {
  struct mt_event never = {0};
  uint64_t start = mt_get_monotonic_time();

  if (!session_is_tx(s)) return 0;
  while (1) {
    if (atomic_load(&s->failed)) return session_failed_error();
    if (atomic_load(&s->life) & SESSION_LIFE_CLOSING)
      return mt_set_last_error(-ECANCELED, "Another thread frees the session");
    if (s->ops->idle(s->pipe)) return 0;
    if (mt_get_monotonic_time() - start >= timeout_ns) break;
    mt_event_wait(&never, 0, MTL_MS(1));
  }
  const char* reason = st_session_reason(s);
  return mt_set_last_error(-ETIMEDOUT, "Frames of \"%s\" are still under way%s%s",
                           s->cfg.name, reason ? ": " : "", reason ? reason : "");
}

int mtl_session_drain(mtl_session_handle h, uint64_t timeout_ns) {
  struct mtl_session_impl* s;

  if (!h) return 0;
  int ret = st_session_enter(h, &s);
  if (ret < 0) return ret;
  ret = session_drain(s, timeout_ns);
  st_session_leave(s);
  return ret;
}

/* The last call is this one, and no other comes in. */
static void session_wait_for_calls(struct mtl_session_impl* s) {
  while (1) {
    uint32_t read = mt_event_read(&s->event);
    if ((atomic_load(&s->life) & SESSION_LIFE_CALLS) == 1) return;
    mt_event_wait(&s->event, read, MTL_NS_PER_S);
  }
}

/* What does not leave within the moment that the free gives it is dropped. */
static int session_drop(struct mtl_session_impl* s) {
  uint64_t start = atomic_load_explicit(&s->taken, memory_order_relaxed);
  bool waits = start > mt_get_ptp_time(s->mt, MTL_PORT_P) + ST_TX_FLUSH_MIN_NS;

  return s->ops->drop(s->pipe) + waits;
}

static int session_free(struct mtl_session_impl* s) {
  int dropped = 0;

  session_stop(s);
  atomic_store(&s->closing, true);
  session_wait_for_calls(s);
  atomic_store(&s->closing, false);
  int held = atomic_load(&s->held);
  if (held)
    return mt_set_last_error(
        -EBUSY, "The session \"%s\" is stopped, but not freed: you hold %d of its frames",
        s->cfg.name, held);

  mt_pthread_mutex_lock(&g_sessions_lock);
  MT_TAILQ_REMOVE(&g_sessions, s, next);
  mt_pthread_mutex_unlock(&g_sessions_lock);
  if (session_is_tx(s)) dropped = session_drop(s);
  int ret = s->ops->free(s->pipe);
  if (ret < 0) {
    mt_pthread_mutex_lock(&g_sessions_lock);
    MT_TAILQ_INSERT_TAIL(&g_sessions, s, next);
    mt_pthread_mutex_unlock(&g_sessions_lock);
    return mt_set_last_error(-EBUSY, "The pipeline of the session \"%s\" is busy: %d",
                             s->cfg.name, ret);
  }
  if (dropped)
    warn(
        "%s, the last %d frames of \"%s\" were not sent: mtl_session_drain() waits for "
        "them\n",
        __func__, dropped, s->cfg.name);
  return 0;
}

int mtl_session_free(mtl_session_handle h) {
  struct mtl_session_impl* s;

  if (!h) return 0;
  int ret = st_session_enter(h, &s);
  if (ret == -ECANCELED) return mt_set_last_error(-EBUSY, "Another thread frees it");
  if (ret < 0) return ret;
  if (atomic_fetch_or(&s->life, SESSION_LIFE_CLOSING) & SESSION_LIFE_CLOSING) {
    st_session_leave(s);
    return mt_set_last_error(-EBUSY, "Another thread frees it");
  }
  ret = session_free(s);
  if (!ret) {
    session_recycle(s);
    return 0;
  }
  atomic_fetch_and(&s->life, ~SESSION_LIFE_CLOSING);
  st_session_leave(s);
  return ret;
}

static int session_update(struct mtl_session_impl* s,
                          const struct mtl_session_config* config) {
  struct st_session_config cfg;
  int ret = st_session_read_config(s->mt, config, &cfg);
  if (ret < 0) return ret;

  const char* field = st_session_fixed_field(&s->cfg.c, &cfg.c);
  if (field)
    return mt_set_last_error(
        -ENOTSUP, "An update cannot change %s: free the session and create a new one",
        field);
  if (atomic_load(&s->failed)) return session_failed_error();
  if (st_session_same_legs(&s->cfg.c, &cfg.c)) return 0;
  /* only here: an update that has begun must come to its end */
  mt_abort_with(&s->closing);
  ret = session_find_receivers(s->mt, &cfg.c);
  mt_abort_with(NULL);
  if (ret < 0) return ret;

  mt_keep_errors();
  ret = s->ops->update(s->pipe, &cfg.c);
  const char* why = mt_kept_errors();
  if (ret < 0) {
    /* one leg can have moved */
    bool back = s->ops->update(s->pipe, &s->cfg.c) >= 0;
    if (!back) session_fail(s);
    return mt_set_last_error(
        back ? -ENOTSUP : -EIO,
        "MTL could not change the addresses, and %s. The log says: %s",
        back ? "goes on with the old ones" : "could not go back: free the session",
        why[0] ? why : "nothing");
  }
  mt_pthread_mutex_lock(&s->watch.lock);
  for (int i = 0; i < s->num_leg; i++) {
    memcpy(s->cfg.ip[i], cfg.ip[i], sizeof(cfg.ip[i]));
    memcpy(s->cfg.source_ip[i], cfg.source_ip[i], sizeof(cfg.source_ip[i]));
    s->cfg.c.leg[i].udp_port = cfg.c.leg[i].udp_port;
  }
  mt_pthread_mutex_unlock(&s->watch.lock);
  st_session_watch_init(s);
  return 0;
}

int mtl_session_update(mtl_session_handle h, const struct mtl_session_config* config) {
  struct mtl_session_impl* s;
  int ret = st_session_enter(h, &s);

  if (ret < 0) return ret;
  mt_pthread_mutex_lock(&s->update_lock);
  ret = session_update(s, config);
  if (ret < 0 && atomic_load(&s->closing))
    ret = mt_set_last_error(-ECANCELED, "Another thread frees the session");
  mt_pthread_mutex_unlock(&s->update_lock);
  st_session_leave(s);
  return ret;
}

int st_session_check_size(size_t size, size_t least, size_t ours, const char* name) {
  if (size >= least && size <= SESSION_SIZE_MAX) return 0;
  return SESSION_BAD("size is %zu, but sizeof(struct %s) is %zu", size, name, ours);
}

void st_session_give(void* to, size_t size, const void* ours, size_t our_size) {
  memset(to, 0, size);
  memcpy(to, ours, RTE_MIN(size, our_size));
}

int mtl_session_get_info(mtl_session_handle h, struct mtl_session_info* info,
                         size_t size) {
  struct mtl_session_impl* s;
  struct mtl_session_info i;
  int ret;

  if (!info) return SESSION_BAD("info is NULL");
  ret = st_session_check_size(size, SESSION_INFO_SIZE_MIN, sizeof(i), "mtl_session_info");
  if (ret < 0) return ret;
  ret = st_session_enter(h, &s);
  if (ret < 0) return ret;
  const struct mtl_session_config* c = &s->cfg.c;
  const struct st_tx_media* m = &s->media;
  memset(&i, 0, sizeof(i));
  i.frame_count = c->frame_count;
  i.rate = mtl_rate_of(m->mul, m->den);
  i.index_step = m->frame_samples ? m->frame_samples : 1;
  i.buffer_size = st_session_buffer_size(c);
  if (m->any)
    i.delay_ns = MTL_DELAY_ANY;
  else
    i.delay_ns = m->frame_samples ? m->delay_ns : mtl_media_time(i.rate, m->delay_slots);
  for (int leg = 0; leg < s->num_leg; leg++) {
    enum mtl_port port = mt_port_by_name(s->mt, s->cfg.port[leg]);
    snprintf(i.leg[leg].port, sizeof(i.leg[leg].port), "%s", s->cfg.port[leg]);
    inet_ntop(AF_INET, mt_sip_addr(s->mt, port), i.leg[leg].ip, sizeof(i.leg[leg].ip));
  }
  st_session_leave(s);

  st_session_give(info, size, &i, sizeof(i));
  return 0;
}

void st_session_read_status(struct mtl_session_impl* s, struct mtl_session_status* t,
                            struct st_session_moves* moves) {
  struct st_media_status m;
  uint64_t bad = 0;

  memset(&m, 0, sizeof(m));
  /* from the end of the way to its start: a frame that goes on meanwhile is still under
   * way, and none is missing */
  t->frames_ok =
      atomic_load_explicit(&s->frames_ended[MTL_CAUSE_NONE], memory_order_acquire);
  for (int i = 1; i < MTL_CAUSE_SLOTS; i++) {
    t->frames_by_cause[i] =
        atomic_load_explicit(&s->frames_ended[i], memory_order_acquire);
    bad += t->frames_by_cause[i];
  }
  s->ops->status(s->pipe, &m);
  t->uncounted = m.uncounted;
  t->pkts_lost = m.pkts_lost;
  t->num_leg = s->num_leg;
  for (int i = 0; i < s->num_leg; i++) t->leg[i] = m.leg[i];
  memcpy(moves->arrived, m.arrived, sizeof(moves->arrived));
  moves->no_room = m.no_room;
  memcpy(moves->hung, m.hung, sizeof(moves->hung));
  t->restarts = atomic_load_explicit(&s->restarts, memory_order_relaxed) + m.restarts;
  if (session_is_tx(s)) {
    t->frames_total = atomic_load_explicit(&s->frames_sent, memory_order_relaxed);
  } else {
    /* these never came to this layer */
    uint64_t lost = m.frames_unseen;
    if (!(s->cfg.c.flags & MTL_SESSION_FLAG_INCOMPLETE)) lost += m.frames_incomplete;
    t->frames_by_cause[MTL_CAUSE_CODEC] += m.frames_codec;
    t->frames_by_cause[MTL_CAUSE_NO_BUFFER] += m.frames_no_buffer;
    t->frames_by_cause[MTL_CAUSE_PACKET_LOSS] += lost;
    bad += m.frames_codec + m.frames_no_buffer + lost;
    t->frames_total = m.frames_ready + m.frames_no_buffer + lost;
  }
  t->frames_bad = bad;
  t->frames_under_way = t->frames_total - t->frames_ok - bad;
}

/* ---- frames ---- */

/* The place for this memory, a new one at its first acquire. A session has no more memory
 * than capacity, so there is always one. */
static void** session_opaque(struct mtl_session_impl* s, void* memory) {
  uint32_t mask = 2 * s->capacity - 1;
  uint32_t i = (uint32_t)(((uintptr_t)memory >> 6) * UINT64_C(0x9e3779b97f4a7c15) >> 32);

  for (;; i++) {
    struct session_opaque* o = &s->opaques[i & mask];
    void* known = atomic_load_explicit(&o->memory, memory_order_relaxed);
    if (!known &&
        atomic_compare_exchange_strong_explicit(
            &o->memory, &known, memory, memory_order_relaxed, memory_order_relaxed))
      return &o->opaque;
    if (known == memory) return &o->opaque;
  }
}

/* The one that was free for the longest time. There are more than the pipeline has. */
static struct session_frame* session_new_frame(struct mtl_session_impl* s) {
  while (1) {
    uint32_t turn = atomic_fetch_add_explicit(&s->turn, 1, memory_order_relaxed);
    struct session_frame* f = &s->frames[turn % (s->capacity + SESSION_SPARE_FRAMES)];
    uint32_t state = SESSION_FRAME_FREE;
    if (atomic_compare_exchange_strong_explicit(&f->state, &state, SESSION_FRAME_FILLED,
                                                memory_order_acquire,
                                                memory_order_relaxed))
      return f;
  }
}

/* RX without INCOMPLETE: the program does not get this frame. */
static bool session_hides(struct mtl_session_impl* s, void* pipe_frame) {
  if (!s->ops->damage || (s->cfg.c.flags & MTL_SESSION_FLAG_INCOMPLETE)) return false;
  enum mtl_cause cause = s->ops->damage(pipe_frame);
  if (!cause) return false;
  session_count(&s->frames_ended[cause]);
  st_rx_media_dropped(s->ops->news(s->pipe), s->ops->arrival(pipe_frame));
  s->ops->put(s->pipe, pipe_frame);
  return true;
}

static bool session_all_held(const struct mtl_session_impl* s) {
  return atomic_load(&s->held) >= (int)s->cfg.c.frame_count;
}

/* An acquire that waits for a frame of its own program waits for ever. */
static void session_note_starved(struct mtl_session_impl* s) {
  if (!session_all_held(s) || atomic_load_explicit(&s->starved, memory_order_relaxed))
    return;
  atomic_store_explicit(&s->starved, mt_get_monotonic_time(), memory_order_relaxed);
}

static int session_nothing(struct mtl_session_impl* s) {
  if (session_all_held(s))
    return mt_set_last_error(-ETIMEDOUT,
                             "You hold all %u frames of \"%s\": release one, or take "
                             "more frame_count",
                             s->cfg.c.frame_count, s->cfg.name);
  const char* reason = st_session_reason(s);
  return mt_set_last_error(-ETIMEDOUT, "%s", reason ? reason : "Nothing came in time");
}

/* The next frame of the pipeline. */
static int session_get(struct mtl_session_impl* s, uint64_t timeout_ns, void** frame) {
  uint64_t start = timeout_ns ? mt_get_monotonic_time() : 0;
  uint32_t stops = atomic_load(&s->stops);
  uint32_t hidden = 0;

  while (1) {
    uint32_t read = mt_event_read(&s->event);
    if (atomic_load(&s->failed)) return session_failed_error();
    /* a resume that is under way can undo the stop of a free */
    if (atomic_load(&s->stopped) || atomic_load(&s->stops) != stops ||
        (atomic_load(&s->life) & SESSION_LIFE_CLOSING))
      return mt_set_last_error(-ECANCELED, "The session \"%s\" is stopped", s->cfg.name);
    *frame = s->ops->get(s->pipe);
    if (*frame && !session_hides(s, *frame)) break;
    /* A good one can be behind it, and wake_fd does not tell of it again. So look at all
     * that can be there, also without time. */
    bool hid = *frame != NULL;
    *frame = NULL;
    if (!hid) session_note_starved(s);
    if (hid && ++hidden < s->cfg.c.frame_count) continue;
    uint64_t gone = timeout_ns ? mt_get_monotonic_time() - start : 0;
    if (gone >= timeout_ns) return session_nothing(s);
    if (!hid) mt_event_wait(&s->event, read, timeout_ns - gone);
  }
  if (atomic_load_explicit(&s->starved, memory_order_relaxed))
    atomic_store_explicit(&s->starved, 0, memory_order_relaxed);
  return 0;
}

static int session_acquire(struct mtl_session_impl* s, struct mtl_frame** frame,
                           uint64_t timeout_ns) {
  void* pipe_frame = NULL;
  int ret = session_get(s, timeout_ns, &pipe_frame);
  if (ret < 0) return ret;

  atomic_fetch_add_explicit(&s->held, 1, memory_order_relaxed);
  struct session_frame* slot = session_new_frame(s);
  struct mtl_frame* f = &slot->frame;
  memset(f, 0, sizeof(*f));
  slot->pipe_frame = pipe_frame;
  s->ops->fill(s, pipe_frame, f);
  slot->opaque = session_opaque(s, f->addr[0]);
  f->opaque = *slot->opaque;
  if (session_is_tx(s))
    session_tell_result(s, pipe_frame, f);
  else
    session_count(&s->frames_ended[f->cause]);
  atomic_store_explicit(&slot->state, SESSION_FRAME_YOURS, memory_order_release);
  *frame = f;
  return 0;
}

int mtl_frame_acquire(mtl_session_handle h, struct mtl_frame** frame,
                      uint64_t timeout_ns) {
  struct mtl_session_impl* s;

  if (!frame) return SESSION_BAD("frame is NULL");
  *frame = NULL;
  int ret = st_session_enter(h, &s);
  if (ret < 0) return ret;
  ret = session_acquire(s, frame, timeout_ns);
  st_session_leave(s);
  return ret;
}

/* The pipeline sends its own memory, not what the program wrote into the frame. */
static int session_check_memory(struct mtl_session_impl* s, void* pipe_frame,
                                const struct mtl_frame* f) {
  struct mtl_frame own;
  const char* field = NULL;

  memset(&own, 0, sizeof(own));
  s->ops->fill(s, pipe_frame, &own);
  if (memcmp(f->addr, own.addr, sizeof(own.addr))) field = "addr";
  if (memcmp(f->linesize, own.linesize, sizeof(own.linesize))) field = "linesize";
  if (f->buffer_size != own.buffer_size) field = "buffer_size";
  if (f->anc_meta != own.anc_meta) field = "anc_meta";
  if (field)
    return SESSION_BAD(
        "frame.%s was changed: write into the memory of the frame, MTL sends no other",
        field);
  return 0;
}

int mtl_frame_submit(mtl_session_handle tx, struct mtl_frame* frame,
                     uint64_t media_time) {
  struct session_frame* slot = (struct session_frame*)frame;
  uint32_t state = SESSION_FRAME_YOURS;

  if (!tx || !frame) return SESSION_BAD("%s is NULL", tx ? "frame" : "tx");
  if (st_session_in_child()) return -EINVAL;
  switch (atomic_load_explicit(&slot->state, memory_order_acquire)) {
    case SESSION_FRAME_YOURS:
      break;
    case SESSION_FRAME_SUBMITTED:
      return SESSION_BAD("The frame was submitted already: MTL sends it once");
    default:
      return SESSION_BAD("The frame is not yours: it was released, or its session freed");
  }
  /* a session with a frame of the program is there, tx may be gone */
  struct mtl_session_impl* s = slot->session;
  if (tx != session_handle(s))
    return SESSION_BAD(
        "The frame is not of this session: copy it to a frame of this one");
  if (!session_is_tx(s)) return SESSION_BAD("tx is a receiver");
  if (atomic_load(&s->failed)) return session_failed_error();
  void* pipe_frame = slot->pipe_frame;
  int ret = session_check_memory(s, pipe_frame, frame);
  if (ret < 0) return ret;
  ret = s->ops->check(s, frame);
  if (ret < 0) return ret;
  ret = session_check_time(s, frame, media_time);
  if (ret < 0) return ret;
  if (s->ops->apply) s->ops->apply(s, pipe_frame, frame);
  st_tx_media_set(&s->media, s->ops->media(pipe_frame), media_time);
  if (!atomic_compare_exchange_strong_explicit(
          &slot->state, &state, SESSION_FRAME_SUBMITTED, memory_order_acq_rel,
          memory_order_relaxed))
    return SESSION_BAD("Another thread submitted or released the frame meanwhile");
  return 0;
}

int mtl_frame_release(struct mtl_frame* frame) {
  struct session_frame* slot = (struct session_frame*)frame;

  if (!frame) return 0;
  if (st_session_in_child()) return -EINVAL;
  uint32_t state = atomic_load_explicit(&slot->state, memory_order_relaxed);
  if (state == SESSION_FRAME_FREE || state == SESSION_FRAME_FILLED)
    return SESSION_BAD(
        "The frame is not yours: it was released before, or its session freed");
  /* what is needed of it, as another thread can acquire it when it is free */
  struct mtl_session_impl* s = slot->session;
  void* pipe_frame = slot->pipe_frame;
  void** opaque_of_memory = slot->opaque;
  void* opaque = frame->opaque;
  if (!atomic_compare_exchange_strong_explicit(&slot->state, &state, SESSION_FRAME_FREE,
                                               memory_order_acq_rel,
                                               memory_order_relaxed))
    return SESSION_BAD("Another thread submitted or released the frame meanwhile");

  /* before the put: then the pipeline can give it again */
  *opaque_of_memory = opaque;
  int ret;
  if (!session_is_tx(s)) {
    ret = s->ops->put(s->pipe, pipe_frame);
  } else if (state == SESSION_FRAME_SUBMITTED) {
    s->ops->media(pipe_frame)->given = mt_get_ptp_time(s->mt, MTL_PORT_P);
    session_count(&s->frames_sent);
    ret = s->ops->put(s->pipe, pipe_frame);
    if (ret < 0) session_count(&s->frames_ended[MTL_CAUSE_NOT_SENT]);
  } else {
    ret = s->ops->abort(s->pipe, pipe_frame);
  }
  if (ret < 0) mt_set_last_error(-EIO, "The pipeline did not take the frame back");
  /* the last access: mtl_session_free() can go on after it */
  atomic_fetch_sub_explicit(&s->held, 1, memory_order_release);
  return ret < 0 ? -EIO : 0;
}

const char* mtl_cause_text(enum mtl_cause cause) {
  static const char* const text[MTL_CAUSE_SLOTS] = {
      [MTL_CAUSE_NONE] = "ok",
      [MTL_CAUSE_LATE] = "too late",
      [MTL_CAUSE_SAME_TIME] = "same time as the frame before",
      [MTL_CAUSE_OVERLOAD] = "MTL was too slow",
      [MTL_CAUSE_NOT_SENT] = "not sent by the port",
      [MTL_CAUSE_NO_BUFFER] = "all frames were held by the program",
      [MTL_CAUSE_PACKET_LOSS] = "packets are missing",
      [MTL_CAUSE_BAD_DATA] = "wrong data",
      [MTL_CAUSE_CODEC] = "refused by the codec or converter",
  };

  bool known = (unsigned int)cause < MTL_CAUSE_SLOTS && text[cause];
  return known ? text[cause] : "unknown cause";
}
