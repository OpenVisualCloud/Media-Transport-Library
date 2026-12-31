/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session/tx_free_harness.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "common/ut_common.h"
#include "mt_sch.h"
#include "mt_util.h"
#include "session/tx_free_pipeline.h"
#include "st2110/st_err.h"
#include "st2110/st_tx_video_priv.h"
#include "st2110/st_tx_video_session.h"

/* needs the headers above */
#include "mt_handle_guard.h"

struct ut_tx_free {
  struct mtl_main_impl* impl;
  struct mtl_sch_impl* sch;
  enum ut_tx_medium medium;
  enum ut_tx_left left;
  struct ut_tx_free_case c;
  struct ut_tx_free_result* result;
  struct st_tx_video_session_impl* v;
  struct st_tx_audio_session_impl* a;
  struct st_tx_ancillary_session_impl* anc;
  struct mtl_sch_impl** handle_sch; /* in the handle, for a migration */
  void* handle;                     /* of the session */
  struct ut_tx_pipeline pipeline;   /* on top of the session, if c.pipeline */
  bool given_back;                  /* the frame that the app of the pipeline held */
  bool has_tasklet;                 /* the free starts ut_tx_free_tasklet() */
  pthread_t tasklet;
  /* of the handle that the app has: */
  _Atomic(_Atomic uint32_t*) destroying;
  _Atomic uint32_t* refcnt;
  void** frames;
  atomic_bool freed;
  struct st_frame_trans* frame; /* if ut_tx_free_has_frame(), video has one more */
  void* fb;
  struct rte_mbuf_ext_shared_info shinfo;
};

/* the calls that a callback may make */
static bool ut_tx_free_read(struct ut_tx_free* f) {
  static char ext_buf[64];
  struct st20_tx_user_stats stats;
  struct st20_ext_frame ext = {.buf_addr = ext_buf, .buf_iova = 1, .buf_len = 64};
  void* fb = NULL;
  bool ok = true;

  if (f->c.pipeline) return f->pipeline.read(f->pipeline.ctx);
  switch (f->medium) {
    case UT_TX_ST20:
      fb = st20_tx_get_framebuffer(f->handle, 0);
      ok = st20_tx_get_framebuffer_count(f->handle) == 2 &&
           st20_tx_get_framebuffer_size(f->handle) > 0 &&
           st20_tx_get_sch_idx(f->handle) >= 0 &&
           st20_tx_get_pacing_params(f->handle, NULL, NULL, NULL) == 0 &&
           st20_tx_get_session_stats(f->handle, &stats) == 0 &&
           st20_tx_reset_session_stats(f->handle) == 0 &&
           st20_tx_set_ext_frame(f->handle, 1, &ext) == 0;
      break;
    case UT_TX_ST22:
      fb = st22_tx_get_fb_addr(f->handle, 0);
      ok = st22_tx_get_sch_idx(f->handle) >= 0;
      break;
    case UT_TX_ST30:
      fb = st30_tx_get_framebuffer(f->handle, 0);
      break;
    default:
      fb = st40_tx_get_framebuffer(f->handle, 0);
      break;
  }
  return ok && fb == f->fb;
}

static void ut_tx_free_callback(struct ut_tx_free* f) {
  f->result->callbacks++;
  if (!ut_tx_free_read(f)) f->result->bad_reads++;
  if (f->c.pipeline && !f->given_back) {
    f->given_back = true;
    if (!f->pipeline.give_back(f->pipeline.ctx)) f->result->bad_reads++;
  }
}

static bool ut_tx_free_has_frame(const struct ut_tx_free_case* c) {
  return c->app_calls_back || c->app_polls || c->call_runs || c->foreign_thread;
}

struct ut_tx_free_poller {
  struct ut_tx_free* f;
  atomic_bool stop, refused;
};

static void* ut_tx_free_poll(void* arg) {
  struct ut_tx_free_poller* p = arg;

  while (!atomic_load(&p->stop) && ut_tx_free_read(p->f)) {
  }
  atomic_store(&p->refused, !atomic_load(&p->stop));
  return NULL;
}

/* A thread of the app polls until a call fails, which must be while the free still waits
 * for the frame. It never runs on: with a bug it would use freed memory. */
static void ut_tx_free_app_polls(struct ut_tx_free* f) {
  struct ut_tx_free_poller p = {.f = f};
  pthread_t tid;

  if (pthread_create(&tid, NULL, ut_tx_free_poll, &p)) return;
  for (int i = 0; i < 200 && !atomic_load(&p.refused); i++) mt_sleep_ms(1);
  atomic_store(&p.stop, true);
  pthread_join(tid, NULL);
  f->result->poll_refused = atomic_load(&p.refused);
}

