/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session/tx_shared_queue_harness.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "datapath/mt_queue.h"
#include "mt_sch.h"
#include "mt_util.h"
#include "st2110/st_tx_video_priv.h"
#include "st2110/st_tx_video_session.h"

/* Seams: the NIC under the queue. */
static uint16_t ut_stx_burst(uint16_t port, uint16_t queue, struct rte_mbuf** pkts,
                             uint16_t nb);
static int ut_stx_cleanup(uint16_t port, uint16_t queue, uint32_t cnt);
static bool ut_stx_unsafe(struct mtl_main_impl* impl, enum mtl_port port);
#define rte_eth_tx_burst ut_stx_burst
#define rte_eth_tx_done_cleanup ut_stx_cleanup
#define mt_dev_tx_done_cleanup_unsafe ut_stx_unsafe
#include "datapath/mt_shared_queue.c"
#undef mt_dev_tx_done_cleanup_unsafe
#undef rte_eth_tx_done_cleanup
#undef rte_eth_tx_burst

#define UT_STX_CALL_MS 100

static struct {
  struct rte_mbuf* in_ring; /* freed by the next burst */
  int burst_ms;
  bool unsafe;
  atomic_bool in_burst, met;
  int cleanups;
} ut_stx_nic;

static uint16_t ut_stx_burst(uint16_t port, uint16_t queue, struct rte_mbuf** pkts,
                             uint16_t nb) {
  (void)port;
  (void)queue;
  (void)pkts;
  atomic_store(&ut_stx_nic.in_burst, true);
  rte_pktmbuf_free(ut_stx_nic.in_ring);
  ut_stx_nic.in_ring = NULL;
  if (ut_stx_nic.burst_ms) mt_sleep_ms(ut_stx_nic.burst_ms);
  atomic_store(&ut_stx_nic.in_burst, false);
  return nb;
}

static int ut_stx_cleanup(uint16_t port, uint16_t queue, uint32_t cnt) {
  (void)port;
  (void)queue;
  (void)cnt;
  ut_stx_nic.cleanups++;
  if (atomic_load(&ut_stx_nic.in_burst)) atomic_store(&ut_stx_nic.met, true);
  return 0;
}

static bool ut_stx_unsafe(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)impl;
  (void)port;
  return ut_stx_nic.unsafe;
}

struct ut_stx {
  struct mtl_main_impl impl;
  struct mt_tsq_impl tsq;
  struct mt_tsq_queue queue;
  struct mt_tsq_entry other; /* of the other session */
  struct mt_txq_entry* q;    /* of the session that is freed */
  atomic_bool in_callback;
  bool called;
};

static struct ut_stx* ut_stx_create(void) {
  if (ut_eal_init() < 0) return NULL;
  struct ut_stx* t = calloc(1, sizeof(*t));
  if (!t) return NULL;
  memset(&ut_stx_nic, 0, sizeof(ut_stx_nic));
  t->impl.type = MT_HANDLE_MAIN;
  t->impl.user_para.flags = MTL_FLAG_SHARED_TX_QUEUE;
  t->impl.tsq[MTL_PORT_P] = &t->tsq;
  rte_atomic32_set(&t->impl.instance_started, 1);
  t->tsq.parent = &t->impl;
  t->tsq.port = MTL_PORT_P;
  t->tsq.nb_tsq_queues = 1;
  t->tsq.tsq_queues = &t->queue;
  mt_pthread_mutex_init(&t->queue.mutex, NULL);
  MT_TAILQ_INIT(&t->queue.head);
  t->other.parent = &t->tsq;
  return t;
}

static void ut_stx_destroy(struct ut_stx* t) {
  if (t->q) mt_rte_free(t->q->tsq);
  mt_rte_free(t->q);
  mt_pthread_mutex_destroy(&t->queue.mutex);
  free(t);
}

static void* ut_stx_other_burst(void* arg) {
  struct ut_stx* t = arg;
  struct rte_mbuf* pkt = NULL;
  mt_tsq_burst(&t->other, &pkt, 1);
  return NULL;
}

static int ut_stx_frame_done(void* priv, uint16_t idx, struct st20_tx_frame_meta* meta) {
  struct ut_stx* t = priv;
  (void)idx;
  (void)meta;
  t->called = true;
  atomic_store(&t->in_callback, true);
  mt_sleep_ms(UT_STX_CALL_MS);
  atomic_store(&t->in_callback, false);
  return 0;
}

