/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* mtl_session.h on top of the pipelines: it translates the configuration and the frame,
 * and the pipeline below does the work. It has no thread, no queue and no timing: for the
 * media time see st_media_time.h. */

#include "st_session.h"

#include <fcntl.h>

#include "../../mt_util.h"
#include "../st_fmt.h"
#include "st_media_status.h"
#include "st_media_time.h"

/* The default of the sessions. With 0 they take it too, but after they made a packet pool
 * that is too small for it, and the sender stops after about 1000 packets. */
#define SESSION_RETRANSMIT_PKTS (1024)
/* A pipeline has one timeout for all threads. So if more than one waits, no wait is
 * longer than this, whatever timeout another thread sets. */
#define SESSION_SHARED_WAIT_NS (MTL_MS(10))
/* One thread alone: as the default of the pipelines. */
#define SESSION_WAIT_NS (ST_NS_PER_S)
/* users of a session that is gone */
#define SESSION_GONE (-1)

enum session_slot_state {
  SESSION_SLOT_FREE = 0, /* with the pipeline */
  SESSION_SLOT_YOURS,
  SESSION_SLOT_SUBMITTED, /* and still yours */
};

/* The pipelines own their frame structs, so each has a mtl_frame beside it. */
struct session_slot {
  struct mtl_frame frame; /* first: a mtl_frame is its slot */
  struct mtl_session_impl* session;
  _Atomic(void*) pipe_frame; /* the same one until the end of the session */
  _Atomic uint32_t state;
};

/* What differs between the pipelines. */
struct session_ops {
  void* (*create)(struct mtl_session_impl* s);
  void* (*get)(void* pipe);
  int (*put)(void* pipe, void* pipe_frame);
  int (*abort)(void* pipe, void* pipe_frame);
  int (*set_block_timeout)(void* pipe, uint64_t ns);
  int (*wake)(void* pipe); /* ends the wait of one get */
  int (*free)(void* pipe);
  int (*update)(void* pipe, const struct mtl_session_config* c);
  /* from the frame of the pipeline to that of the program */
  void (*fill)(struct mtl_session_impl* s, void* pipe_frame, struct mtl_frame* f);
  /* TX: and back, at the submit */
  int (*check)(const struct mtl_session_impl* s, const struct mtl_frame* f);
  void (*apply)(const struct mtl_session_impl* s, void* pipe_frame,
                const struct mtl_frame* f);             /* optional */
  struct st_tx_media_frame* (*media)(void* pipe_frame); /* TX */
  void (*status)(void* pipe, struct st_media_status* m);
  /* RX, optional: a damaged frame that the pipeline does not hold back by itself */
  enum mtl_cause (*damage)(const void* pipe_frame);
};

/* Never given back to the system: a call with a frame or a session that is gone must find
 * SESSION_SLOT_FREE and SESSION_GONE, and no memory of somebody else. */
struct mtl_session_impl {
  MT_TAILQ_ENTRY(mtl_session_impl) next;
  mtl_handle mt;
  struct mtl_session_config cfg; /* with all defaults filled in */
  int num_leg;
  struct st_tx_media media; /* only its settings: the TX pipeline has the rest */
  /* of mtl_session_get_status(). RX: frames that were acquired. TX: that came back */
  _Atomic uint64_t frames_ended[MTL_CAUSE_SLOTS];
  _Atomic uint64_t frames_damaged; /* RX: acquired */
  _Atomic uint64_t frames_sent;    /* TX: given to the pipeline, before frames_ended */
  char name[ST_MAX_NAME_LEN];
  const struct session_ops* ops;
  void* pipe;
  int wake_fd; /* a duplicate, or -1 */
  pthread_mutex_t update_lock;
  pthread_mutex_t wait_lock; /* of waiters and the timeout of the pipeline */
  int waiters;
  bool lost_legs; /* an update failed, and going back too: the pipeline has any address */
  _Atomic bool failed;
  _Atomic int users; /* calls that run and frames that the program holds */
  uint32_t capacity; /* of slots */
  struct session_slot slots[];
};

MT_TAILQ_HEAD(session_list, mtl_session_impl);
static pthread_mutex_t g_sessions_lock = PTHREAD_MUTEX_INITIALIZER;
static struct session_list g_sessions = TAILQ_HEAD_INITIALIZER(g_sessions);
static struct session_list g_sessions_gone = TAILQ_HEAD_INITIALIZER(g_sessions_gone);

static inline bool session_is_tx(const struct mtl_session_impl* s) {
  return s->cfg.dir == MTL_SESSION_TX;
}

/* Before the frame goes on, so that a reader that sees it there sees the number too. */
static inline void session_count(_Atomic uint64_t* counter) {
  atomic_fetch_add_explicit(counter, 1, memory_order_release);
}

static int session_set_failed_error(void) {
  return mt_set_last_error(-EIO, "The session has failed: free it, and create a new one");
}

/* ---- the callbacks of the pipelines ---- */
/* In a tasklet, in the thread of a codec plugin, or in the one that gives a frame back
 * unsent. */

static void session_wake(struct mtl_session_impl* s) {
  uint64_t one = 1;

  /* the descriptor does not block. It is full only if nobody reads: then it is awake */
  if (s->wake_fd >= 0 && write(s->wake_fd, &one, sizeof(one)) < 0)
    dbg("%s(%s), wake_fd is full\n", __func__, s->name);
}

static int session_frame_available(void* priv) {
  session_wake(priv);
  return 0;
}