/* waits until the free refuses the last calls, with a call that still runs */
static void ut_tx_free_call_runs(struct ut_tx_free* f) {
  _Atomic uint32_t* destroying = atomic_load(&f->destroying);

  for (int i = 0; i < 1000 && *f->frames; i++) {
    if (atomic_load(destroying) == MT_HANDLE_GONE) break;
    mt_sleep_ms(1);
  }
  if (atomic_load(destroying) != MT_HANDLE_GONE) return;
  mt_sleep_ms(5);
  f->result->frames_kept = *f->frames != NULL;
  mt_handle_release(f->refcnt);
}

/* notify_frame_done of a video frame, once its last pkt is freed */
static int ut_tx_free_frame_done(struct ut_tx_free* f) {
  f->result->frames_done++;
  ut_tx_free_callback(f);
  return 0;
}

static int ut_tx_free_st20_done(void* priv, uint16_t idx, struct st20_tx_frame_meta* m) {
  (void)idx;
  (void)m;
  return ut_tx_free_frame_done(priv);
}

static int ut_tx_free_st22_done(void* priv, uint16_t idx, struct st22_tx_frame_meta* m) {
  (void)idx;
  (void)m;
  return ut_tx_free_frame_done(priv);
}

static int ut_tx_free_add_frame(struct ut_tx_free* f, struct rte_mbuf* pkt) {
  f->frame = mt_rte_zmalloc_socket(2 * sizeof(*f->frame), SOCKET_ID_ANY);
  f->fb = mt_rte_zmalloc_socket(64, SOCKET_ID_ANY);
  if (!f->frame || !f->fb) return -ENOMEM;
  f->frame->addr = f->fb;
  f->frame->flags = ST_FT_FLAG_RTE_MALLOC;
  if (f->a) {
    f->a->st30_frames = f->frame;
    f->a->st30_frames_cnt = f->a->ops.framebuff_cnt = 1;
  } else if (f->anc) {
    f->anc->st40_frames = f->frame;
    f->anc->st40_frames_cnt = f->anc->ops.framebuff_cnt = 1;
  } else {
    f->frame->priv = f->v;
    rte_atomic32_set(&f->frame->refcnt, 1);
    f->frame[1].flags = ST_FT_FLAG_EXT;
    f->v->tx_no_chain = true;
    f->v->st20_frames = f->frame;
    f->v->st20_frames_cnt = 2;
    f->v->ops.notify_frame_done = ut_tx_free_st20_done;
    if (f->v->st22_info) f->v->st22_info->notify_frame_done = ut_tx_free_st22_done;
    f->v->st20_fb_size = 64;
    f->shinfo.free_cb = tv_frame_free_cb;
    f->shinfo.fcb_opaque = f->frame;
    rte_mbuf_ext_refcnt_set(&f->shinfo, 1);
    rte_pktmbuf_attach_extbuf(pkt, f->fb, 0, 64, &f->shinfo);
  }
  return 0;
}

/* an RTP app that goes on during the free */
static int ut_tx_free_put_mbuf(struct ut_tx_free* f) {
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(ut_pool());

  if (!pkt) return -ENOMEM;
  if (f->medium == UT_TX_ST20) return st20_tx_put_mbuf(f->handle, pkt, 64);
  if (f->medium == UT_TX_ST22) return st22_tx_put_mbuf(f->handle, pkt, 64);
  if (f->medium == UT_TX_ST30) return st30_tx_put_mbuf(f->handle, pkt, 64);
  return st40_tx_put_mbuf(f->handle, pkt, 64);
}

static int ut_tx_free_app(void* priv) {
  struct ut_tx_free* f = priv;
  f->result->app_calls++;
  return -EBUSY;
}

static int ut_tx_free_st20_next(void* priv, uint16_t* idx, struct st20_tx_frame_meta* m) {
  *idx = 0;
  (void)m;
  return ut_tx_free_app(priv);
}

static int ut_tx_free_st22_next(void* priv, uint16_t* idx, struct st22_tx_frame_meta* m) {
  *idx = 0;
  (void)m;
  return ut_tx_free_app(priv);
}

static int ut_tx_free_st30_next(void* priv, uint16_t* idx, struct st30_tx_frame_meta* m) {
  *idx = 0;
  (void)m;
  return ut_tx_free_app(priv);
}

static int ut_tx_free_st40_next(void* priv, uint16_t* idx, struct st40_tx_frame_meta* m) {
  *idx = 0;
  (void)m;
  return ut_tx_free_app(priv);
}

