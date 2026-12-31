/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* What mtl_session.h knows of a stream: the numbers of mtl_session_check(), read from the
 * pipelines and their sessions, and what an RX pipeline notes for each frame. */

#ifndef _ST_LIB_PIPELINE_MEDIA_STATUS_HEAD_H_
#define _ST_LIB_PIPELINE_MEDIA_STATUS_HEAD_H_

#include "../st_main.h"
#include "experimental/mtl_session.h"
#include "st30_pipeline_api.h"
#include "st40_pipeline_api.h"
#include "st_pipeline_api.h"

/* The numbers of a session, from its start. The counters below stay as they are for the
 * other users of the pipelines, which can reset them. */
struct st_media_status {
  struct mtl_leg_status leg[MTL_SESSION_PORT_MAX];
  bool uncounted; /* see mtl_session_status */
  /* TX: the port refuses all packets of the leg for 1 s, with its link up */
  bool hung[MTL_SESSION_PORT_MAX];
  /* RX */
  uint64_t arrived[MTL_SESSION_PORT_MAX]; /* packets that fit, also late ones */
  uint64_t pkts_lost;
  uint64_t frames_no_buffer;
  uint64_t frames_incomplete; /* also those that the program gets */
  uint64_t frames_unseen;
  uint64_t frames_codec;
  uint64_t no_room; /* moves if a frame finds no room */
  uint32_t restarts;
  /* that the pipeline took. Read after frames_codec: a frame that goes on meanwhile must
   * not be missing here */
  uint64_t frames_ready;
};

/* Frames or samples that did not come on a leg before the packet with this timestamp:
 * lost on the way, or the sender did not send them. */
struct st_rx_media_hole {
  uint32_t rtp;
  uint64_t lost;
  uint64_t paused;
};
#define ST_RX_MEDIA_HOLES (4)

/* The packets of one leg, to tell a sender that pauses from packets that are lost. */
struct st_rx_media_leg {
  bool seen;
  bool ended;   /* the newest packet was the last one of its frame */
  bool joined;  /* it was there at the last frame, so it knows what came since */
  uint32_t seq; /* the newest */
  uint32_t rtp;
  uint64_t time; /* when this rtp came, monotonic */
  uint32_t pkts; /* of this frame until now, and of the one before, by the numbers */
  uint32_t last_pkts;
  uint32_t had;      /* frames or samples after rtp that another leg brought */
  uint32_t max_pkts; /* of all frames: COMPRESSED has small and large ones */
  int holes;
  struct st_rx_media_hole hole[ST_RX_MEDIA_HOLES]; /* before frames that are not ready */
};

/* What the first packet after a jump of the RTP timestamps says, once for all legs. */
enum st_rx_media_jump {
  ST_RX_MEDIA_NO_JUMP = 0,
  ST_RX_MEDIA_PAUSE,         /* the numbers go on: the sender paused, nothing is lost */
  ST_RX_MEDIA_RESTART,       /* the numbers begin again */
  ST_RX_MEDIA_RESTART_AGAIN, /* on this leg too */
};

/* Of an RX pipeline. Each counts before the store that hands the frame on. */
struct st_rx_media {
  _Atomic uint64_t ready;       /* frames of the session that the pipeline took */
  _Atomic uint64_t no_buffer;   /* and that it had no room for */
  _Atomic uint64_t codec;       /* and that the plugin refused later */
  _Atomic uint64_t unseen;      /* that never came, by the RTP timestamps */
  _Atomic uint64_t dropped;     /* see st_rx_media_dropped() */
  _Atomic uint64_t unseen_pkts; /* the packets of these, for video. A guess */
  _Atomic uint32_t restarts;    /* new starts, but the first */

  /* only for a session of mtl_session.h, else clock is 0 */
  uint32_t clock;    /* of the RTP timestamps */
  uint32_t mul, den; /* frames per second, mul 0: not known. Audio: the rate over 1 */
  uint32_t samples;  /* audio only, else 0: of a frame */
  bool same_pkts;    /* video: each frame has about as many packets */
  /* of the tasklet */
  bool seen;
  uint32_t last_rtp;
  uint64_t last_time; /* monotonic */
  uint64_t last_taken;
  uint64_t gaps[3];      /* all missing frames, now and at the two frames before */
  uint64_t last_no_room; /* packets */
  struct st_rx_media_leg leg[MTL_SESSION_PORT_MAX];
  /* the newest jump, of all legs */
  bool jump_seen;
  bool jump_open;    /* no frame from behind it was ready yet */
  uint32_t jump_rtp; /* of the first packet behind it */
  bool restart_seen;
  bool restart_open; /* it is not counted yet */
  uint32_t restart_rtp;
};

/* Of one frame, in the order of arrival. */
struct st_rx_media_frame {
  uint64_t taken;   /* TAI of MTL at which the frame was ready */
  uint64_t missing; /* frames or samples before it */
  uint32_t pkts_missing;
  bool new_start;
};