static int session_event(void* priv, enum st_event event, void* args) {
  struct mtl_session_impl* s = priv;
  MTL_MAY_UNUSED(args);

  if (event == ST_EVENT_FATAL_ERROR) {
    atomic_store_explicit(&s->failed, true, memory_order_release);
    /* nobody waits during the create, and there is no pipeline yet */
    if (atomic_load_explicit(&s->users, memory_order_acquire) != SESSION_GONE) {
      /* a thread that begins its wait after this wake does not wait */
      mt_pthread_mutex_lock(&s->wait_lock);
      s->ops->set_block_timeout(s->pipe, 0);
      mt_pthread_mutex_unlock(&s->wait_lock);
      s->ops->wake(s->pipe);
    }
    session_wake(s);
  }
  return 0;
}

/* ---- what the pipelines have in common ---- */

static void session_tx_port(const struct mtl_session_config* c, struct st_tx_port* p) {
  memset(p, 0, sizeof(*p));
  p->num_port = st_session_num_leg(c);
  p->payload_type = c->payload_type;
  p->ssrc = c->ssrc;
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
  p->ssrc = c->ssrc;
  for (int i = 0; i < RTE_MIN(p->num_port, MTL_SESSION_PORT_MAX); i++) {
    inet_pton(AF_INET, c->leg[i].ip, p->ip_addr[i]);
    if (c->leg[i].source_ip[0])
      inet_pton(AF_INET, c->leg[i].source_ip, p->mcast_sip_addr[i]);
    snprintf(p->port[i], sizeof(p->port[i]), "%s", c->leg[i].port);
    p->udp_port[i] = c->leg[i].udp_port;
  }
}

static inline enum mtl_cause session_rx_cause(enum st_frame_status status) {
  if (st_is_frame_complete(status)) return MTL_CAUSE_NONE;
  return status == ST_FRAME_STATUS_CORRUPTED ? MTL_CAUSE_PACKET_LOSS : MTL_CAUSE_UNKNOWN;
}

/* Of video and audio: only a codestream can be shorter than the buffer. */
static int session_size_check(const struct mtl_session_impl* s,
                              const struct mtl_frame* f) {
  if (!st_frame_fmt_is_codestream(s->cfg.video.frame_fmt)) {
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
  static int session_##p##_set_block_timeout(void* pipe, uint64_t ns) {     \
    return p##_set_block_timeout(pipe, ns);                                 \
  }                                                                         \
  static int session_##p##_wake(void* pipe) {                               \
    return p##_wake_block(pipe);                                            \
  }                                                                         \
  static int session_##p##_free(void* pipe) {                               \
    return p##_free(pipe);                                                  \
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
    (ops)->framebuff_cnt = (s)->cfg.frame_count;             \
    (ops)->priv = (s);                                       \
    (ops)->notify_frame_available = session_frame_available; \
  } while (0)
#define SESSION_VIDEO_OPS(s, ops)                  \
  do {                                             \
    SESSION_COMMON_OPS(s, ops);                    \
    (ops)->width = (s)->cfg.video.width;           \
    (ops)->height = (s)->cfg.video.height;         \
    (ops)->fps = (s)->cfg.video.fps;               \
    (ops)->interlaced = (s)->cfg.video.interlaced; \
    (ops)->device = ST_PLUGIN_DEVICE_AUTO;         \
    (ops)->notify_event = session_event;           \
  } while (0)

/* The media time makes the start and the RTP timestamp, see st_media_time.h. */
#define SESSION_TX_FLAGS(P) \
  (P##_TX_FLAG_BLOCK_GET | P##_TX_FLAG_USER_PACING | P##_TX_FLAG_USER_TIMESTAMP)

#define SESSION_PIPE_OPS(p)                                                         \
  .get = session_##p##_get, .put = session_##p##_put, .abort = session_##p##_abort, \
  .set_block_timeout = session_##p##_set_block_timeout, .free = session_##p##_free, \
  .update = session_##p##_update, .create = session_create_##p,                     \
  .status = session_##p##_status, .wake = session_##p##_wake

/* ---- video ---- */

SESSION_PIPE_CALLS(st20p_tx, struct st_frame)
SESSION_TX_UPDATE(st20p_tx)
SESSION_PIPE_CALLS(st20p_rx, struct st_frame)
SESSION_RX_UPDATE(st20p_rx)

/* The RTP timestamp starts again after some hours: take the time nearest to now. */
static void session_rx_time(struct mtl_session_impl* s, uint32_t rtp,
                            struct mtl_frame* f) {
  const struct st_tx_media* m = &s->media;
  bool audio = s->cfg.media == MTL_SESSION_AUDIO;
  uint32_t clock = audio ? m->mul : ST10_VIDEO_SAMPLING_RATE_90K;
  uint64_t tick = st_tai_to_epoch(mt_get_ptp_time(s->mt, MTL_PORT_P), clock, 1);

  tick += (int32_t)(rtp - (uint32_t)tick);
  f->rtp_timestamp = rtp;
  f->media_time = st_epoch_to_tai(tick, clock, 1);
  if (audio) f->media_index = tick;
  if (audio || s->cfg.media == MTL_SESSION_ANC) return; /* ANC: fps is not known */

  f->media_index = st_tai_to_nearest_epoch(f->media_time, m->mul, m->den);
  /* a sender can round down, also twice, or to the nearest tick */
  if (tick + 1 - st_media_tick(f->media_index, m->mul, m->den) <= 2)
    f->media_time = st_epoch_to_tai(f->media_index, m->mul, m->den);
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
  /* the pipeline does not count the gaps */
  if (s->cfg.video.linesize) f->buffer_size = st_session_buffer_size(&s->cfg);
  f->data_size = f->buffer_size;
  f->second_field = p->second_field;
  if (session_is_tx(s)) return;
  if (!s->cfg.video.linesize) f->data_size = p->data_size;
  f->cause = session_rx_cause(p->status);
  session_rx_time(s, p->rtp_timestamp, f);
  f->pkts_arrived = p->pkts_total;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    f->pkts_recv[i] = p->pkts_recv[i];
    f->timing[i] = p->tp[i];
  }
}