static int ut_tx_free_create_video(struct ut_tx_free* f, struct rte_mbuf* pkt) {
  struct st_tx_video_sessions_mgr* mgr = &f->sch->tx_video_mgr;
  struct st_tx_video_session_impl* s = mt_rte_zmalloc_socket(sizeof(*s), SOCKET_ID_ANY);

  if (!s) return -ENOMEM;
  f->v = s;
  mgr->parent = f->impl;
  mt_sch_dp_slot_init(&mgr->dp_slot);
  mgr->sessions[0] = s;
  s->mgr = mgr;
  s->impl = f->impl;
  s->active = true;
  s->bulk = 1;
  s->ops.num_port = 1;
  s->ops.priv = f;
  s->ops.get_next_frame = ut_tx_free_st20_next;
  if (f->medium == UT_TX_ST22) {
    s->st22_info = mt_rte_zmalloc_socket(sizeof(*s->st22_info), SOCKET_ID_ANY);
    if (!s->st22_info) return -ENOMEM;
    s->st22_info->get_next_frame = ut_tx_free_st22_next;
  }
  s->ring[0] = ut_ring_create("ut_tx_free", 16);
  if (!s->ring[0]) return -ENOMEM;

  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  if (f->left == UT_TX_LEFT_BUILD || f->left == UT_TX_LEFT_SLICE)
    s->st20_frame_stat = ST21_TX_STAT_SENDING_PKTS;
  if (f->left == UT_TX_LEFT_SLICE)
    s->stat_build_ret_code = -STI_FRAME_APP_SLICE_NOT_READY;
  if (f->left == UT_TX_LEFT_INFLIGHT) s->inflight[0][0] = pkt;
  if (f->left == UT_TX_LEFT_RING) rte_ring_enqueue(s->ring[0], pkt);
  if (f->left == UT_TX_LEFT_PACED) {
    s->trs_inflight[0][0] = pkt;
    s->trs_inflight_num[0] = 1;
  }
  if (f->left == UT_TX_LEFT_PACED2) {
    s->trs_inflight2[0][0] = pkt;
    s->trs_inflight_num2[0] = 1;
  }
  if (f->left == UT_TX_LEFT_RTP || f->left == UT_TX_LEFT_RTP_NONE) {
    s->ops.type = ST20_TYPE_RTP_LEVEL;
    s->st20_frame_stat = ST21_TX_STAT_SENDING_PKTS;
    s->packet_ring = ut_ring_create("ut_tx_free_rtp", 16);
    if (!s->packet_ring) return -ENOMEM;
    if (pkt) rte_ring_enqueue(s->packet_ring, pkt);
  }
  s->pacing.frame_time = (long double)f->c.frame_ms * NS_PER_MS;
  s->active = !f->c.dead;
  return 0;
}

static int ut_tx_free_create_audio(struct ut_tx_free* f, struct rte_mbuf* pkt) {
  struct st_tx_audio_sessions_mgr* mgr = &f->sch->tx_a_mgr;
  struct st_tx_audio_session_impl* s = mt_rte_zmalloc_socket(sizeof(*s), SOCKET_ID_ANY);

  if (!s) return -ENOMEM;
  f->a = s;
  mgr->parent = f->impl;
  mgr->sessions[0] = s;
  s->mgr = mgr;
  s->active = true;
  s->ops.num_port = 1;
  s->ops.priv = f;
  s->ops.get_next_frame = ut_tx_free_st30_next;
  s->trans_ring[0] = mt_u64_fifo_init(16, SOCKET_ID_ANY);
  if (!s->trans_ring[0]) return -ENOMEM;

  s->st30_frame_stat =
      f->left == UT_TX_LEFT_BUILD ? ST30_TX_STAT_SENDING_PKTS : ST30_TX_STAT_WAIT_FRAME;
  if (f->left == UT_TX_LEFT_INFLIGHT) s->inflight[0] = pkt;
  if (f->left == UT_TX_LEFT_RING) mt_u64_fifo_put(s->trans_ring[0], (uint64_t)pkt);
  if (f->left == UT_TX_LEFT_PACED) s->trans_ring_inflight[0] = pkt;
  if (f->left == UT_TX_LEFT_RTP) {
    s->packet_ring = ut_ring_create("ut_tx_free_rtp", 16);
    if (!s->packet_ring) return -ENOMEM;
    rte_ring_enqueue(s->packet_ring, pkt);
  }
  s->pacing.trs = NS_PER_MS;
  s->st30_total_pkts = f->c.frame_ms;
  s->active = !f->c.dead;
  return 0;
}

