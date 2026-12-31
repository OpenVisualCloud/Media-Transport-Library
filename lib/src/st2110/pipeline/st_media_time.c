/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* When a frame with a media time leaves, or that it does not. */

#include "st_media_time.h"

/* Audio without a time goes on behind the frame before if it is less late than this, as
 * max_late_epochs of the session. */
#define ST_MEDIA_AUDIO_LATE_NS (MTL_NS_PER_S / 100)
/* The session waits at most so long. */
#define ST_MEDIA_AHEAD_NS (MTL_NS_PER_S)
/* MTL needs so long for a frame without a plugin. One that came later is late. */
#define ST_MEDIA_REACT_NS (MTL_MS(1) / 2)

/* The first packet of a slot, s: the session of video, NULL: ANC. */
static uint64_t st_tx_media_slot_start(const struct st_tx_media* m,
                                       const struct st_tx_video_session_impl* s,
                                       uint64_t slot) {
  return s ? tv_transmission_start_time(s, slot) : st_epoch_to_tai(slot, m->mul, m->den);
}

/* The slot that the session takes by itself: the one behind the last, or that of now if
 * this is later, or if the clock went back. */
static uint64_t st_tx_media_free_slot(const struct st_tx_media* m, uint64_t next,
                                      uint64_t now) {
  uint64_t slot = st_tai_to_epoch(now, m->mul, m->den);
  return next - slot <= m->mul / m->den + 2 ? next : slot;
}

/* As the session does without a time: behind the last frame, or at the packet time of
 * now. */
static uint64_t st_tx_media_free_audio(const struct st_tx_media* m, uint64_t now) {
  if (now < m->next_start + ST_MEDIA_AUDIO_LATE_NS &&
      m->next_start <= now + ST_MEDIA_AHEAD_NS)
    return m->next_start;
  return st_epoch_to_tai(st_tai_to_epoch(now, m->mul, m->pkt_samples), m->mul,
                         m->pkt_samples);
}

/* No time, too far ahead, or MTL_DELAY_ANY: it leaves at the next free moment and is
 * never late. parity: of the slot, -1: any. */
static void st_tx_media_plan_free(const struct st_tx_media* m,
                                  struct st_tx_media_frame* f,
                                  const struct st_tx_video_session_impl* s, uint64_t next,
                                  int parity, uint64_t now) {
  if (m->frame_samples) {
    /* at a sample, so that the ends of the frames do not drift */
    uint64_t sample = st_tai_to_nearest_epoch(
        st_tx_media_free_audio(m, now) - m->delay_ns, m->mul, m->den);
    f->tai = f->start = st_epoch_to_tai(sample, m->mul, m->den) + m->delay_ns;
    if (!f->time) f->index = sample;
  } else {
    uint64_t slot = st_tx_media_free_slot(m, next, now);
    if (m->interlaced && parity >= 0 && (slot & 1) != (uint64_t)parity) slot++;
    f->tai = st_epoch_to_tai(slot, m->mul, m->den);
    f->start = st_tx_media_slot_start(m, s, slot);
    if (!f->time) f->index = slot - m->delay_slots;
  }
  f->margin_ns = 0;
}

bool st_tx_media_drop(struct st_tx_media* m, struct st_tx_media_frame* f,
                      const struct st_tx_video_session_impl* s, uint64_t next, int parity,
                      uint64_t now) {
  uint64_t last; /* the last moment at which the session can take it */
  uint64_t behind;

  if (!f->time || m->any) {
    st_tx_media_plan_free(m, f, s, next, parity, now);
    return false;
  }

  f->tai = st_tx_media_due(m, f->index);
  f->start =
      m->frame_samples ? f->tai : st_tx_media_slot_start(m, s, f->index + m->delay_slots);
  last = f->start - (s ? st_tx_video_pacing_warmup_ns(&s->pacing) : 0);
  f->margin_ns = (int64_t)(last - f->ready);
  /* the time of the last frame, or in it. Also if it is late by now: this is why. */
  if (f->start == m->last_start ||
      (m->frame_samples && f->start > m->last_start && f->index < m->next_index)) {
    st_tx_media_end(m, f, MTL_CAUSE_SAME_TIME);
    return true;
  }
  /* The last frame is at most 1 s ahead. If it is more, the clock went back. */
  behind = m->last_start - f->start;
  if (behind <= ST_MEDIA_AHEAD_NS) {
    f->margin_ns = -(int64_t)behind;
    st_tx_media_end(m, f, MTL_CAUSE_LATE);
    return true;
  }
  if (last < now) {
    bool in_time = f->given && f->given + ST_MEDIA_REACT_NS <= last;
    f->margin_ns = (int64_t)(last - now);
    st_tx_media_end(m, f, in_time ? MTL_CAUSE_OVERLOAD : MTL_CAUSE_LATE);
    return true;
  }
  /* the submit has refused it, unless the clock went back since then */
  if (f->start - now > ST_MEDIA_AHEAD_NS)
    st_tx_media_plan_free(m, f, s, next, parity, now);
  return false;
}

uint64_t st_tx_media_take(struct st_tx_media* m, const struct st_tx_media_frame* f,
                          uint64_t* rtp_delta_ns) {
  uint64_t rtp_tai;

  if (m->frame_samples) {
    m->next_start = f->start + st_epoch_to_tai(m->frame_samples, m->mul, m->den);
    m->next_index = st_tai_to_nearest_epoch(f->start - m->delay_ns, m->mul, m->den) +
                    m->frame_samples;
    rtp_tai = st_epoch_to_tai(f->index, m->mul, m->den);
  } else {
    /* the tick is rounded down, and the session rounds this time to the same tick */
    const uint32_t clock = ST10_VIDEO_SAMPLING_RATE_90K;
    uint64_t tick = st_media_tick(f->index, m->mul, m->den);
    rtp_tai = st_muldiv_u64_round_closest(tick, MTL_NS_PER_S, clock);
  }
  m->last_start = f->start;
  atomic_store_explicit(m->taken, f->start, memory_order_relaxed);
  *rtp_delta_ns = rtp_tai - f->tai;
  return f->tai;
}