static void session_video_apply(const struct mtl_session_impl* s, void* pipe_frame,
                                const struct mtl_frame* f) {
  struct st_frame* p = pipe_frame;

  p->second_field = f->second_field;
  if (st_frame_fmt_is_codestream(s->cfg.video.frame_fmt)) p->data_size = f->data_size;
}

/* The pipeline takes only a line that is longer than its content. */
static size_t session_transport_linesize(const struct mtl_session_config* c) {
  size_t least = st_frame_least_linesize(c->video.frame_fmt, c->video.width, 0);
  return c->video.linesize > least ? c->video.linesize : 0;
}

static void* session_create_st20p_tx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg;
  struct st20p_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_tx_port(c, &ops.port);
  SESSION_VIDEO_OPS(s, &ops);
  ops.input_fmt = c->video.frame_fmt;
  ops.transport_fmt = c->video.wire_fmt;
  ops.transport_pacing = c->video.pacing;
  ops.transport_packing = c->video.packing;
  ops.transport_linesize = session_transport_linesize(c);
  ops.flags = SESSION_TX_FLAGS(ST20P);
  if (c->flags & MTL_SESSION_FLAG_RETRANSMIT) {
    ops.flags |= ST20P_TX_FLAG_ENABLE_RTCP;
    ops.rtcp.buffer_size = SESSION_RETRANSMIT_PKTS;
  }
  return st20p_tx_create_media(s->mt, &ops, &s->media);
}

static void* session_create_st20p_rx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg;
  struct st20p_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_rx_port(c, &ops.port);
  SESSION_VIDEO_OPS(s, &ops);
  ops.output_fmt = c->video.frame_fmt;
  ops.transport_fmt = c->video.wire_fmt;
  ops.transport_linesize = session_transport_linesize(c);
  ops.flags = ST20P_RX_FLAG_BLOCK_GET;
  const struct mtl_init_params* p = mt_get_user_params(s->mt);
  if (p->num_dma_dev_port || (p->flags & MTL_FLAG_DMA_AUTO))
    ops.flags |= ST20P_RX_FLAG_DMA_OFFLOAD;
  if (c->flags & MTL_SESSION_FLAG_INCOMPLETE)
    ops.flags |= ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  if (c->flags & MTL_SESSION_FLAG_TIMING_PARSER)
    ops.flags |= ST20P_RX_FLAG_TIMING_PARSER_META;
  if (c->flags & MTL_SESSION_FLAG_RETRANSMIT) ops.flags |= ST20P_RX_FLAG_ENABLE_RTCP;
  return st20p_rx_create(s->mt, &ops);
}

/* ---- compressed video ---- */

SESSION_PIPE_CALLS(st22p_tx, struct st_frame)
SESSION_TX_UPDATE(st22p_tx)
SESSION_PIPE_CALLS(st22p_rx, struct st_frame)
SESSION_RX_UPDATE(st22p_rx)

static void* session_create_st22p_tx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg;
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
  const struct mtl_session_config* c = &s->cfg;
  struct st22p_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_rx_port(c, &ops.port);
  SESSION_VIDEO_OPS(s, &ops);
  ops.output_fmt = c->video.frame_fmt;
  ops.pack_type = ST22_PACK_CODESTREAM;
  ops.codec = c->codec.codec;
  ops.max_codestream_size = c->codec.codestream_size;
  ops.codec_thread_cnt = c->codec.threads;
  ops.flags = ST22P_RX_FLAG_BLOCK_GET;
  if (c->codec.no_boxes) ops.flags |= ST22P_RX_FLAG_DISABLE_BOXES;
  if (c->flags & MTL_SESSION_FLAG_INCOMPLETE)
    ops.flags |= ST22P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  if (c->flags & MTL_SESSION_FLAG_RETRANSMIT) ops.flags |= ST22P_RX_FLAG_ENABLE_RTCP;
  return st22p_rx_create(s->mt, &ops);
}

/* ---- audio ---- */

SESSION_PIPE_CALLS(st30p_tx, struct st30_frame)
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
  session_rx_time(s, p->rtp_timestamp, f);
}

static void* session_create_st30p_tx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg;
  struct st30p_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_tx_port(c, &ops.port);
  SESSION_COMMON_OPS(s, &ops);
  ops.fmt = c->audio.fmt;
  ops.channel = c->audio.channels;
  ops.sampling = c->audio.sampling;
  ops.ptime = c->audio.ptime;
  ops.framebuff_size = st_session_buffer_size(c);
  ops.flags = ST30P_TX_FLAG_BLOCK_GET | ST30P_TX_FLAG_USER_PACING;
  return st30p_tx_create_media(s->mt, &ops, &s->media);
}

static void* session_create_st30p_rx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg;
  struct st30p_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_rx_port(c, &ops.port);
  SESSION_COMMON_OPS(s, &ops);
  ops.fmt = c->audio.fmt;
  ops.channel = c->audio.channels;
  ops.sampling = c->audio.sampling;
  ops.ptime = c->audio.ptime;
  ops.framebuff_size = st_session_buffer_size(c);
  ops.flags = ST30P_RX_FLAG_BLOCK_GET;
  if (c->flags & MTL_SESSION_FLAG_INCOMPLETE)
    ops.flags |= ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  return st30p_rx_create(s->mt, &ops);
}

/* ---- ancillary data ---- */

SESSION_PIPE_CALLS(st40p_tx, struct st40_frame_info)
SESSION_TX_UPDATE(st40p_tx)
SESSION_PIPE_CALLS(st40p_rx, struct st40_frame_info)
SESSION_RX_UPDATE(st40p_rx)