static int ut_tx_free_create_anc(struct ut_tx_free* f, struct rte_mbuf* pkt) {
  struct st_tx_ancillary_sessions_mgr* mgr = &f->sch->tx_anc_mgr;
  struct st_tx_ancillary_session_impl* s =
      mt_rte_zmalloc_socket(sizeof(*s), SOCKET_ID_ANY);

  if (!s) return -ENOMEM;
  f->anc = s;
  mgr->parent = f->impl;
  mgr->sessions[0] = s;
  s->mgr = mgr;
  s->ops.num_port = 1;
  s->ops.priv = f;
  s->ops.get_next_frame = ut_tx_free_st40_next;
  s->st40_frame_stat =
      f->left == UT_TX_LEFT_BUILD ? ST40_TX_STAT_SENDING_PKTS : ST40_TX_STAT_WAIT_FRAME;
  if (f->left == UT_TX_LEFT_INFLIGHT) s->inflight[0] = pkt;
  if (f->left == UT_TX_LEFT_RTP) {
    s->packet_ring = ut_ring_create("ut_tx_free_rtp", 16);
    if (!s->packet_ring) return -ENOMEM;
    rte_ring_enqueue(s->packet_ring, pkt);
  }
  s->pacing.frame_time = (long double)f->c.frame_ms * NS_PER_MS;
  return 0;
}

static void ut_tx_free_send_video(struct st_tx_video_session_impl* s) {
  struct st20_tx_frame_meta meta20;
  struct st22_tx_frame_meta meta22;
  void* pkt = s->inflight[0][0];
  uint16_t idx;

  s->inflight[0][0] = NULL;
  if (s->trs_inflight_num[0]) pkt = s->trs_inflight[0][0];
  if (s->trs_inflight_num2[0]) pkt = s->trs_inflight2[0][0];
  s->trs_inflight_num[0] = s->trs_inflight_num2[0] = 0;
  if (!pkt && s->packet_ring) rte_ring_dequeue(s->packet_ring, &pkt);
  if (!pkt) rte_ring_dequeue(s->ring[0], &pkt);
  rte_pktmbuf_free(pkt);
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  if (s->st22_info)
    s->st22_info->get_next_frame(s->ops.priv, &idx, &meta22);
  else
    s->ops.get_next_frame(s->ops.priv, &idx, &meta20);
}

static void ut_tx_free_send_audio(struct st_tx_audio_session_impl* s) {
  struct st30_tx_frame_meta meta;
  uint64_t pkt = (uint64_t)s->inflight[0];
  uint16_t idx;

  s->inflight[0] = NULL;
  if (s->trans_ring_inflight[0]) pkt = (uint64_t)s->trans_ring_inflight[0];
  s->trans_ring_inflight[0] = NULL;
  if (!pkt && s->packet_ring) rte_ring_dequeue(s->packet_ring, (void**)&pkt);
  if (!pkt) mt_u64_fifo_get(s->trans_ring[0], &pkt);
  rte_pktmbuf_free((struct rte_mbuf*)pkt);
  s->st30_frame_stat = ST30_TX_STAT_WAIT_FRAME;
  s->ops.get_next_frame(s->ops.priv, &idx, &meta);
}

static void ut_tx_free_send_anc(struct st_tx_ancillary_session_impl* s) {
  struct st40_tx_frame_meta meta;
  void* pkt = s->inflight[0];
  uint16_t idx;

  if (!pkt && s->packet_ring) rte_ring_dequeue(s->packet_ring, &pkt);
  rte_pktmbuf_free(pkt);
  s->inflight[0] = NULL;
  s->st40_frame_stat = ST40_TX_STAT_WAIT_FRAME;
  s->ops.get_next_frame(s->ops.priv, &idx, &meta);
}

#define UT_TX_FREE_MIGRATED_IDX 3

/* what tx_video_migrate_to() does */
static struct mtl_sch_impl* ut_tx_free_migrate(struct ut_tx_free* f) {
  struct mtl_sch_impl *from = f->sch, *to = mt_sch_instance(f->impl, 1);
  const int idx = UT_TX_FREE_MIGRATED_IDX;

  mt_pthread_mutex_lock(&to->tx_video_mgr_mutex);
  mt_pthread_mutex_lock(&from->tx_video_mgr_mutex);
  rte_spinlock_lock(&from->tx_video_mgr.mutex[0]);
  if (from->tx_video_mgr.sessions[0]) {
    rte_spinlock_lock(&to->tx_video_mgr.mutex[idx]);
    from->tx_video_mgr.sessions[0] = NULL;
    st_tx_video_session_migrate(&to->tx_video_mgr, f->v, idx);
    to->tx_video_mgr.sessions[idx] = f->v;
    to->tx_video_mgr.max_idx = idx + 1;
    *f->handle_sch = to;
    rte_spinlock_unlock(&to->tx_video_mgr.mutex[idx]);
  }
  rte_spinlock_unlock(&from->tx_video_mgr.mutex[0]);
  mt_pthread_mutex_unlock(&from->tx_video_mgr_mutex);
  mt_pthread_mutex_unlock(&to->tx_video_mgr_mutex);
  return to;
}

