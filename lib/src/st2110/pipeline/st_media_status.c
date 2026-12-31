/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* What is missing between two received frames. The RTP timestamps tell the time between
 * them, and the packet numbers if the sender sent something in it. */

#include "st_media_status.h"

/* In st_rx_media.dropped, above the frames or samples. */
#define ST_RX_MEDIA_NEW_START (UINT64_C(1) << 63)

/* From the last frame to this one, in frames or samples. 0: the same time, or an old
 * frame. */
static uint64_t st_rx_media_steps(const struct st_rx_media* r, int64_t ticks) {
  if (ticks <= 0) return 0;
  if (r->samples) return ticks;
  uint64_t frame = (uint64_t)r->clock * r->den; /* times mul: ticks from frame to frame */
  uint64_t all = (uint64_t)ticks * r->mul;
  /* a sender with a jitter does not lose a frame */
  if (all <= frame / 8 * 13) return 1;
  return (all + frame / 2) / frame;
}

/* The ticks from one timestamp to another, nearest to the time that has gone: it wraps
 * each few hours. */
static int64_t st_rx_media_since(const struct st_rx_media* r, uint32_t from,
                                 uint64_t gone_ns, uint32_t rtp) {
  int64_t gone = (int64_t)st_tai_to_epoch(gone_ns, r->clock, 1);
  return gone + (int32_t)(rtp - from - (uint32_t)gone);
}

/* a is at b or before it, and b is not of another clock */
static bool st_rx_media_reached(const struct st_rx_media* r, uint32_t a, uint32_t b) {
  int32_t ahead = mt_seq32_diff(a, b);
  return ahead <= 0 && ahead > -(int64_t)r->clock;
}

static void st_rx_media_note_hole(struct st_rx_media_leg* leg, uint32_t rtp,
                                  uint64_t lost, uint64_t paused) {
  if (leg->holes < ST_RX_MEDIA_HOLES)
    leg->hole[leg->holes++] = (struct st_rx_media_hole){.rtp = rtp};
  struct st_rx_media_hole* last = &leg->hole[leg->holes - 1];
  last->rtp = rtp;
  last->lost += lost;
  last->paused += paused;
}

/* The holes of this leg before the timestamp end, as one, and forget them. */
static struct st_rx_media_hole st_rx_media_take_holes(struct st_rx_media_leg* leg,
                                                      uint32_t end) {
  struct st_rx_media_hole all = {0};
  int n = 0;

  for (int i = 0; i < leg->holes; i++) {
    if (mt_seq32_diff(leg->hole[i].rtp, end) < 0) {
      all.lost += leg->hole[i].lost;
      all.paused += leg->hole[i].paused;
    } else {
      leg->hole[n++] = leg->hole[i];
    }
  }
  leg->holes = n;
  return all;
}

/* Of what is missing before the frame rtp, that which the sender sent. What one leg had
 * is not lost, so the leg with the smallest loss is right. One that is behind, or was not
 * there before, knows nothing. */
static uint64_t st_rx_media_lost(struct st_rx_media* r, uint32_t rtp, uint64_t missing) {
  uint64_t lost = missing, paused = 0;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    struct st_rx_media_leg* leg = &r->leg[i];
    if (!leg->seen) continue;
    bool joined = leg->joined;
    leg->joined = true;
    if (mt_seq32_diff(leg->rtp, rtp) < 0) {
      leg->had += RTE_MAX(r->samples, 1u);
      continue;
    }
    struct st_rx_media_hole hole =
        st_rx_media_take_holes(leg, rtp + RTE_MAX(r->samples, 1u));
    if (!joined) continue;
    lost = RTE_MIN(lost, hole.lost);
    paused = RTE_MAX(paused, hole.paused);
  }
  /* more is missing than the legs lost: it came, and no frame was made of it */
  return RTE_MAX(lost, missing - RTE_MIN(missing, paused));
}

