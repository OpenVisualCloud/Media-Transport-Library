/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* mtl_session_check() and the watcher behind it. Each check, and the admin thread every
 * 100 ms, looks at the session and notes when each kind of problem was there last. A
 * check compares these times with the time of the last check in the struct of the caller:
 * so any number of threads can watch one session, and the session knows none of them. */

#include "../../dev/mt_dev.h"
#include "../../mt_util.h"
#include "st_session.h"

/* Without packets for so long there is a problem, a wrong clock is wrong by more than it,
 * and a new session has this time to begin. */
#define SESSION_WATCH_NS (MTL_NS_PER_S)
/* Packets that come have no longer gap: ANC of 24 Hz each 42 ms, and a look each 100 ms.
 */
#define SESSION_PAUSE_NS (MTL_MS(300))
/* The bits that stay for SESSION_WATCH_NS and until the next check. */
#define SESSION_SINCE                                                                 \
  (MTL_PROBLEM_LATE | MTL_PROBLEM_OVERLOAD | MTL_PROBLEM_LOST | MTL_PROBLEM_REFUSED | \
   MTL_PROBLEM_RESTARTED)

static bool session_clock_wrong(int64_t off) {
  return off > (int64_t)SESSION_WATCH_NS || off < -(int64_t)SESSION_WATCH_NS;
}

/* Frames that the program itself lost. */
static uint64_t session_late(const struct mtl_session_status* t) {
  return t->frames_by_cause[MTL_CAUSE_LATE] + t->frames_by_cause[MTL_CAUSE_NO_BUFFER];
}

static uint64_t session_lost(const struct mtl_session_status* t) {
  return t->frames_bad - session_late(t) - t->frames_by_cause[MTL_CAUSE_OVERLOAD];
}

static uint32_t session_events(const struct mtl_session_status* t,
                               struct session_watch* w) {
  const struct mtl_session_status* last = &w->last;
  uint32_t bits = 0;

  if (session_late(t) != session_late(last)) bits |= MTL_PROBLEM_LATE;
  if (t->frames_by_cause[MTL_CAUSE_OVERLOAD] != last->frames_by_cause[MTL_CAUSE_OVERLOAD])
    bits |= MTL_PROBLEM_OVERLOAD;
  if (session_lost(t) != session_lost(last)) bits |= MTL_PROBLEM_LOST;
  for (uint32_t i = 0; i < t->num_leg; i++) {
    if (t->leg[i].pkts_refused == last->leg[i].pkts_refused) continue;
    bits |= MTL_PROBLEM_REFUSED;
    w->refused_leg = (int)i;
  }
  if (t->restarts != last->restarts) bits |= MTL_PROBLEM_RESTARTED;
  return bits;
}

/* As acquire found it, for some time. */
static bool session_starves(const struct mtl_session_impl* s, uint64_t now) {
  uint64_t starved = atomic_load_explicit(&s->starved, memory_order_relaxed);
  return starved && now > starved + SESSION_WATCH_NS &&
         atomic_load(&s->held) >= (int)s->cfg.c.frame_count;
}

/* The bits "now" but for FAILED. */
static uint32_t session_now(struct mtl_session_impl* s,
                            const struct st_session_moves* moves, uint64_t now) {
  struct session_watch* w = &s->watch;
  uint32_t bits = 0;
  int silent = 0, hung = 0;

  for (int i = 0; i < s->num_leg; i++) {
    bool down = mt_dev_link_down(s->mt, mt_port_by_name(s->mt, s->cfg.port[i]));
    w->link_down[i] = down;
    w->hung[i] = moves->hung[i];
    if (down) bits |= MTL_PROBLEM_LINK;
    if (moves->arrived[i] != w->moves.arrived[i]) w->moved[i] = now;
    if (now - w->moved[i] > SESSION_WATCH_NS) silent++;
    if (moves->hung[i] && !down) hung++;
  }
  /* TX: with no leg left the frames are LOST */
  if (session_is_tx(s) && hung == 1 && s->num_leg == 2 && !(bits & MTL_PROBLEM_LINK))
    bits |= MTL_PROBLEM_ONE_LEG;
  if (!session_is_tx(s) && silent)
    bits |= silent == s->num_leg ? MTL_PROBLEM_NO_PACKETS : MTL_PROBLEM_ONE_LEG;

  uint32_t notes = atomic_load_explicit(&s->clock_notes, memory_order_relaxed);
  if (notes != w->clock_notes) w->clock_time = now;
  w->clock_notes = notes;
  /* a pause of the stream says nothing of the clock */
  if (session_clock_wrong(atomic_load_explicit(&s->clock_off, memory_order_relaxed)) &&
      now - w->clock_time < SESSION_WATCH_NS)
    bits |= MTL_PROBLEM_CLOCK;
  return bits;
}