static void* ut_tx_free_tasklet(void* arg) {
  struct ut_tx_free* f = arg;
  struct mtl_sch_impl* sch = f->sch;
  int idx = 0;
  rte_spinlock_t* lock = &sch->tx_video_mgr.mutex[0];

  if (f->medium == UT_TX_ST30) lock = &sch->tx_a_mgr.mutex[0];
  if (f->medium == UT_TX_ST40) lock = &sch->tx_anc_mgr.mutex[0];
  if (!f->c.foreign_thread) mt_callbacks_begin();
  if (f->c.app_polls) {
    ut_tx_free_app_polls(f);
  } else {
    mt_sleep_ms(f->c.sent_after_ms);
  }
  if (f->c.migrates) {
    sch = ut_tx_free_migrate(f);
    idx = UT_TX_FREE_MIGRATED_IDX;
    lock = &sch->tx_video_mgr.mutex[idx];
    mt_sleep_ms(f->c.sent_after_ms);
  }
  if (f->c.app_calls_back) {
    bool gone = false;
    while (!gone) {
      rte_spinlock_lock(lock);
      gone = !sch->tx_video_mgr.sessions[0] && !sch->tx_a_mgr.sessions[0] &&
             !sch->tx_anc_mgr.sessions[0];
      if (!gone) ut_tx_free_callback(f);
      rte_spinlock_unlock(lock);
      mt_sleep_ms(1);
    }
    return NULL;
  }
  if (ut_tx_free_has_frame(&f->c) && !f->c.foreign_thread) ut_tx_free_callback(f);
  if (f->c.call_runs) atomic_fetch_add(f->refcnt, 1);
  if (f->left == UT_TX_LEFT_RTP) f->result->put_ret = ut_tx_free_put_mbuf(f);
  rte_spinlock_lock(lock);
  f->result->sent = !f->c.lines_never_come;
  if (f->c.lines_never_come && sch->tx_video_mgr.sessions[idx])
    f->v->stat_build_ret_code = -STI_FRAME_APP_SLICE_NOT_READY;
  else if (sch->tx_video_mgr.sessions[idx])
    ut_tx_free_send_video(f->v);
  else if (sch->tx_a_mgr.sessions[0])
    ut_tx_free_send_audio(f->a);
  else if (sch->tx_anc_mgr.sessions[0])
    ut_tx_free_send_anc(f->anc);
  else
    f->result->sent = false;
  rte_spinlock_unlock(lock);
  if (f->c.call_runs) ut_tx_free_call_runs(f);
  return NULL;
}

/* the handle types of the media have the same members */
#define UT_TX_FREE_HANDLE_INIT(h, f, mt_type, session) \
  do {                                                 \
    (h)->parent = (f)->impl;                           \
    (h)->type = (mt_type);                             \
    (h)->sch = (f)->sch;                               \
    (h)->impl = (session);                             \
    (f)->handle = (h);                                 \
  } while (0)

/* After the last write to *f, which the thread reads. */
static int ut_tx_free_start_tasklet(struct ut_tx_free* f) {
  if (!f->has_tasklet) return 0;
  f->has_tasklet = !pthread_create(&f->tasklet, NULL, ut_tx_free_tasklet, f);
  return f->has_tasklet ? 0 : -ENOMEM;
}

static int ut_tx_free_session(struct ut_tx_free* f) {
  if (f->c.pipeline) return f->pipeline.free(f->pipeline.ctx);
  if (f->medium == UT_TX_ST20) return st20_tx_free(f->handle);
  if (f->medium == UT_TX_ST22) return st22_tx_free(f->handle);
  if (f->medium == UT_TX_ST30) return st30_tx_free(f->handle);
  return st40_tx_free(f->handle);
}

/* the free of the session, first on the scheduler's thread if c.own_thread */
static int ut_tx_free_by_app(struct ut_tx_free* f) {
  int ret = ut_tx_free_start_tasklet(f);

  if (ret < 0) return ret;
  if (f->c.own_thread) {
    f->sch->t_pid = rte_gettid();
    f->result->own_thread_ret = ut_tx_free_session(f);
    if (!f->result->own_thread_ret) return 0;
    f->sch->t_pid = 0;
  }
  return ut_tx_free_session(f);
}

