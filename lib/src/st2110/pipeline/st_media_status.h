/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* The numbers of mtl_session_get_status(), read from the pipelines and their sessions. */

#ifndef _ST_LIB_PIPELINE_MEDIA_STATUS_HEAD_H_
#define _ST_LIB_PIPELINE_MEDIA_STATUS_HEAD_H_

#include "../st_main.h"
#include "experimental/mtl_session.h"

/* The numbers of a session, from its start. The counters below stay as they are for the
 * other users of the pipelines, which can reset them. */
struct st_media_status {
  struct mtl_leg_status leg[MTL_SESSION_PORT_MAX];
  uint64_t pkts_unrecovered;
  uint64_t pkts_no_buffer;
  /* RX */
  uint64_t frames_no_buffer;
  uint64_t frames_incomplete; /* also those that the program gets */
  uint64_t frames_codec;
  /* that the pipeline took. Read after frames_codec: a frame that goes on meanwhile must
   * not be missing here */
  uint64_t frames_ready;
};

/* Of an RX pipeline. Each counts before the store that hands the frame on. */
struct st_rx_media {
  _Atomic uint64_t ready;     /* frames of the session that the pipeline took */
  _Atomic uint64_t no_buffer; /* and that it had no room for */
  _Atomic uint64_t codec;     /* and that the plugin refused later */
};

static inline void st_rx_media_count(_Atomic uint64_t* counter) {
  atomic_fetch_add_explicit(counter, 1, memory_order_release);
}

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

static inline void st_tx_media_ports(const struct st_tx_user_stats* s,
                                     struct st_media_status* m) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    m->leg[i].pkts = ST_MEDIA_READ(s->port[i].packets);
    m->leg[i].bytes = ST_MEDIA_READ(s->port[i].bytes);
    m->leg[i].pkts_missing = MTL_NOT_COUNTED;
  }
  m->pkts_unrecovered = MTL_NOT_COUNTED;
  m->pkts_no_buffer = MTL_NOT_COUNTED;
}

static inline void st_rx_media_ports(const struct st_rx_user_stats* s,
                                     struct st_media_status* m) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    m->leg[i].pkts = ST_MEDIA_READ(s->port[i].packets);
    m->leg[i].bytes = ST_MEDIA_READ(s->port[i].bytes);
    m->leg[i].pkts_missing = ST_MEDIA_READ(s->port[i].lost_packets);
  }
  m->pkts_unrecovered = ST_MEDIA_READ(s->stat_pkts_unrecovered);
  m->pkts_no_buffer = MTL_NOT_COUNTED;
}

static inline void st_rx_media_frames(struct st_rx_media* r, struct st_media_status* m) {
  m->frames_no_buffer = atomic_load_explicit(&r->no_buffer, memory_order_relaxed);
  m->frames_codec = atomic_load_explicit(&r->codec, memory_order_acquire);
  m->frames_ready = atomic_load_explicit(&r->ready, memory_order_relaxed);
}

/* The session of st20p and st22p. */
static inline void st_rx_media_video(struct st_rx_media* r,
                                     const struct st_rx_video_session_impl* s,
                                     struct st_media_status* m) {
  st_rx_media_frames(r, m);
  if (s->has_pkt_lcore) {
    /* two cores write all counters of the session, and the second one leaves out the leg
     */
    for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
      m->leg[i].pkts = m->leg[i].bytes = m->leg[i].pkts_missing = MTL_NOT_COUNTED;
    m->pkts_unrecovered = m->pkts_no_buffer = MTL_NOT_COUNTED;
    m->frames_no_buffer = m->frames_incomplete = MTL_NOT_COUNTED;
    return;
  }
  st_rx_media_ports(&s->port_user_stats.common, m);
  /* once for each frame, as the session drops the rest of it as redundant */
  m->frames_no_buffer += ST_MEDIA_READ(s->port_user_stats.stat_slot_get_frame_fail);
  m->frames_incomplete = ST_MEDIA_READ(s->port_user_stats.stat_frames_incomplete);
}

#endif