/* Without a gap: data did not fit or was wrong. */
static enum mtl_cause session_anc_damage(const void* pipe_frame) {
  const struct st40_frame_info* p = pipe_frame;
  if (st_is_frame_complete(p->status)) return MTL_CAUSE_NONE;
  return p->seq_discont ? MTL_CAUSE_PACKET_LOSS : MTL_CAUSE_UNKNOWN;
}

static void session_anc_fill(struct mtl_session_impl* s, void* pipe_frame,
                             struct mtl_frame* f) {
  const struct st40_frame_info* p = pipe_frame;

  f->addr[0] = p->udw_buff_addr;
  f->buffer_size = p->udw_buffer_size;
  f->data_size = 0;
  f->anc_meta = p->meta;
  if (session_is_tx(s)) return;
  f->data_size = p->udw_buffer_fill;
  f->anc_meta_num = p->meta_num;
  f->second_field = p->second_field;
  f->cause = session_anc_damage(p);
  if (!f->cause && !p->rtp_marker) f->cause = MTL_CAUSE_UNKNOWN;
  session_rx_time(s, p->rtp_timestamp, f);
  f->pkts_arrived = p->pkts_total;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) f->pkts_recv[i] = p->pkts_recv[i];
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
}

static void* session_create_st40p_tx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg;
  struct st40p_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_tx_port(c, &ops.port);
  SESSION_COMMON_OPS(s, &ops);
  ops.fps = c->anc.fps;
  ops.interlaced = c->anc.interlaced;
  ops.max_udw_buff_size = c->anc.max_size;
  ops.flags = SESSION_TX_FLAGS(ST40P);
  return st40p_tx_create_media(s->mt, &ops, &s->media);
}

static void* session_create_st40p_rx(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg;
  struct st40p_rx_ops ops;

  memset(&ops, 0, sizeof(ops));
  session_rx_port(c, &ops.port);
  SESSION_COMMON_OPS(s, &ops);
  ops.interlaced = c->anc.interlaced;
  ops.max_udw_buff_size = c->anc.max_size;
  ops.flags = ST40P_RX_FLAG_BLOCK_GET;
  return st40p_rx_create(s->mt, &ops);
}

/* ---- the media time ---- */

static void session_media_init(struct mtl_session_impl* s) {
  const struct mtl_session_config* c = &s->cfg;
  const struct mtl_session_audio* a = &c->audio;
  bool anc = c->media == MTL_SESSION_ANC;
  uint32_t num, den;

  if (c->media == MTL_SESSION_AUDIO) {
    st_tx_media_init_audio(&s->media, st30_get_sample_rate(a->sampling),
                           st30_get_sample_num(a->ptime, a->sampling), a->frame_samples,
                           c->delay_ns);
    return;
  }
  st_fps_rational(anc ? c->anc.fps : c->video.fps, &num, &den);
  st_tx_media_init(&s->media, num, den, anc ? c->anc.interlaced : c->video.interlaced,
                   c->delay_ns);
}

/* What became of the frame, once. */
static void session_tell_result(const struct mtl_session_impl* s, void* pipe_frame,
                                struct mtl_frame* f) {
  struct st_tx_media_frame* m = s->ops->media(pipe_frame);

  if (!m->news) return;
  m->news = false;
  f->cause = m->cause;
  f->media_index = m->index;
  f->media_time = st_epoch_to_tai(m->index, s->media.mul, s->media.den);
  if (m->time && !s->media.any && m->cause != MTL_CAUSE_CODEC)
    f->margin_ns = m->margin_ns;
}

/* The session below waits 1 s for the first packet, which leaves a TR offset of ST
 * 2110-21 after the frame start: up to 3.5 ms, of 576 interlaced lines at 23.98 fields/s.
 */
#define SESSION_AHEAD_NS (ST_NS_PER_S - MTL_MS(4))

static int session_check_time(const struct mtl_session_impl* s, const struct mtl_frame* f,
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
  if (due > now + SESSION_AHEAD_NS)
    return mt_set_last_error(-ERANGE,
                             "media_time plus delay_ns is %" PRIu64
                             " ms from now, and MTL waits about 1000: submit the frame "
                             "later",
                             (due - now) / MTL_MS(1));
  if (!s->cfg.video.interlaced || (m.index & 1) == f->second_field) return 0;
  return SESSION_BAD("frame.second_field is %s, but media_time is that of field %" PRIu64
                     ": the odd ones are the second fields",
                     f->second_field ? "true" : "false", m.index);
}

/* ---- the table of the pipelines ---- */