/* the free of the handle that the app has */
#define UT_TX_FREE_CALL(h, f, media, session_frames)                                   \
  do {                                                                                 \
    if ((f)->c.pipeline) {                                                             \
      if (ut_tx_pipeline_create(&(f)->pipeline, media, (f)->impl, h, (f)->c.waiting) < \
          0)                                                                           \
        return -ENOMEM;                                                                \
      (f)->refcnt = (f)->pipeline.refcnt;                                              \
      (f)->frames = (f)->pipeline.frames;                                              \
      atomic_store(&(f)->destroying, (f)->pipeline.destroying);                        \
      (f)->result->idle = (f)->pipeline.idle((f)->pipeline.ctx);                       \
      if ((f)->c.drops_all)                                                            \
        (f)->result->dropped = (f)->pipeline.drop((f)->pipeline.ctx);                  \
      return ut_tx_free_by_app(f);                                                     \
    }                                                                                  \
    (f)->refcnt = &(h)->lc_refcnt;                                                     \
    (f)->frames = (void**)&(session_frames);                                           \
    atomic_store(&(f)->destroying, &(h)->lc_destroying);                               \
    return ut_tx_free_by_app(f);                                                       \
  } while (0)

static int ut_tx_free_call(struct ut_tx_free* f) {
  switch (f->medium) {
    case UT_TX_ST20: {
      struct st_tx_video_session_handle_impl* h =
          mt_rte_zmalloc_socket(sizeof(*h), SOCKET_ID_ANY);
      if (!h) return -ENOMEM;
      UT_TX_FREE_HANDLE_INIT(h, f, MT_HANDLE_TX_VIDEO, f->v);
      f->handle_sch = &h->sch;
      f->v->st20_handle = h;
      UT_TX_FREE_CALL(h, f, 20, f->v->st20_frames);
    }
    case UT_TX_ST22: {
      struct st22_tx_video_session_handle_impl* h =
          mt_rte_zmalloc_socket(sizeof(*h), SOCKET_ID_ANY);
      if (!h) return -ENOMEM;
      UT_TX_FREE_HANDLE_INIT(h, f, MT_ST22_HANDLE_TX_VIDEO, f->v);
      f->handle_sch = &h->sch;
      f->v->st22_handle = h;
      UT_TX_FREE_CALL(h, f, 22, f->v->st20_frames);
    }
    case UT_TX_ST30: {
      struct st_tx_audio_session_handle_impl* h =
          mt_rte_zmalloc_socket(sizeof(*h), SOCKET_ID_ANY);
      if (!h) return -ENOMEM;
      UT_TX_FREE_HANDLE_INIT(h, f, MT_HANDLE_TX_AUDIO, f->a);
      UT_TX_FREE_CALL(h, f, 30, f->a->st30_frames);
    }
    default: {
      struct st_tx_ancillary_session_handle_impl* h =
          mt_rte_zmalloc_socket(sizeof(*h), SOCKET_ID_ANY);
      if (!h) return -ENOMEM;
      UT_TX_FREE_HANDLE_INIT(h, f, MT_HANDLE_TX_ANC, f->anc);
      UT_TX_FREE_CALL(h, f, 40, f->anc->st40_frames);
    }
  }
}

static void* ut_tx_free_stop(void* arg) {
  struct ut_tx_free* f = arg;

  mt_sleep_ms(f->c.stop_after_ms);
  if (f->c.aborts) {
    mtl_abort(f->impl);
    return NULL;
  }
  rte_atomic32_set(&f->impl->instance_started, 0);
  return NULL;
}

/* the session takes the frames of the pipeline */
static void* ut_tx_free_take(void* arg) {
  struct ut_tx_free* f = arg;

  while (!atomic_load(&f->destroying)) mt_sleep_ms(1);
  for (; f->result->not_taken; f->result->not_taken--) {
    mt_sleep_ms(f->c.taken_each_ms);
    if (atomic_load(&f->freed) || !f->pipeline.take(f->pipeline.ctx)) break;
  }
  return NULL;
}

/* an instance with one scheduler, which a free does not stop */
static int ut_tx_free_init(struct ut_tx_free* f) {
  f->impl = calloc(1, sizeof(*f->impl));
  if (!f->impl || ut_eal_init() < 0) return -ENOMEM;
  f->impl->type = MT_HANDLE_MAIN;
  rte_atomic32_set(&f->impl->instance_started, 1);
  f->sch = mt_sch_instance(f->impl, 0);
  f->sch->parent = f->impl;
  rte_atomic32_set(&f->sch->active, 1);
  rte_atomic32_set(&f->sch->ref_cnt, 2);
  return 0;
}

static int ut_tx_free_create(struct ut_tx_free* f, struct rte_mbuf* pkt) {
  if (f->medium == UT_TX_ST30) return ut_tx_free_create_audio(f, pkt);
  if (f->medium == UT_TX_ST40) return ut_tx_free_create_anc(f, pkt);
  return ut_tx_free_create_video(f, pkt);
}

