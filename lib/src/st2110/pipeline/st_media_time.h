/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* The media time of the frames, only for mtl_session.h. A TX pipeline decides when a
 * frame leaves, or that it does not, at the moment at which its session asks for it. The
 * session below gets a start time (USER_PACING) and how far the RTP timestamp is away
 * from it (rtp_delta_ns). */

#ifndef _ST_LIB_PIPELINE_MEDIA_TIME_HEAD_H_
#define _ST_LIB_PIPELINE_MEDIA_TIME_HEAD_H_

#include "../st_tx_video_priv.h"
#include "experimental/mtl_session.h"
#include "st30_pipeline_api.h"
#include "st40_pipeline_api.h"
#include "st_pipeline_api.h"

/* A delay that a program made from rounded times is not a slot more. */
#define ST_MEDIA_DELAY_TOLERANCE_NS (1000)

/* Of one session. A slot is a frame start, of a field if interlaced. Audio has none: it
 * starts at any sample. */
struct st_tx_media {
  bool on;  /* the session is one of mtl_session.h */
  bool any; /* MTL_DELAY_ANY */
  bool interlaced;
  uint32_t mul, den; /* slots per second. Audio: the sampling rate over 1 */
  uint32_t delay_slots;
  uint32_t frame_samples; /* audio only, else 0 */
  uint32_t pkt_samples;
  uint64_t delay_ns;       /* audio */
  _Atomic uint64_t* ended; /* frames by enum mtl_cause: MTL_CAUSE_SLOTS */
  _Atomic uint64_t* taken; /* last_start, for the other threads */

  /* of the tasklet */
  uint64_t last_start; /* of the frame that the session took last */
  uint64_t next_start; /* audio: its end */
  uint64_t next_index; /* audio: the sample behind it */
};

/* Of one frame. The program has it until the put and after the frame is free again. */
struct st_tx_media_frame {
  uint64_t time;  /* of the submit, 0: the next free moment */
  uint64_t index; /* frame, field or first sample since the epoch. 0: not known yet */
  uint64_t given; /* TAI of the release */
  uint64_t ready; /* and at which the session could have it, behind a plugin */
  uint64_t tai;   /* what the session gets as the time of the frame */
  uint64_t start; /* of the first packet */
  /* the result, for the next get */
  bool news;
  enum mtl_cause cause;
  int64_t margin_ns;
};

/* What the session tells when it is done with a frame. */
static inline enum mtl_cause st_tx_media_sent(enum st_frame_status status) {
  return status == ST_FRAME_STATUS_DROPPED ? MTL_CAUSE_NOT_SENT : MTL_CAUSE_NONE;
}

/* The create functions of the pipelines, for a session of mtl_session.h. */
MT_PRIVATE st20p_tx_handle st20p_tx_create_media(mtl_handle mt, struct st20p_tx_ops* ops,
                                                 const struct st_tx_media* media);
MT_PRIVATE st22p_tx_handle st22p_tx_create_media(mtl_handle mt, struct st22p_tx_ops* ops,
                                                 const struct st_tx_media* media);
MT_PRIVATE st30p_tx_handle st30p_tx_create_media(mtl_handle mt, struct st30p_tx_ops* ops,
                                                 const struct st_tx_media* media);
MT_PRIVATE st40p_tx_handle st40p_tx_create_media(mtl_handle mt, struct st40p_tx_ops* ops,
                                                 const struct st_tx_media* media);
MT_PRIVATE struct st_tx_media_frame* st20p_tx_media_frame(void* pipe_frame);
MT_PRIVATE struct st_tx_media_frame* st22p_tx_media_frame(void* pipe_frame);
MT_PRIVATE struct st_tx_media_frame* st30p_tx_media_frame(void* pipe_frame);
MT_PRIVATE struct st_tx_media_frame* st40p_tx_media_frame(void* pipe_frame);

static inline void st_tx_media_init(struct st_tx_media* m, uint32_t mul, uint32_t den,
                                    bool interlaced, uint64_t delay_ns) {
  uint64_t period = (uint64_t)den * NS_PER_S; /* of mul slots */

  memset(m, 0, sizeof(*m));
  m->on = true;
  m->mul = mul;
  m->den = den;
  m->interlaced = interlaced;
  m->any = delay_ns == MTL_DELAY_ANY;
  if (m->any) return;
  m->delay_ns = delay_ns;
  if (delay_ns > ST_MEDIA_DELAY_TOLERANCE_NS)
    m->delay_slots =
        ((delay_ns - ST_MEDIA_DELAY_TOLERANCE_NS) * mul + period - 1) / period;
  if (interlaced) m->delay_slots += m->delay_slots & 1; /* a field keeps its parity */
}

static inline void st_tx_media_init_audio(struct st_tx_media* m, uint32_t rate,
                                          uint32_t pkt_samples, uint32_t frame_samples,
                                          uint64_t delay_ns) {
  st_tx_media_init(m, rate, 1, false, delay_ns);
  m->pkt_samples = pkt_samples;
  m->frame_samples = frame_samples;
}

/* The RTP timestamp of a frame of video or ANC, before the 32 bits: rounded down. */
static inline uint64_t st_media_tick(uint64_t index, uint32_t mul, uint32_t den) {
  return (uint64_t)((__uint128_t)index * den * ST10_VIDEO_SAMPLING_RATE_90K / mul);
}

/* The submit. */
static inline void st_tx_media_set(const struct st_tx_media* m,
                                   struct st_tx_media_frame* f, uint64_t time) {
  f->time = time;
  f->index = time ? st_tai_to_nearest_epoch(time, m->mul, m->den) : 0;
}

/* The start of the frame, or of the slot in which it leaves. */
static inline uint64_t st_tx_media_due(const struct st_tx_media* m, uint64_t index) {
  if (m->frame_samples) return st_epoch_to_tai(index, m->mul, m->den) + m->delay_ns;
  return st_epoch_to_tai(index + m->delay_slots, m->mul, m->den);
}

/* Before the store that hands the frame to the session. */
static inline void st_tx_media_ready(struct mtl_main_impl* impl,
                                     const struct st_tx_media* m,
                                     struct st_tx_media_frame* f) {
  if (m->on) f->ready = mt_get_ptp_time(impl, MTL_PORT_P);
}

/* Before the store that makes the frame free. */
static inline void st_tx_media_end(const struct st_tx_media* m,
                                   struct st_tx_media_frame* f, enum mtl_cause cause) {
  if (!m->on) return;
  f->cause = cause;
  f->news = true;
  atomic_fetch_add_explicit(&m->ended[cause], 1, memory_order_release);
}

/**
 * The session looks for a frame at TAI now, and this one is the first in the row.
 *
 * @param s     the session of video, NULL: ANC and audio
 * @param next  the slot behind the last one, from the meta of the session
 * @return      true: do not send it. The result is in f
 */
MT_PRIVATE bool st_tx_media_drop(struct st_tx_media* m, struct st_tx_media_frame* f,
                                 const struct st_tx_video_session_impl* s, uint64_t next,
                                 int parity, uint64_t now);

/* The session takes the frame. Returns the time for its meta. */
MT_PRIVATE uint64_t st_tx_media_take(struct st_tx_media* m,
                                     const struct st_tx_media_frame* f,
                                     uint64_t* rtp_delta_ns);

#endif