static const struct session_ops session_ops_of[MTL_SESSION_ANC + 1][MTL_SESSION_RX + 1] =
    {
        [MTL_SESSION_VIDEO][MTL_SESSION_TX] =
            {
                SESSION_PIPE_OPS(st20p_tx),
                .media = st20p_tx_media_frame,
                .fill = session_video_fill,
                .check = session_size_check,
                .apply = session_video_apply,
            },
        [MTL_SESSION_VIDEO][MTL_SESSION_RX] =
            {
                SESSION_PIPE_OPS(st20p_rx),
                .fill = session_video_fill,
            },
        [MTL_SESSION_COMPRESSED][MTL_SESSION_TX] =
            {
                SESSION_PIPE_OPS(st22p_tx),
                .media = st22p_tx_media_frame,
                .fill = session_video_fill,
                .check = session_size_check,
                .apply = session_video_apply,
            },
        [MTL_SESSION_COMPRESSED][MTL_SESSION_RX] =
            {
                SESSION_PIPE_OPS(st22p_rx),
                .fill = session_video_fill,
            },
        [MTL_SESSION_AUDIO][MTL_SESSION_TX] =
            {
                SESSION_PIPE_OPS(st30p_tx),
                .media = st30p_tx_media_frame,
                .fill = session_audio_fill,
                .check = session_size_check,
            },
        [MTL_SESSION_AUDIO][MTL_SESSION_RX] =
            {
                SESSION_PIPE_OPS(st30p_rx),
                .fill = session_audio_fill,
            },
        [MTL_SESSION_ANC][MTL_SESSION_TX] =
            {
                SESSION_PIPE_OPS(st40p_tx),
                .media = st40p_tx_media_frame,
                .fill = session_anc_fill,
                .check = session_anc_check,
                .apply = session_anc_apply,
            },
        [MTL_SESSION_ANC][MTL_SESSION_RX] =
            {
                SESSION_PIPE_OPS(st40p_rx),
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
  if (copy < 0) return mt_set_last_error(-errno, "wake_fd: no descriptor is free");
  return copy;
#endif
}

/* ---- sessions ---- */

/* The oldest one that is gone and large enough, or a new one. */
static struct mtl_session_impl* session_alloc(uint32_t frame_count) {
  struct mtl_session_impl* s;

  mt_pthread_mutex_lock(&g_sessions_lock);
  MT_TAILQ_FOREACH(s, &g_sessions_gone, next) {
    if (s->capacity >= frame_count) break;
  }
  if (s) MT_TAILQ_REMOVE(&g_sessions_gone, s, next);
  mt_pthread_mutex_unlock(&g_sessions_lock);
  if (s) return s;

  s = calloc(1, sizeof(*s) + frame_count * sizeof(s->slots[0]));
  if (!s) return NULL;
  s->capacity = frame_count;
  atomic_init(&s->users, SESSION_GONE);
  mt_pthread_mutex_init(&s->update_lock, NULL);
  mt_pthread_mutex_init(&s->wait_lock, NULL);
  return s;
}

static void session_recycle(struct mtl_session_impl* s) {
  if (s->wake_fd >= 0) close(s->wake_fd);
  s->wake_fd = -1;
  mt_pthread_mutex_lock(&g_sessions_lock);
  MT_TAILQ_INSERT_TAIL(&g_sessions_gone, s, next);
  mt_pthread_mutex_unlock(&g_sessions_lock);
}

int st_session_count(mtl_handle mt, char* name, size_t size) {
  struct mtl_session_impl* s;
  int count = 0;

  mt_pthread_mutex_lock(&g_sessions_lock);
  MT_TAILQ_FOREACH(s, &g_sessions, next) {
    if (s->mt != mt) continue;
    if (!count++) snprintf(name, size, "%s", s->name);
  }
  mt_pthread_mutex_unlock(&g_sessions_lock);
  return count;
}

/* A call begins. False: the session is gone. */
static bool session_enter(struct mtl_session_impl* s) {
  int users = s ? atomic_load_explicit(&s->users, memory_order_relaxed) : SESSION_GONE;

  while (users != SESSION_GONE)
    if (atomic_compare_exchange_weak_explicit(&s->users, &users, users + 1,
                                              memory_order_acquire, memory_order_relaxed))
      return true;
  SESSION_BAD("The session is NULL, or it was freed");
  return false;
}

static void session_leave(struct mtl_session_impl* s) {
  atomic_fetch_sub_explicit(&s->users, 1, memory_order_release);
}

int mtl_session_create(mtl_handle mt, const struct mtl_session_config* config,
                       mtl_session_handle* session) {
  struct mtl_main_impl* impl = mt;
  struct mtl_session_config c = {0};
  struct mtl_session_impl* s;
  int wake_fd = -1;
  int ret;

  if (!session) return SESSION_BAD("session is NULL");
  *session = NULL;
  if (!impl || impl->type != MT_HANDLE_MAIN)
    return SESSION_BAD("mt is not a handle of mtl_open() or mtl_init()");
  ret = st_session_read_config(impl, config, &c);
  if (ret < 0) return ret;
  if (c.wake_fd) {
    wake_fd = session_dup_wake_fd(c.wake_fd);
    if (wake_fd < 0) return wake_fd;
  }

  s = session_alloc(c.frame_count);
  if (!s) {
    if (wake_fd >= 0) close(wake_fd);
    return mt_set_last_error(-ENOMEM, "No memory for the session");
  }
  for (uint32_t i = 0; i < s->capacity; i++) {
    struct session_slot* slot = &s->slots[i];
    memset(&slot->frame, 0, sizeof(slot->frame));
    slot->frame.index = i;
    slot->session = s;
    atomic_store_explicit(&slot->pipe_frame, NULL, memory_order_relaxed);
  }
  s->mt = mt;
  s->cfg = c;
  s->ops = &session_ops_of[c.media][c.dir];
  s->num_leg = st_session_num_leg(&c);
  s->lost_legs = false;
  s->wake_fd = wake_fd;
  s->pipe = NULL;
  session_media_init(s);
  s->media.ended = s->frames_ended;
  for (int i = 0; i < MTL_CAUSE_SLOTS; i++)
    atomic_store_explicit(&s->frames_ended[i], 0, memory_order_relaxed);
  atomic_store_explicit(&s->frames_damaged, 0, memory_order_relaxed);
  atomic_store_explicit(&s->frames_sent, 0, memory_order_relaxed);
  atomic_store_explicit(&s->failed, false, memory_order_relaxed);
  snprintf(s->name, sizeof(s->name), "%s", c.name ? c.name : "");
  s->cfg.name = s->name[0] ? s->name : NULL;

  mt_keep_errors();
  s->pipe = s->ops->create(s);
  const char* why = mt_kept_errors();
  if (!s->pipe) {
    session_recycle(s);
    return mt_set_last_error(-EIO, "MTL could not create the session. The log says: %s",
                             why[0] ? why : "nothing");
  }

  mt_pthread_mutex_lock(&g_sessions_lock);
  MT_TAILQ_INSERT_TAIL(&g_sessions, s, next);
  mt_pthread_mutex_unlock(&g_sessions_lock);
  atomic_store_explicit(&s->users, 0, memory_order_release);
  /* the frames of a sender are free from the start, and the pipeline does not tell */
  if (session_is_tx(s)) session_wake(s);
  *session = s;
  return 0;
}

/* The timeout for the next get. A thread that comes later sets its own after this one,
 * and from then on no thread sets a long one. So timeout 0 never waits long. */
static void session_set_wait(struct mtl_session_impl* s, int new_waiters, uint64_t ns) {
  mt_pthread_mutex_lock(&s->wait_lock);
  if (atomic_load_explicit(&s->failed, memory_order_acquire)) ns = 0;
  s->waiters += new_waiters;
  uint64_t most = s->waiters > 1 ? SESSION_SHARED_WAIT_NS : SESSION_WAIT_NS;
  if (new_waiters >= 0) s->ops->set_block_timeout(s->pipe, RTE_MIN(ns, most));
  mt_pthread_mutex_unlock(&s->wait_lock);
}

static int session_wait(struct mtl_session_impl* s, uint64_t timeout_ns, void** frame) {
  uint64_t start = timeout_ns ? mt_get_monotonic_time() : 0;
  uint64_t left = timeout_ns;
  uint32_t dropped = 0;

  session_set_wait(s, 1, left);
  while (1) {
    if (atomic_load_explicit(&s->failed, memory_order_acquire)) {
      s->ops->wake(s->pipe); /* the event has woken only one thread */
      return session_set_failed_error();
    }
    *frame = s->ops->get(s->pipe);
    if (*frame) {
      if (!s->ops->damage || (s->cfg.flags & MTL_SESSION_FLAG_INCOMPLETE)) return 0;
      enum mtl_cause cause = s->ops->damage(*frame);
      if (!cause) return 0;
      session_count(&s->frames_ended[cause]);
      s->ops->put(s->pipe, *frame);
      /* A good one can be behind it, and wake_fd does not tell of it again. So look at
       * all that can be there, also without time. */
      dropped++;
    }
    if (!left && (!*frame || dropped >= s->cfg.frame_count)) {
      *frame = NULL;
      return -ETIMEDOUT;
    }
    uint64_t gone = mt_get_monotonic_time() - start;
    left = gone < timeout_ns ? timeout_ns - gone : 0;
    session_set_wait(s, 0, left);
  }
}

/* The next frame of the pipeline, after at most timeout_ns. */
static int session_get(struct mtl_session_impl* s, uint64_t timeout_ns, void** frame) {
  int ret = session_wait(s, timeout_ns, frame);
  session_set_wait(s, -1, 0);
  return ret;
}

/* A sender is done when all its frames are back. */
static int session_drain(struct mtl_session_impl* s, uint64_t timeout_ns) {
  uint64_t start = mt_get_monotonic_time();
  uint32_t n = 0;
  int ret = 0;

  while (n < s->cfg.frame_count) {
    uint64_t gone = mt_get_monotonic_time() - start;
    void* frame = NULL;
    ret = session_get(s, gone < timeout_ns ? timeout_ns - gone : 0, &frame);
    if (ret < 0) break;
    atomic_store_explicit(&s->slots[n++].pipe_frame, frame, memory_order_relaxed);
  }
  for (uint32_t i = 0; i < n; i++)
    s->ops->abort(s->pipe,
                  atomic_load_explicit(&s->slots[i].pipe_frame, memory_order_relaxed));
  /* the slots have lost their frames */
  for (uint32_t i = 0; i < s->cfg.frame_count; i++)
    atomic_store_explicit(&s->slots[i].pipe_frame, NULL, memory_order_relaxed);
  return ret < 0 ? -ETIMEDOUT : 0;
}

int mtl_session_free(mtl_session_handle s, uint64_t timeout_ns) {
  int users = 0;
  int drained = 0;
  int ret;

  if (!s) return SESSION_BAD("session is NULL");
  if (!atomic_compare_exchange_strong_explicit(
          &s->users, &users, SESSION_GONE, memory_order_acq_rel, memory_order_relaxed)) {
    if (users == SESSION_GONE) return SESSION_BAD("The session was freed already");
    return mt_set_last_error(
        -EBUSY, "The session \"%s\" is in use: %d frames are not released, or calls run",
        s->name, users);
  }

  if (session_is_tx(s)) drained = session_drain(s, timeout_ns);
  ret = s->ops->free(s->pipe);
  if (ret < 0) {
    atomic_store_explicit(&s->users, 0, memory_order_release);
    return mt_set_last_error(ret, "The pipeline of the session \"%s\" is busy", s->name);
  }
  mt_pthread_mutex_lock(&g_sessions_lock);
  MT_TAILQ_REMOVE(&g_sessions, s, next);
  mt_pthread_mutex_unlock(&g_sessions_lock);
  if (drained < 0)
    mt_set_last_error(drained, "Not all frames of the session \"%s\" came back in time",
                      s->name);
  session_recycle(s);
  return drained;
}

static int session_update(struct mtl_session_impl* s,
                          const struct mtl_session_config* config) {
  struct mtl_session_config c;
  int ret = st_session_read_config(s->mt, config, &c);
  if (ret < 0) return ret;

  const char* field = st_session_fixed_field(&s->cfg, &c);
  if (field)
    return mt_set_last_error(
        -ENOTSUP, "An update cannot change %s: free the session and create a new one",
        field);
  if (atomic_load_explicit(&s->failed, memory_order_acquire))
    return session_set_failed_error();
  if (!s->lost_legs && st_session_same_legs(&s->cfg, &c)) return 0;

  mt_keep_errors();
  ret = s->ops->update(s->pipe, &c);
  const char* why = mt_kept_errors();
  if (ret < 0) {
    /* one leg can have moved */
    s->lost_legs = s->ops->update(s->pipe, &s->cfg) < 0;
    return mt_set_last_error(
        ret, "MTL could not change the addresses, and %s. The log says: %s",
        s->lost_legs ? "could not go back: update again, or free the session"
                     : "goes on with the old ones",
        why[0] ? why : "nothing");
  }
  s->lost_legs = false;
  /* not the port: mtl_session_get_info() reads it at the same time */
  for (int i = 0; i < s->num_leg; i++) {
    struct mtl_session_leg* leg = &s->cfg.leg[i];
    memcpy(leg->ip, c.leg[i].ip, sizeof(leg->ip));
    memcpy(leg->source_ip, c.leg[i].source_ip, sizeof(leg->source_ip));
    leg->udp_port = c.leg[i].udp_port;
  }
  return 0;
}

int mtl_session_update(mtl_session_handle s, const struct mtl_session_config* config) {
  if (!session_enter(s)) return -EINVAL;
  mt_pthread_mutex_lock(&s->update_lock);
  int ret = session_update(s, config);
  mt_pthread_mutex_unlock(&s->update_lock);
  session_leave(s);
  return ret;
}

int mtl_session_get_info(mtl_session_handle s, struct mtl_session_info* info,
                         size_t size) {
  struct mtl_session_info i;

  if (!info) return SESSION_BAD("info is NULL");
  if (size != sizeof(i))
    return SESSION_BAD(
        "size is %zu, but sizeof(struct mtl_session_info) is %zu in this MTL: build the "
        "program again with the header of this MTL",
        size, sizeof(i));
  if (!session_enter(s)) return -EINVAL;
  memset(&i, 0, sizeof(i));
  i.frame_count = s->cfg.frame_count;
  i.buffer_size = st_session_buffer_size(&s->cfg);
  for (int leg = 0; leg < s->num_leg; leg++) {
    enum mtl_port port = mt_port_by_name(s->mt, s->cfg.leg[leg].port);
    inet_ntop(AF_INET, mt_sip_addr(s->mt, port), i.src_ip[leg], sizeof(i.src_ip[leg]));
    if (leg == MTL_SESSION_PORT_P) i.numa_node = mt_socket_id(s->mt, port);
  }
  i.converts =
      s->cfg.media == MTL_SESSION_VIDEO &&
      !st_frame_fmt_equal_transport(s->cfg.video.frame_fmt, s->cfg.video.wire_fmt);
  session_leave(s);

  *info = i;
  return 0;
}

static void session_read_status(struct mtl_session_impl* s,
                                struct mtl_session_status* t) {
  struct st_media_status m;
  uint64_t gone = 0; /* of frames_total: neither under way nor on its way to you */

  for (uint32_t i = 0; i < s->cfg.frame_count; i++)
    if (atomic_load_explicit(&s->slots[i].state, memory_order_relaxed) !=
        SESSION_SLOT_FREE)
      t->frames_yours++;
  /* from the end of the way to its start: a frame that goes on meanwhile is still under
   * way, and none is missing */
  for (int i = 1; i < MTL_CAUSE_SLOTS; i++) {
    t->frames_lost[i] = atomic_load_explicit(&s->frames_ended[i], memory_order_acquire);
    gone += t->frames_lost[i];
  }
  t->frames_ok =
      atomic_load_explicit(&s->frames_ended[MTL_CAUSE_NONE], memory_order_acquire);
  t->frames_damaged = atomic_load_explicit(&s->frames_damaged, memory_order_acquire);
  gone += t->frames_ok + t->frames_damaged;
  s->ops->status(s->pipe, &m);
  t->pkts_unrecovered = m.pkts_unrecovered;
  t->pkts_no_buffer = m.pkts_no_buffer;
  t->num_leg = s->num_leg;
  for (int i = 0; i < s->num_leg; i++) t->leg[i] = m.leg[i];
  if (session_is_tx(s)) {
    t->frames_total = atomic_load_explicit(&s->frames_sent, memory_order_relaxed);
    t->frames_under_way = t->frames_total - gone;
    return;
  }

  t->frames_lost[MTL_CAUSE_CODEC] = m.frames_codec;
  t->frames_under_way = m.frames_ready - m.frames_codec - gone;
  /* these never came to the pipeline */
  t->frames_lost[MTL_CAUSE_NO_BUFFER] = m.frames_no_buffer;
  t->frames_total = m.frames_ready + m.frames_no_buffer;
  if (m.frames_no_buffer == MTL_NOT_COUNTED) t->frames_total = MTL_NOT_COUNTED;
  if (s->cfg.flags & MTL_SESSION_FLAG_INCOMPLETE) return;
  if (m.frames_incomplete == MTL_NOT_COUNTED) {
    t->frames_lost[MTL_CAUSE_PACKET_LOSS] = MTL_NOT_COUNTED;
    return;
  }
  t->frames_lost[MTL_CAUSE_PACKET_LOSS] += m.frames_incomplete;
  t->frames_total += m.frames_incomplete;
}

int mtl_session_get_status(mtl_session_handle s, struct mtl_session_status* status,
                           size_t size) {
  if (!status) return SESSION_BAD("status is NULL");
  if (size != sizeof(*status))
    return SESSION_BAD(
        "size is %zu, but sizeof(struct mtl_session_status) is %zu in this MTL: build "
        "the program again with the header of this MTL",
        size, sizeof(*status));
  if (!session_enter(s)) return -EINVAL;
  memset(status, 0, size);
  session_read_status(s, status);
  session_leave(s);
  return 0;
}

/* ---- frames ---- */

/* The slot beside a frame of the pipeline: a free one at the first time. */
static struct session_slot* session_slot_of(struct mtl_session_impl* s,
                                            void* pipe_frame) {
  for (uint32_t i = 0; i < s->cfg.frame_count; i++) {
    void* known = atomic_load_explicit(&s->slots[i].pipe_frame, memory_order_relaxed);
    if (!known && atomic_compare_exchange_strong_explicit(
                      &s->slots[i].pipe_frame, &known, pipe_frame, memory_order_relaxed,
                      memory_order_relaxed))
      return &s->slots[i];
    if (known == pipe_frame) return &s->slots[i];
  }
  return NULL; /* a pipeline has no more than frame_count */
}

static int session_acquire(struct mtl_session_impl* s, struct mtl_frame** frame,
                           uint64_t timeout_ns) {
  void* pipe_frame = NULL;
  int ret = session_get(s, timeout_ns, &pipe_frame);
  if (ret < 0) return ret;

  struct session_slot* slot = session_slot_of(s, pipe_frame);
  if (!slot) {
    s->ops->abort(s->pipe, pipe_frame);
    return mt_set_last_error(-EIO, "The pipeline has more frames than frame_count");
  }
  struct mtl_frame* f = &slot->frame;
  void* opaque = f->opaque;
  uint32_t index = f->index;
  memset(f, 0, sizeof(*f));
  f->opaque = opaque;
  f->index = index;
  s->ops->fill(s, pipe_frame, f);
  if (session_is_tx(s))
    session_tell_result(s, pipe_frame, f);
  else
    session_count(f->cause ? &s->frames_damaged : &s->frames_ended[MTL_CAUSE_NONE]);
  atomic_store_explicit(&slot->state, SESSION_SLOT_YOURS, memory_order_release);
  *frame = f;
  return 0;
}

int mtl_frame_acquire(mtl_session_handle s, struct mtl_frame** frame,
                      uint64_t timeout_ns) {
  if (!frame) return SESSION_BAD("frame is NULL");
  *frame = NULL;
  if (!session_enter(s)) return -EINVAL;
  int ret = session_acquire(s, frame, timeout_ns);
  if (ret < 0) session_leave(s); /* else the frame is a user until its release */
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
  struct session_slot* slot = (struct session_slot*)frame;
  uint32_t state = SESSION_SLOT_YOURS;

  if (!tx || !frame) return SESSION_BAD("%s is NULL", tx ? "frame" : "tx");
  switch (atomic_load_explicit(&slot->state, memory_order_acquire)) {
    case SESSION_SLOT_FREE:
      return SESSION_BAD("The frame is not yours: it was released, or its session freed");
    case SESSION_SLOT_SUBMITTED:
      return mt_set_last_error(-ENOTSUP,
                               "The frame was submitted already: this MTL sends it once");
  }
  /* a session with a frame of the program is there, tx may be gone */
  if (tx != slot->session) {
    if (!session_enter(tx)) return -EINVAL;
    session_leave(tx);
    return mt_set_last_error(
        -ENOTSUP, "The frame is of another session: copy it to a frame of this one");
  }
  if (!session_is_tx(tx)) return SESSION_BAD("tx is a receiver");
  if (atomic_load_explicit(&tx->failed, memory_order_acquire))
    return session_set_failed_error();
  void* pipe_frame = atomic_load_explicit(&slot->pipe_frame, memory_order_relaxed);
  int ret = session_check_memory(tx, pipe_frame, frame);
  if (ret < 0) return ret;
  ret = tx->ops->check(tx, frame);
  if (ret < 0) return ret;
  ret = session_check_time(tx, frame, media_time);
  if (ret < 0) return ret;
  if (tx->ops->apply) tx->ops->apply(tx, pipe_frame, frame);
  st_tx_media_set(&tx->media, tx->ops->media(pipe_frame), media_time);
  if (!atomic_compare_exchange_strong_explicit(
          &slot->state, &state, SESSION_SLOT_SUBMITTED, memory_order_acq_rel,
          memory_order_relaxed))
    return SESSION_BAD("Another thread submitted or released the frame meanwhile");
  return 0;
}

int mtl_frame_release(struct mtl_frame* frame) {
  struct session_slot* slot = (struct session_slot*)frame;

  if (!frame) return SESSION_BAD("frame is NULL");
  /* before the put: after it another thread can acquire the slot */
  uint32_t state =
      atomic_exchange_explicit(&slot->state, SESSION_SLOT_FREE, memory_order_acq_rel);
  if (state == SESSION_SLOT_FREE)
    return SESSION_BAD(
        "The frame is not yours: it was released before, or its session freed");

  struct mtl_session_impl* s = slot->session;
  void* pipe_frame = atomic_load_explicit(&slot->pipe_frame, memory_order_relaxed);
  int ret;
  if (!session_is_tx(s)) {
    ret = s->ops->put(s->pipe, pipe_frame);
  } else if (state == SESSION_SLOT_SUBMITTED) {
    session_count(&s->frames_sent);
    ret = s->ops->put(s->pipe, pipe_frame);
    if (ret < 0) session_count(&s->frames_ended[MTL_CAUSE_UNKNOWN]);
  } else {
    ret = s->ops->abort(s->pipe, pipe_frame);
  }
  if (ret < 0) mt_set_last_error(ret, "The pipeline did not take the frame back");
  session_leave(s);
  return ret;
}