/* frees a session whose second leg never takes its pkt */
static int ut_tx_free_two_legs(struct ut_tx_free* f) {
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(ut_pool());

  if (!pkt) return -ENOMEM;
  f->left = UT_TX_LEFT_NONE;
  int ret = ut_tx_free_create(f, NULL);
  if (ret < 0) return ret;
  if (f->medium == UT_TX_ST30) {
    f->a->ops.num_port = 2;
    f->a->port_maps[1] = MTL_PORT_R;
    f->a->trans_ring[1] = mt_u64_fifo_init(16, SOCKET_ID_ANY);
    if (!f->a->trans_ring[1]) return -ENOMEM;
    f->a->inflight[1] = pkt;
  } else if (f->medium == UT_TX_ST40) {
    f->anc->ops.num_port = 2;
    f->anc->port_maps[1] = MTL_PORT_R;
    f->anc->inflight[1] = pkt;
  } else {
    f->v->ops.num_port = 2;
    f->v->port_maps[1] = MTL_PORT_R;
    f->v->ring[1] = ut_ring_create("ut_tx_free_r", 16);
    if (!f->v->ring[1]) return -ENOMEM;
    f->v->inflight[1][0] = pkt;
  }
  ret = ut_tx_free_call(f);
  f->left = f->c.left;
  return ret;
}

static int ut_tx_free_run(const struct ut_tx_free_case* c, bool dead_leg,
                          struct ut_tx_free_result* result) {
  struct ut_tx_free f = {.medium = c->medium, .left = c->left, .c = *c, .result = result};
  const bool has_pkt = c->left != UT_TX_LEFT_NONE && c->left != UT_TX_LEFT_BUILD &&
                       c->left != UT_TX_LEFT_SLICE && c->left != UT_TX_LEFT_RTP_NONE;
  struct rte_mbuf* pkt = NULL;
  pthread_t stop, take;
  int ret = -ENOMEM;

  *result = (struct ut_tx_free_result){.not_taken = c->waiting};
  if (ut_tx_free_init(&f) < 0) goto out;
  if (c->not_started) rte_atomic32_set(&f.impl->instance_started, 0);
  if (c->migrates) {
    struct mtl_sch_impl* to = mt_sch_instance(f.impl, 1);
    to->idx = to->tx_video_mgr.idx = 1;
    to->parent = to->tx_video_mgr.parent = f.impl;
    mt_sch_dp_slot_init(&to->tx_video_mgr.dp_slot);
    rte_atomic32_set(&to->active, 1);
    rte_atomic32_set(&to->ref_cnt, 2);
  }
  if (dead_leg) {
    ret = ut_tx_free_two_legs(&f);
    if (ret < 0) goto out;
    ret = -ENOMEM;
  }
  if (has_pkt) {
    pkt = rte_pktmbuf_alloc(ut_pool());
    if (!pkt) goto out;
  }
  ret = ut_tx_free_create(&f, pkt);
  if (ret < 0) goto out;
  if (c->drops_all) {
    if (f.v) st_tx_drop_at_free(&f.v->free_deadline_ns);
    if (f.a) st_tx_drop_at_free(&f.a->free_deadline_ns);
    if (f.anc) st_tx_drop_at_free(&f.anc->free_deadline_ns);
  }
  if (ut_tx_free_has_frame(c)) {
    ret = ut_tx_free_add_frame(&f, pkt);
    if (ret < 0) goto out;
  }

  f.has_tasklet = c->sent_after_ms || c->app_polls;
  if (c->stop_after_ms) pthread_create(&stop, NULL, ut_tx_free_stop, &f);
  if (c->taken_each_ms) pthread_create(&take, NULL, ut_tx_free_take, &f);
  uint64_t start = mt_get_monotonic_time();
  result->ret = ut_tx_free_call(&f);
  atomic_store(&f.freed, true);
  result->free_ms = (mt_get_monotonic_time() - start) / (uint64_t)NS_PER_MS;
  if (f.has_tasklet) pthread_join(f.tasklet, NULL);
  if (c->stop_after_ms) pthread_join(stop, NULL);
  if (c->taken_each_ms) pthread_join(take, NULL);
  if (RTE_PER_LCORE(mt_callback_depth)) ret = -EPROTO; /* a callback left its mark */

out:
  free(f.impl);
  return ret;
}

int ut_tx_free_with_pkts_left(const struct ut_tx_free_case* c,
                              struct ut_tx_free_result* result) {
  return ut_tx_free_run(c, false, result);
}

int ut_tx_free_after_a_dead_leg(const struct ut_tx_free_case* c,
                                struct ut_tx_free_result* result) {
  return ut_tx_free_run(c, true, result);
}