/* Packets come that fit, and no frame is made of them, good or bad: whatever the reason
 * in MTL is, the program must know. For how long, or 0. */
static uint64_t session_deaf(struct mtl_session_impl* s,
                             const struct mtl_session_status* t,
                             const struct st_session_moves* moves, uint64_t now) {
  struct session_watch* w = &s->watch;
  uint64_t came = RTE_MAX(w->moved[MTL_SESSION_PORT_P], w->moved[MTL_SESSION_PORT_R]);
  const struct st_tx_media* m = &s->media;
  uint64_t frame = m->mul ? NS_PER_S * m->den / m->mul : 0; /* AUDIO: of one sample */

  if (session_is_tx(s)) return 0;
  /* a pause is over after it: the first frame needs its time again */
  if (t->frames_total != w->frames || moves->no_room != w->moves.no_room ||
      now - came > SESSION_PAUSE_NS)
    w->framed = now;
  w->frames = t->frames_total;
  uint64_t gone = now - w->framed;
  return gone > SESSION_WATCH_NS + 2 * frame * RTE_MAX(m->frame_samples, 1u) ? gone : 0;
}

static uint32_t session_since(const struct session_watch* w, uint64_t now,
                              uint64_t last) {
  uint32_t bits = 0;

  for (int i = 0; i < SESSION_PROBLEMS; i++)
    if (w->event[i] && (w->event[i] > last || now - w->event[i] < SESSION_WATCH_NS))
      bits |= 1u << i;
  return bits;
}

/* From now on it has its second to begin. */
static void session_begin(struct session_watch* w, uint64_t now) {
  w->start = now;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) w->moved[i] = now;
  w->framed = now;
}

/* With the lock of watch, and t is 0. By the admin thread, and by each check: so a check
 * tells what its own numbers show, and for the others it is one more look. */
static void session_look(struct mtl_session_impl* s, struct mtl_session_status* t) {
  struct session_watch* w = &s->watch;
  struct st_session_moves moves;

  st_session_read_status(s, t, &moves);
  uint64_t now = RTE_MAX(mt_get_monotonic_time(), w->looked + 1);
  if (!mt_started(s->mt)) session_begin(w, now); /* nothing moves, and that is right */
  uint32_t bits = session_now(s, &moves, now);
  uint32_t events = session_events(t, w);
  /* AUDIO and ANC know the lost frames only when the next one comes */
  if (moves.no_room != w->moves.no_room) events |= MTL_PROBLEM_LATE;
  bool starves = session_starves(s, now);
  if (starves) events |= MTL_PROBLEM_LATE;
  if (starves && !w->starves)
    warn("%s, the program holds all %u frames of \"%s\", and waits for one\n", __func__,
         s->cfg.c.frame_count, s->cfg.name);
  if (events & MTL_PROBLEM_LATE) w->starves = starves;
  /* a receiver begins in the middle of a frame of the sender */
  if (!session_is_tx(s) && now < w->start + SESSION_WATCH_NS) events &= ~MTL_PROBLEM_LOST;
  uint64_t deaf = session_deaf(s, t, &moves, now);
  if (events & MTL_PROBLEM_LOST) w->deaf = 0;
  if (deaf) {
    if (!w->deaf)
      warn("%s, packets come for \"%s\", but no frame is made of them\n", __func__,
           s->cfg.name);
    events |= MTL_PROBLEM_LOST;
    w->deaf = deaf;
  }
  for (int i = 0; i < SESSION_PROBLEMS; i++)
    if (events & (1u << i)) w->event[i] = now;
  w->last = *t;
  w->moves = moves;
  w->looked = now;
  bits |= session_since(w, now, UINT64_MAX);
  if (atomic_exchange_explicit(&w->bits, bits, memory_order_relaxed) != bits)
    st_session_poke(s);
}