/* The first packet of a leg, or one with another timestamp than the last. */
enum st_rx_media_jump st_rx_media_step(struct st_rx_media* r,
                                       enum mtl_session_port s_port, uint32_t seq,
                                       int bits, int32_t ahead, uint32_t rtp,
                                       uint32_t samples) {
  struct st_rx_media_leg* leg = &r->leg[s_port];
  uint64_t now = mt_get_monotonic_time();
  int64_t ticks = leg->seen ? st_rx_media_since(r, leg->rtp, now - leg->time, rtp) : 0;
  bool other_clock = ticks < -(int64_t)r->clock; /* st_rx_media_take() sees it */

  if (ticks < 0 && !other_clock) return ST_RX_MEDIA_NO_JUMP; /* late */
  if (!leg->seen || other_clock) {
    memset(leg, 0, sizeof(*leg));
    leg->seen = true;
    leg->seq = seq;
    leg->rtp = rtp;
    leg->time = now;
    leg->pkts = 1;
    return ST_RX_MEDIA_NO_JUMP;
  }

  uint32_t from = leg->rtp;
  uint32_t pkts = RTE_MAX(RTE_MAX(leg->pkts, leg->last_pkts), 1u);
  leg->max_pkts = RTE_MAX(leg->max_pkts, pkts);
  /* packets. 16 bits: a loss of more than half of the numbers looks as if they went back
   */
  uint64_t missing = ahead > 0 ? ahead - 1 : 0;
  uint64_t between = 0, lost = 0; /* frames or samples */
  uint64_t could = 0;             /* packets, if the sender sent all the time */
  /* a newer packet has a larger number. A step of the numbers that the time does not
   * explain is a new start too */
  bool restart = ahead <= 0;

  if (bits == 16 && (samples || r->mul)) {
    missing = (uint16_t)(ahead - 1);
    restart = false;
  }
  if (samples) {
    between = ticks > samples ? ticks - samples : 0;
    could = between / samples;
    lost = RTE_MIN(between, missing * samples);
    restart |= missing > could + 8;
  } else if (r->mul) {
    between = st_rx_media_steps(r, ticks);
    if (between) between--;
    could = between * pkts;
    /* ANC has frames of one packet and of many: each one can be a frame */
    lost = r->same_pkts ? missing / pkts : missing;
    /* they were behind the end of a frame, so they are of another one, a small one */
    if (missing && leg->ended) lost = RTE_MAX(lost, 1u);
    lost = RTE_MIN(lost, between);
    restart |= missing > (between + 2) * (r->same_pkts ? 2 : 8) * leg->max_pkts;
  }
  /* some are lost, and with so many in this time the numbers can have begun again at 0:
   * then nobody knows how many */
  if (missing && bits == 16 && could > UINT16_MAX) {
    lost = between;
    restart = false;
  }
  uint64_t paused = between - lost;
  lost -= RTE_MIN(lost, leg->had);
  leg->had = 0;
  leg->last_pkts = leg->pkts;
  leg->pkts = 1;
  leg->seq = seq;
  leg->rtp = rtp;
  leg->time = now;

  bool known = r->jump_seen && st_rx_media_reached(r, rtp, r->jump_rtp);
  if ((restart || between) && !known) {
    r->jump_seen = r->jump_open = true;
    r->jump_rtp = rtp;
  }
  if (restart) {
    leg->holes = 0;
    /* another leg told it, with an earlier packet or a later one */
    if (r->restart_seen && st_rx_media_reached(r, from, r->restart_rtp))
      return ST_RX_MEDIA_RESTART_AGAIN;
    r->restart_seen = r->restart_open = true;
    r->restart_rtp = rtp;
    return ST_RX_MEDIA_RESTART;
  }
  if (between) st_rx_media_note_hole(leg, rtp, lost, paused);
  return between && !missing && !known ? ST_RX_MEDIA_PAUSE : ST_RX_MEDIA_NO_JUMP;
}

/* As st_rx_media_since(), from the last frame. More than 1 s beside the time that has
 * gone: the sender began again, or set its clock. */
static bool st_rx_media_ticks(const struct st_rx_media* r, uint32_t rtp, uint64_t now,
                              int64_t* ticks) {
  int64_t gone = (int64_t)(now - r->last_time);
  *ticks = st_rx_media_since(r, r->last_rtp, gone, rtp);
  int64_t beside = *ticks - (int64_t)st_tai_to_epoch(gone, r->clock, 1);
  return beside <= (int64_t)r->clock && beside >= -(int64_t)r->clock;
}

/* Counts the missing frames that no other counter has. An incomplete frame can be given
 * up after the next one is ready, so this looks two frames back. */