#define UT_TX_FREE_SHARED_POOL "ut_tx_free_shared"
#define UT_TX_FREE_NIC_DESC_MAX 8

/* the transmitter of the shared ring and the port behind it */
struct ut_tx_free_port {
  struct rte_ring* ring;
  int desc; /* the pkts that the port keeps, 0 for a kernel socket */
  int taken;
  atomic_bool stop;
};

static void* ut_tx_free_port_loop(void* arg) {
  struct ut_tx_free_port* p = arg;
  struct rte_mbuf* kept[UT_TX_FREE_NIC_DESC_MAX] = {0};
  void* pkt;

  while (!atomic_load(&p->stop)) {
    mt_sleep_ms(5);
    if (rte_ring_dequeue(p->ring, &pkt) < 0) continue;
    if (p->desc) {
      struct rte_mbuf** slot = &kept[p->taken % p->desc];
      rte_pktmbuf_free(*slot);
      *slot = pkt;
    } else {
      rte_pktmbuf_free(pkt);
    }
    p->taken++;
  }
  for (int i = 0; i < p->desc; i++) rte_pktmbuf_free(kept[i]);
  return NULL;
}

int ut_tx_free_shared(const struct ut_tx_free_shared_case* c,
                      struct ut_tx_free_shared_result* result) {
  struct ut_tx_free_result unused = {0};
  struct ut_tx_free f = {.medium = c->medium, .result = &unused};
  struct ut_tx_free_port port = {.desc = c->kernel ? 0 : c->nb_tx_desc};
  struct rte_mempool* pool;
  struct rte_mbuf *pkt, *refused = NULL;
  pthread_t transmitter;
  int ret = -ENOMEM;

  if (ut_tx_free_init(&f) < 0) goto out;
  if (c->kernel) mt_get_user_params(f.impl)->pmd[MTL_PORT_P] = MTL_PMD_KERNEL_SOCKET;
  f.impl->inf[MTL_PORT_P].nb_tx_desc = c->nb_tx_desc;
  f.impl->inf[MTL_PORT_P].pad = rte_pktmbuf_alloc(ut_pool());
  port.ring = ut_ring_create("ut_tx_free_shared", 64);
  pool = rte_pktmbuf_pool_create(UT_TX_FREE_SHARED_POOL, 15, 0, 0,
                                 RTE_MBUF_DEFAULT_BUF_SIZE, SOCKET_ID_ANY);
  if (!f.impl->inf[MTL_PORT_P].pad || !port.ring || !pool) goto out;
  pkt = rte_pktmbuf_alloc(pool);
  if (!pkt || rte_ring_enqueue(port.ring, pkt) < 0) goto out;
  if (c->refused) {
    f.left = UT_TX_LEFT_INFLIGHT;
    refused = rte_pktmbuf_alloc(ut_pool());
    if (!refused) goto out;
  }

  if (ut_tx_free_create(&f, refused) < 0) goto out;
  if (c->medium == UT_TX_ST30) {
    f.a->shared_queue[0] = true;
    f.a->mbuf_mempool_hdr[0] = pool;
    f.sch->tx_a_mgr.ring[MTL_PORT_P] = port.ring;
    rte_atomic32_set(&f.sch->tx_a_mgr.transmitter_started, 1);
  } else {
    f.anc->shared_queue[0] = true;
    f.anc->mbuf_mempool_hdr[0] = pool;
    f.sch->tx_anc_mgr.ring[MTL_PORT_P] = port.ring;
    rte_atomic32_set(&f.sch->tx_anc_mgr.transmitter_started, 1);
  }
  if (!c->no_transmitter &&
      pthread_create(&transmitter, NULL, ut_tx_free_port_loop, &port))
    goto out;
  uint64_t start = mt_get_monotonic_time();
  ret = ut_tx_free_call(&f);
  result->free_ms = (int)((mt_get_monotonic_time() - start) / (uint64_t)NS_PER_MS);
  result->pool_freed = !rte_mempool_lookup(UT_TX_FREE_SHARED_POOL);
  if (!c->no_transmitter) {
    atomic_store(&port.stop, true);
    pthread_join(transmitter, NULL);
  }
  result->ring_pkts = port.taken + (int)rte_ring_count(port.ring);

out:
  if (port.ring) {
    ut_ring_drain(port.ring);
    rte_ring_free(port.ring);
  }
  rte_mempool_free(rte_mempool_lookup(UT_TX_FREE_SHARED_POOL));
  if (f.impl) rte_pktmbuf_free(f.impl->inf[MTL_PORT_P].pad);
  free(f.impl);
  return ret;
}