void st_session_watch_init(struct mtl_session_impl* s) {
  struct session_watch* w = &s->watch;
  bool news = false;

  mt_pthread_mutex_lock(&w->lock);
  uint64_t now = mt_get_monotonic_time();
  if (!w->start) { /* a create, not an update */
    memset(&w->last, 0, sizeof(w->last));
    memset(w->event, 0, sizeof(w->event));
    memset(w->link_down, 0, sizeof(w->link_down));
    memset(&w->moves, 0, sizeof(w->moves));
    w->looked = 0;
    w->starves = false;
    w->frames = 0;
    w->deaf = 0;
    atomic_store_explicit(&w->bits, 0, memory_order_relaxed);
  } else { /* what was with the old address is over */
    const uint32_t old = MTL_PROBLEM_NO_PACKETS | MTL_PROBLEM_ONE_LEG | MTL_PROBLEM_CLOCK;
    news = atomic_fetch_and_explicit(&w->bits, ~old, memory_order_relaxed) & old;
  }
  w->clock_time = 0;
  w->clock_notes = atomic_load_explicit(&s->clock_notes, memory_order_relaxed);
  session_begin(w, now);
  mt_pthread_mutex_unlock(&w->lock);
  if (news) st_session_poke(s);
}

static void session_watch(struct mtl_session_impl* s) {
  struct mtl_session_status t;

  memset(&t, 0, sizeof(t));
  mt_pthread_mutex_lock(&s->watch.lock);
  session_look(s, &t);
  mt_pthread_mutex_unlock(&s->watch.lock);
}

void st_session_watch_all(struct mtl_main_impl* impl) {
  st_session_for_each(impl, session_watch);
}

/* ---- for people ---- */

struct session_text {
  char* to;
  size_t size;
  size_t len;
};

__attribute__((format(printf, 2, 3))) static void session_say(struct session_text* x,
                                                              const char* format, ...) {
  va_list args;

  if (x->len >= x->size) return;
  va_start(args, format);
  int n = vsnprintf(x->to + x->len, x->size - x->len, format, args);
  va_end(args);
  if (n > 0) x->len += n;
}

static enum mtl_cause session_main_cause(const struct mtl_session_status* t) {
  enum mtl_cause most = MTL_CAUSE_PACKET_LOSS;

  for (int i = 1; i < MTL_CAUSE_SLOTS; i++) {
    if (i == MTL_CAUSE_LATE || i == MTL_CAUSE_NO_BUFFER || i == MTL_CAUSE_OVERLOAD)
      continue;
    if (t->frames_by_cause[i] > t->frames_by_cause[most]) most = i;
  }
  return most;
}

/* A leg with this problem. */
static int session_bad_leg(const struct mtl_session_impl* s, uint32_t bits,
                           uint32_t bit) {
  const struct session_watch* w = &s->watch;

  if (bit == MTL_PROBLEM_REFUSED ||
      (bit == MTL_PROBLEM_NO_PACKETS && (bits & MTL_PROBLEM_REFUSED)))
    return w->refused_leg;
  for (int i = 0; i < s->num_leg; i++) {
    if (bit == MTL_PROBLEM_LINK && w->link_down[i]) return i;
    if (bit == MTL_PROBLEM_ONE_LEG &&
        (session_is_tx(s) ? w->hung[i] : w->looked - w->moved[i] > SESSION_WATCH_NS))
      return i;
    if (bit == MTL_PROBLEM_LOST && w->hung[i]) return i;
  }
  return 0;
}

static void session_say_clock(const struct mtl_session_impl* s, struct session_text* x) {
  double off = atomic_load_explicit(&s->clock_off, memory_order_relaxed) / 1e9;
  double far = off < 0 ? -off : off;

  session_say(x, "CLOCK: the media time %s is %.1f s %s the clock of MTL",
              session_is_tx(s) ? "that you give" : "of the sender", far,
              off < 0 ? "behind" : "ahead of");
  session_say(x, "%s",
              far > 35.5 && far < 38.5
                  ? ": 37 s is TAI against UTC, one of both has the wrong one"
              : session_is_tx(s) ? ": make it from mtl_ptp_read_time()"
                                 : ": is one of both without PTP?");
}