/* a session with one zero-copy frame, whose last pkt is in the NIC */
static struct st_tx_video_session_handle_impl* ut_stx_session(struct ut_stx* t) {
  struct mtl_sch_impl* sch = mt_sch_instance(&t->impl, 0);
  struct st_tx_video_sessions_mgr* mgr = &sch->tx_video_mgr;
  struct st_tx_video_session_impl* s = mt_rte_zmalloc_socket(sizeof(*s), SOCKET_ID_ANY);
  struct st_tx_video_session_handle_impl* h =
      mt_rte_zmalloc_socket(sizeof(*h), SOCKET_ID_ANY);
  struct st_frame_trans* frame = mt_rte_zmalloc_socket(sizeof(*frame), SOCKET_ID_ANY);
  struct mt_txq_entry* q = mt_rte_zmalloc_socket(sizeof(*q), SOCKET_ID_ANY);
  struct mt_tsq_entry* tsq = mt_rte_zmalloc_socket(sizeof(*tsq), SOCKET_ID_ANY);
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(ut_pool());

  if (!s || !h || !frame || !q || !tsq || !pkt) return NULL;
  sch->parent = mgr->parent = &t->impl;
  rte_atomic32_set(&sch->active, 1);
  rte_atomic32_set(&sch->ref_cnt, 2);
  mt_sch_dp_slot_init(&mgr->dp_slot);
  mgr->sessions[0] = s;
  mgr->max_idx = 1;
  tsq->parent = &t->tsq;
  MT_TAILQ_INSERT_HEAD(&t->queue.head, tsq, next);
  q->parent = &t->impl;
  q->tsq = tsq;

  s->mgr = mgr;
  s->impl = &t->impl;
  s->active = true;
  s->bulk = 1;
  s->ops.num_port = 1;
  s->ops.priv = t;
  s->ops.notify_frame_done = ut_stx_frame_done;
  s->queue[0] = q;
  s->ring[0] = ut_ring_create("ut_stx", 16);
  s->pad[0][ST20_PKT_TYPE_NORMAL] = rte_pktmbuf_alloc(ut_pool());
  s->st20_fb_size = 1024;
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  s->st20_frames = frame;
  s->st20_frames_cnt = 1;
  frame->priv = s;
  frame->addr = mt_rte_zmalloc_socket(s->st20_fb_size, SOCKET_ID_ANY);
  frame->flags = ST_FT_FLAG_RTE_MALLOC;
  frame->sh_cur = &frame->sh_info[0];
  for (int i = 0; i < ST_FT_SH_INFO_MAX; i++) {
    frame->sh_info[i].free_cb = tv_frame_free_cb;
    frame->sh_info[i].fcb_opaque = frame;
  }
  rte_mbuf_ext_refcnt_set(frame->sh_cur, 1);
  rte_atomic32_set(&frame->refcnt, 1);
  rte_pktmbuf_attach_extbuf(pkt, frame->addr, 0, 1024, frame->sh_cur);
  ut_stx_nic.in_ring = pkt;

  h->parent = &t->impl;
  h->type = MT_HANDLE_TX_VIDEO;
  h->sch = sch;
  h->impl = s;
  s->st20_handle = h;
  t->q = q;
  return h;
}

int ut_shared_tx_free(bool before_free, bool lost_queue,
                      struct ut_shared_tx_result* result) {
  struct ut_stx* t = ut_stx_create();
  pthread_t other;

  if (!t) return -ENOMEM;
  struct st_tx_video_session_handle_impl* h = ut_stx_session(t);
  if (!h) return -ENOMEM;
  rte_atomic32_set(&t->impl.inf[MTL_PORT_P].link_down, 1);
  if (lost_queue) h->impl->queue[0] = NULL;
  if (before_free) {
    if (pthread_create(&other, NULL, ut_stx_other_burst, t)) return -ENOMEM;
    while (!atomic_load(&t->in_callback)) mt_sleep_us(10);
  }
  result->free_ret = st20_tx_free(h);
  result->freed_during_callback = atomic_load(&t->in_callback);
  if (before_free)
    pthread_join(other, NULL);
  else
    ut_stx_other_burst(t);
  result->callback_ran = t->called;
  ut_stx_destroy(t);
  return 0;
}

bool ut_shared_tx_cleanup_meets_burst(void) {
  struct ut_stx* t = ut_stx_create();
  pthread_t other;

  if (!t) return true;
  ut_stx_nic.burst_ms = UT_STX_CALL_MS;
  if (pthread_create(&other, NULL, ut_stx_other_burst, t)) return true;
  while (!atomic_load(&ut_stx_nic.in_burst)) mt_sleep_us(10);
  mt_tsq_done_cleanup(&t->other);
  pthread_join(other, NULL);
  ut_stx_destroy(t);
  return atomic_load(&ut_stx_nic.met) || !ut_stx_nic.cleanups;
}

int ut_shared_tx_unsafe_cleanups(void) {
  struct ut_stx* t = ut_stx_create();

  if (!t) return -1;
  ut_stx_nic.unsafe = true;
  mt_tsq_done_cleanup(&t->other);
  ut_stx_destroy(t);
  return ut_stx_nic.cleanups;
}