static void st_rx_media_count_gap(struct st_rx_media* r,
                                  const struct st_rx_media_news* news, uint64_t frames,
                                  bool late) {
  uint64_t counted = news->known + atomic_load_explicit(&r->unseen, memory_order_relaxed);

  /* this one was in a gap: the next frame was ready before it */
  if (late && r->gaps[0] > counted) r->gaps[0]--;
  r->gaps[1] = RTE_MIN(r->gaps[1], r->gaps[0]);
  uint64_t before = r->gaps[1];

  r->gaps[2] = before;
  r->gaps[1] = r->gaps[0];
  /* the timestamps do not show each: one before the first frame, for example */
  r->gaps[0] = RTE_MAX(r->gaps[0] + frames, counted);
  bool no_room = news->no_room != r->last_no_room;
  if (before > counted)
    atomic_fetch_add_explicit(no_room ? &r->no_buffer : &r->unseen, before - counted,
                              memory_order_relaxed);
  if (before > counted && !no_room && r->same_pkts)
    atomic_fetch_add_explicit(
        &r->unseen_pkts,
        (before - counted) * RTE_MAX(r->leg[0].last_pkts, r->leg[1].last_pkts),
        memory_order_relaxed);
  if (before > counted || r->gaps[0] == before) r->last_no_room = news->no_room;
}

void st_rx_media_take(struct mtl_main_impl* impl, struct st_rx_media* r,
                      const struct st_rx_media_news* news, struct st_rx_media_frame* f) {
  if (!r->clock) return;

  uint64_t now = mt_get_monotonic_time();
  int64_t ticks = 0;
  uint32_t length = r->samples ? r->samples : 1;
  bool restart = r->restart_open && mt_seq32_diff(news->rtp, r->restart_rtp) >= 0;

  if (restart) r->restart_open = false;
  if (r->jump_open && mt_seq32_diff(news->rtp, r->jump_rtp) >= 0) r->jump_open = false;
  f->taken = mt_get_ptp_time(impl, MTL_PORT_P);
  if (r->jump_open && r->seen) {
    /* it waited for its end, and the first packet after the pause ends it: it was ready
     * so long after the last one as its timestamp says */
    int64_t ns = (int64_t)mt_seq32_diff(news->rtp, r->last_rtp) * (int64_t)NS_PER_S /
                 (int64_t)r->clock;
    if (ns < 0) ns = 0;
    f->taken = r->last_taken + ns;
    now = r->last_time + ns;
  }
  f->pkts_missing = news->pkts_missing;
  f->missing = 0;
  f->new_start = !r->seen || !st_rx_media_ticks(r, news->rtp, now, &ticks);
  if (!f->new_start && r->mul) {
    uint64_t steps = st_rx_media_steps(r, ticks);
    if (steps > length) f->missing = steps - length;
  }
  /* a time in which the sender sent nothing is no loss */
  uint64_t lost = st_rx_media_lost(r, news->rtp, f->missing);
  if (restart) lost = 0;
  st_rx_media_count_gap(r, news, (lost + length - 1) / length,
                        !f->new_start && ticks < 0);
  if (!f->new_start && ticks <= 0) return; /* the next one counts from the newest */
  if ((f->new_start && r->seen) || restart)
    atomic_fetch_add_explicit(&r->restarts, 1, memory_order_relaxed);
  r->seen = true;
  r->last_rtp = news->rtp;
  r->last_time = now;
  r->last_taken = f->taken;
}

void st_rx_media_forget(struct st_rx_media* r) {
  memset(r->leg, 0, sizeof(r->leg));
  r->jump_seen = r->jump_open = false;
  r->restart_seen = r->restart_open = false;
  r->seen = false;
}

void st_rx_media_dropped(struct st_rx_media* r, const struct st_rx_media_frame* f) {
  if (!r->clock) return;
  if (f->new_start)
    atomic_fetch_or_explicit(&r->dropped, ST_RX_MEDIA_NEW_START, memory_order_relaxed);
  if (r->mul)
    atomic_fetch_add_explicit(&r->dropped, f->missing + (r->samples ? r->samples : 1),
                              memory_order_relaxed);
}

void st_rx_media_given(struct st_rx_media* r, struct st_rx_media_frame* f) {
  if (!atomic_load_explicit(&r->dropped, memory_order_relaxed)) return;
  uint64_t dropped = atomic_exchange_explicit(&r->dropped, 0, memory_order_relaxed);
  if (f->new_start) return;
  f->new_start = dropped & ST_RX_MEDIA_NEW_START;
  f->missing = f->new_start ? 0 : f->missing + dropped;
}