static void session_say_no_room(const struct mtl_session_impl* s, uint64_t lost,
                                struct session_text* x) {
  uint32_t all = s->cfg.c.frame_count;
  int held = atomic_load(&s->held);

  session_say(x, "LATE: ");
  if (lost) session_say(x, "%" PRIu64 " ", lost); /* 0: counted with the next frame */
  session_say(x, "frames are lost, as all %u were in use", all);
  if (held) session_say(x, ", %d of them by you", held);
  session_say(x, ": %s, or take more frame_count",
              held >= (int)all ? "release them earlier" : "be faster");
}

/* It has a link, and refuses all packets for 1 s. */
static void session_say_hung(const struct mtl_session_impl* s, int i,
                             struct session_text* x) {
  const struct mtl_session_leg* leg = &s->cfg.c.leg[i];
  session_say(x, "port %s of leg %d takes no packets for %s", leg->port, i, leg->ip);
  if (mt_pmd_is_kernel_based(s->mt, mt_port_by_name(s->mt, leg->port)))
    session_say(x, ", maybe it has no route");
}

/* The first problem of bits, with the lock of watch. */
static void session_explain(const struct mtl_session_impl* s,
                            const struct mtl_session_status* t, uint32_t bits,
                            struct session_text* x) {
  uint32_t bit = bits & -bits;
  int i = session_bad_leg(s, bits, bit);
  const struct mtl_session_leg* leg = &s->cfg.c.leg[i];
  bool tx = session_is_tx(s);

  switch (bit) {
    case MTL_PROBLEM_FAILED:
      session_say(x, "FAILED: free the session, and create a new one. The log says why");
      break;
    case MTL_PROBLEM_LINK:
      session_say(x, "LINK: port %s of leg %d has no link", leg->port, i);
      break;
    case MTL_PROBLEM_NO_PACKETS:
      if (bits & MTL_PROBLEM_REFUSED)
        session_say(x,
                    "NO_PACKETS: packets come to %s:%u, but none fits the config, for "
                    "example its payload type, size or format",
                    leg->ip, leg->udp_port);
      else
        session_say(x,
                    "NO_PACKETS: nothing from %s:%u on port %s for %.0f s: is the sender "
                    "on, and the address right?",
                    leg->ip, leg->udp_port, leg->port,
                    (double)(s->watch.looked - s->watch.moved[0]) / 1e9);
      break;
    case MTL_PROBLEM_ONE_LEG:
      if (tx) {
        session_say(x, "ONE_LEG: ");
        session_say_hung(s, i, x);
        session_say(x, ", only the other leg works");
        break;
      }
      session_say(x,
                  "ONE_LEG: nothing from %s:%u on port %s of leg %d for %.0f s, only the "
                  "other leg works",
                  leg->ip, leg->udp_port, leg->port, i,
                  (double)(s->watch.looked - s->watch.moved[i]) / 1e9);
      break;
    case MTL_PROBLEM_CLOCK:
      session_say_clock(s, x);
      break;
    case MTL_PROBLEM_LATE:
      if (s->watch.starves)
        session_say(x,
                    "LATE: you held all %u frames, and waited for one: release them, or "
                    "take more frame_count",
                    s->cfg.c.frame_count);
      else if (tx)
        session_say(x,
                    "LATE: %" PRIu64
                    " frames came too late: submit them earlier, with more delay_ns, or "
                    "take more frame_count",
                    session_late(t));
      else
        session_say_no_room(s, session_late(t), x);
      break;
    case MTL_PROBLEM_OVERLOAD:
      session_say(x,
                  "OVERLOAD: MTL was too slow for %" PRIu64
                  " frames: does it share its CPU with others?",
                  t->frames_by_cause[MTL_CAUSE_OVERLOAD]);
      break;
    case MTL_PROBLEM_LOST:
      if (s->watch.deaf) {
        session_say(x,
                    "LOST: packets come to %s:%u, but no frame for %.0f s: if the "
                    "format is right, free the session, and create a new one",
                    leg->ip, leg->udp_port, (double)s->watch.deaf / 1e9);
        break;
      }
      session_say(x, "LOST: %" PRIu64 " frames, most of them: %s", session_lost(t),
                  mtl_cause_text(session_main_cause(t)));
      if (t->pkts_lost) session_say(x, ", %" PRIu64 " packets", t->pkts_lost);
      if (tx && s->watch.hung[i]) {
        session_say(x, ": ");
        session_say_hung(s, i, x);
      }
      break;
    case MTL_PROBLEM_REFUSED:
      session_say(x,
                  "REFUSED: %" PRIu64
                  " packets do not fit the config, for example their payload type or "
                  "size, port %s of leg %d",
                  t->leg[i].pkts_refused, leg->port, i);
      if (!s->cfg.c.payload_type)
        session_say(x, ". If they are of another stream, set payload_type");
      break;
    case MTL_PROBLEM_RESTARTED:
      session_say(x, "RESTARTED: %s, %u times",
                  tx ? "MTL replaced a queue that hung" : "the sender began again",
                  t->restarts);
      break;
  }
}