/* What the session of the pipeline knows of a frame. */
struct st_rx_media_news {
  uint32_t rtp;
  uint32_t pkts_missing;
  uint64_t known;   /* a count of frames that were lost, as far as it knows */
  uint64_t no_room; /* a count of packets that had no frame */
};

static inline void st_rx_media_count(_Atomic uint64_t* counter) {
  atomic_fetch_add_explicit(counter, 1, memory_order_release);
}

MT_PRIVATE enum st_rx_media_jump st_rx_media_step(struct st_rx_media* r,
                                                  enum mtl_session_port s_port,
                                                  uint32_t seq, int bits, int32_t ahead,
                                                  uint32_t rtp, uint32_t samples);

/* In the tasklet, for each packet that fits, before the session takes it. seq has bits
 * bits. samples: of an audio packet, else 0. */
static inline enum st_rx_media_jump st_rx_media_packet(struct st_rx_media* r,
                                                       enum mtl_session_port s_port,
                                                       uint32_t seq, int bits,
                                                       uint32_t rtp, bool marker,
                                                       uint32_t samples) {
  struct st_rx_media_leg* leg = &r->leg[s_port];
  int32_t ahead =
      bits == 16 ? (int16_t)(uint16_t)(seq - leg->seq) : (int32_t)(seq - leg->seq);

  enum st_rx_media_jump jump = ST_RX_MEDIA_NO_JUMP;

  if (!leg->seen || rtp != leg->rtp) {
    jump = st_rx_media_step(r, s_port, seq, bits, ahead, rtp, samples);
  } else if (ahead > 0) {
    leg->pkts += ahead;
    leg->seq = seq;
  }
  if (seq == leg->seq) leg->ended = marker;
  return jump;
}

/* The program goes to another source: its first frame is a new start, and no restart.
 * With the lock of the session, after the last frame of the old source. */
MT_PRIVATE void st_rx_media_forget(struct st_rx_media* r);

/* In the tasklet, for each frame that the pipeline takes. */
MT_PRIVATE void st_rx_media_take(struct mtl_main_impl* impl, struct st_rx_media* r,
                                 const struct st_rx_media_news* news,
                                 struct st_rx_media_frame* f);
/* The program does not get this frame: it is missing before the next one. */
MT_PRIVATE void st_rx_media_dropped(struct st_rx_media* r,
                                    const struct st_rx_media_frame* f);
/* The next frame that the program gets: adds those. */
MT_PRIVATE void st_rx_media_given(struct st_rx_media* r, struct st_rx_media_frame* f);

/* Packets that a frame of total bytes misses. */
static inline uint32_t st_rx_media_pkts_missing(size_t total, size_t received,
                                                uint32_t pkts) {
  if (received >= total || !received) return 0;
  return ((total - received) * pkts + received - 1) / received;
}

/* The create functions of the pipelines, for a session of mtl_session.h. */
MT_PRIVATE st20p_rx_handle st20p_rx_create_media(mtl_handle mt, struct st20p_rx_ops* ops,
                                                 const struct st_rx_media* media);
MT_PRIVATE st22p_rx_handle st22p_rx_create_media(mtl_handle mt, struct st22p_rx_ops* ops,
                                                 const struct st_rx_media* media);
MT_PRIVATE st30p_rx_handle st30p_rx_create_media(mtl_handle mt, struct st30p_rx_ops* ops,
                                                 const struct st_rx_media* media);
MT_PRIVATE st40p_rx_handle st40p_rx_create_media(mtl_handle mt, struct st40p_rx_ops* ops,
                                                 const struct st_rx_media* media);
MT_PRIVATE struct st_rx_media* st20p_rx_media(void* pipe);
MT_PRIVATE struct st_rx_media* st22p_rx_media(void* pipe);
MT_PRIVATE struct st_rx_media* st30p_rx_media(void* pipe);
MT_PRIVATE struct st_rx_media* st40p_rx_media(void* pipe);
MT_PRIVATE struct st_rx_media_frame* st20p_rx_media_frame(void* pipe_frame);
MT_PRIVATE struct st_rx_media_frame* st22p_rx_media_frame(void* pipe_frame);
MT_PRIVATE struct st_rx_media_frame* st30p_rx_media_frame(void* pipe_frame);
MT_PRIVATE struct st_rx_media_frame* st40p_rx_media_frame(void* pipe_frame);

MT_PRIVATE void st20p_tx_media_status(st20p_tx_handle pipe, struct st_media_status* m);
MT_PRIVATE void st22p_tx_media_status(st22p_tx_handle pipe, struct st_media_status* m);
MT_PRIVATE void st30p_tx_media_status(st30p_tx_handle pipe, struct st_media_status* m);
MT_PRIVATE void st40p_tx_media_status(st40p_tx_handle pipe, struct st_media_status* m);
MT_PRIVATE void st20p_rx_media_status(st20p_rx_handle pipe, struct st_media_status* m);
MT_PRIVATE void st22p_rx_media_status(st22p_rx_handle pipe, struct st_media_status* m);
MT_PRIVATE void st30p_rx_media_status(st30p_rx_handle pipe, struct st_media_status* m);
MT_PRIVATE void st40p_rx_media_status(st40p_rx_handle pipe, struct st_media_status* m);