const char* st_session_reason(struct mtl_session_impl* s) {
  static __thread char text[sizeof(((struct mtl_session_status*)NULL)->text)];
  struct session_text x = {text, sizeof(text), 0};
  uint32_t bits = atomic_load_explicit(&s->watch.bits, memory_order_relaxed);

  if (!bits) return NULL;
  mt_pthread_mutex_lock(&s->watch.lock);
  session_explain(s, &s->watch.last, bits, &x);
  mt_pthread_mutex_unlock(&s->watch.lock);
  return text;
}

/* since: the last check of this caller, or an empty one. */
static void session_say_rate(const struct mtl_session_impl* s,
                             const struct mtl_session_status* t,
                             const struct mtl_session_status* since, uint64_t ns,
                             struct session_text* x) {
  const struct st_tx_media* m = &s->media;
  uint64_t bytes = 0;

  for (uint32_t i = 0; i < t->num_leg; i++)
    bytes = RTE_MAX(bytes, t->leg[i].bytes - since->leg[i].bytes);
  session_say(x, "ok: %.1f",
              (double)(t->frames_ok - since->frames_ok) * 1e9 / (double)ns);
  if (m->mul) /* not for a receiver of ANC without fps */
    session_say(x, " of %.5g",
                (double)m->mul / m->den / (m->frame_samples ? m->frame_samples : 1));
  session_say(x, " frames/s");
  if (bytes) session_say(x, ", %.3f Gb/s", (double)bytes * 8.0 / (double)ns);
}

int mtl_session_check(mtl_session_handle h, struct mtl_session_status* status,
                      size_t size) {
  struct mtl_session_impl* s;
  struct mtl_session_status t, since;
  int ret;

  if (!status) return SESSION_BAD("status is NULL");
  ret = st_session_check_size(size, SESSION_STATUS_SIZE_MIN, sizeof(t),
                              "mtl_session_status");
  if (ret < 0) return ret;
  ret = st_session_enter(h, &s);
  if (ret < 0) return ret;

  struct session_watch* w = &s->watch;
  memset(&t, 0, sizeof(t));
  t.mtl[0] = (uintptr_t)h;
  st_session_give(&since, sizeof(since), status, size);
  if (since.mtl[0] != t.mtl[0]) memset(&since, 0, sizeof(since)); /* of another session */

  mt_pthread_mutex_lock(&w->lock);
  session_look(s, &t);
  uint64_t now = w->looked;
  t.time = mt_get_ptp_time(s->mt, MTL_PORT_P);
  /* two legs of ANC: the second one can bring what was lost */
  t.pkts_lost = RTE_MAX(t.pkts_lost, since.pkts_lost);
  uint32_t news = atomic_load_explicit(&w->bits, memory_order_relaxed);
  uint32_t bits = (news & ~SESSION_SINCE) | session_since(w, now, since.mtl[1]);
  /* it is over already, and the program must look again to see that */
  bool again = bits & ~news;
  if (atomic_load(&s->failed)) bits |= MTL_PROBLEM_FAILED;
  t.mtl[1] = now;
  for (int i = 0; i < s->num_leg; i++) {
    t.leg[i].link_up = !w->link_down[i];
  }
  struct session_text x = {t.text, sizeof(t.text), 0};
  if (bits)
    session_explain(s, &t, bits, &x);
  else
    session_say_rate(s, &t, &since, now - (since.mtl[1] ? since.mtl[1] : w->start) + 1,
                     &x);
  mt_pthread_mutex_unlock(&w->lock);
  if (again) st_session_poke(s);
  st_session_leave(s);

  st_session_give(status, size, &t, sizeof(t));
  return (int)bits;
}