/* One tasklet writes each of these with a plain ++, so no count gets lost. A reader needs
 * no lock: each is one word. This is not true for a counter that two cores write. */
#define ST_MEDIA_READ(counter) __atomic_load_n(&(counter), __ATOMIC_RELAXED)

/* AUDIO and ANC can share a queue, and then its link. */
#define ST_TX_MEDIA_HUNG(s, m)                                                           \
  for (int i = 0; i < (s)->ops.num_port; i++) {                                          \
    const struct st_tx_link* link =                                                      \
        (s)->shared_queue[i] ? &(s)->mgr->tx_link[(s)->port_maps[i]] : &(s)->tx_link[i]; \
    (m)->hung[i] = ST_MEDIA_READ(link->hung);                                            \
  }

static inline void st_tx_media_ports(const struct st_tx_user_stats* s,
                                     struct st_media_status* m) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    m->leg[i].pkts = ST_MEDIA_READ(s->port[i].packets);
    m->leg[i].bytes = ST_MEDIA_READ(s->port[i].bytes);
  }
}

static inline void st_rx_media_ports(const struct st_rx_user_stats* s,
                                     const uint64_t* misfits, struct st_media_status* m) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    m->leg[i].pkts = ST_MEDIA_READ(s->port[i].packets);
    m->leg[i].bytes = ST_MEDIA_READ(s->port[i].bytes);
    m->leg[i].pkts_missing = ST_MEDIA_READ(s->port[i].lost_packets);
    m->leg[i].pkts_refused = ST_MEDIA_READ(misfits[i]);
    m->arrived[i] =
        m->leg[i].pkts + ST_MEDIA_READ(s->port[i].err_packets) - m->leg[i].pkts_refused;
  }
  m->pkts_lost = ST_MEDIA_READ(s->stat_pkts_unrecovered);
}

static inline void st_rx_media_frames(struct st_rx_media* r, struct st_media_status* m) {
  m->restarts = atomic_load_explicit(&r->restarts, memory_order_relaxed);
  m->frames_no_buffer = atomic_load_explicit(&r->no_buffer, memory_order_relaxed);
  m->frames_unseen = atomic_load_explicit(&r->unseen, memory_order_relaxed);
  m->frames_codec = atomic_load_explicit(&r->codec, memory_order_acquire);
  m->frames_ready = atomic_load_explicit(&r->ready, memory_order_relaxed);
}

/* The session of st20p and st22p. */
static inline void st_rx_media_video(struct st_rx_media* r,
                                     const struct st_rx_video_session_impl* s,
                                     struct st_media_status* m) {
  st_rx_media_frames(r, m);
  st_rx_media_ports(&s->port_user_stats.common, s->misfits, m);
  if (s->has_pkt_lcore) {
    /* two cores write all counters of the session, and the second one leaves out the leg
     */
    m->uncounted = true;
    m->no_room =
        m->frames_no_buffer + ST_MEDIA_READ(s->port_user_stats.stat_slot_get_frame_fail);
    m->frames_no_buffer = m->frames_unseen = m->pkts_lost = 0;
    memset(m->leg, 0, sizeof(m->leg));
    /* good enough to see that something comes, but not on which leg */
    m->arrived[0] += m->arrived[1] + m->frames_ready + m->no_room;
    m->arrived[1] = m->arrived[0];
    return;
  }
  /* the session guesses only for a frame of which something came */
  uint64_t unseen = atomic_load_explicit(&r->unseen_pkts, memory_order_relaxed);
  m->pkts_lost += unseen;
  for (int i = 0; i < s->ops.num_port; i++) m->leg[i].pkts_missing += unseen;
  /* once for each frame, as the session drops the rest of it as redundant */
  m->frames_no_buffer += ST_MEDIA_READ(s->port_user_stats.stat_slot_get_frame_fail);
  m->frames_incomplete = ST_MEDIA_READ(s->port_user_stats.stat_frames_incomplete);
}

static inline void st_rx_media_take_video(struct mtl_main_impl* impl,
                                          struct st_rx_media* r,
                                          const struct st_rx_video_session_impl* s,
                                          struct st_rx_media_news* news,
                                          struct st_rx_media_frame* f) {
  news->known = atomic_load_explicit(&r->no_buffer, memory_order_relaxed) +
                s->port_user_stats.stat_slot_get_frame_fail;
  /* else they come to the pipeline */
  if (!(s->ops.flags & ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME))
    news->known += s->port_user_stats.stat_frames_incomplete;
  st_rx_media_take(impl, r, news, f);
}

#endif
