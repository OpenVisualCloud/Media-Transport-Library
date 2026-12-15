/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_LIB_TX_VIDEO_SESSION_HEAD_H_
#define _ST_LIB_TX_VIDEO_SESSION_HEAD_H_

#include "st_main.h"

#define ST_TX_VIDEO_PREFIX "TV_"

#define ST_TX_VIDEO_RTCP_BURST_SIZE (32)
#define ST_TX_VIDEO_RTCP_RING_SIZE (1024)
/* the least time between two reclaims of a waiting session's sent pkts */
#define ST_TX_VIDEO_RECLAIM_NS (20 * (uint64_t)NS_PER_US)
/* a parked pool outlives the app calls that read it */
#define ST_TX_VIDEO_PARK_NS ((uint64_t)NS_PER_S)
/* a stats dump waits out the scheduler pass in flight, tens of us when busy */
#define ST_TX_VIDEO_STAT_TIMEOUT_US (1000)

/* Direct chain: pin a frame that leg s_port started while its NIC ring may hold pkts
 * before the last one, which hold no count on sh_cur. */
static inline void st_tx_video_frame_link_pin(struct st_frame_trans* frame,
                                              enum mtl_session_port s_port) {
  uint8_t pin = 1 << s_port;

  if (!frame || !frame->sh_cur || !rte_atomic32_read(&frame->refcnt)) return;
  uint8_t* pins = &frame->sh_pins[frame->sh_cur - frame->sh_info];
  if (*pins & pin) return;
  *pins |= pin;
  rte_mbuf_ext_refcnt_update(frame->sh_cur, 1);
}

/* Direct chain: the NIC ring of leg s_port holds no pkt of the frames it pinned */
static inline void st_tx_video_frames_link_unpin(struct st_tx_video_session_impl* s,
                                                 enum mtl_session_port s_port) {
  uint8_t pin = 1 << s_port;

  for (uint16_t i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    for (int j = 0; j < ST_FT_SH_INFO_MAX; j++) {
      if (!(frame->sh_pins[j] & pin)) continue;
      frame->sh_pins[j] &= ~pin;
      struct rte_mbuf_ext_shared_info* sh = &frame->sh_info[j];
      if (!rte_mbuf_ext_refcnt_update(sh, -1)) sh->free_cb(frame->addr, sh->fcb_opaque);
    }
  }
}

int st_tx_video_sessions_sch_init(struct mtl_main_impl* impl, struct mtl_sch_impl* sch);

int st_tx_video_sessions_sch_uinit(struct mtl_main_impl* impl, struct mtl_sch_impl* sch);

/* Tasklets only: no lock, no put; NULL while the control plane holds the lock. */
static inline struct st_tx_video_session_impl* tx_video_session_dp_get(
    struct st_tx_video_sessions_mgr* mgr, int idx) {
  mt_sch_dp_slot_enter(&mgr->dp_slot, idx);
  if (rte_spinlock_is_locked(&mgr->mutex[idx])) return NULL;
  return mgr->sessions[idx];
}

/* Tasklets only: at the end of the loop over the sessions. */
static inline void tx_video_session_dp_done(struct st_tx_video_sessions_mgr* mgr) {
  mt_sch_dp_slot_leave(&mgr->dp_slot);
}

/* After this no tasklet that could have missed the lock of idx just taken is on idx. */
static inline int tx_video_session_wait_tasklets(struct st_tx_video_sessions_mgr* mgr,
                                                 int idx, int timeout_us) {
  return mt_sch_quiescent_wait(mt_sch_instance(mgr->parent, mgr->idx), &mgr->dp_slot, idx,
                               timeout_us);
}

/* call tx_video_session_put always if get successfully */
static inline struct st_tx_video_session_impl* tx_video_session_get(
    struct st_tx_video_sessions_mgr* mgr, int idx) {
  rte_spinlock_lock(&mgr->mutex[idx]);
  struct st_tx_video_session_impl* s = mgr->sessions[idx];
  if (s)
    tx_video_session_wait_tasklets(mgr, idx, 0);
  else
    rte_spinlock_unlock(&mgr->mutex[idx]);
  return s;
}

/* call tx_video_session_put always if get successfully; timeout_us bounds both waits */
static inline struct st_tx_video_session_impl* tx_video_session_get_timeout(
    struct st_tx_video_sessions_mgr* mgr, int idx, int timeout_us) {
  if (!mt_spinlock_lock_timeout(mgr->parent, &mgr->mutex[idx], timeout_us)) return NULL;
  struct st_tx_video_session_impl* s = mgr->sessions[idx];
  if (s && tx_video_session_wait_tasklets(mgr, idx, timeout_us) < 0) s = NULL;
  if (!s) rte_spinlock_unlock(&mgr->mutex[idx]);
  return s;
}

/* call tx_video_session_put always if get successfully */
static inline bool tx_video_session_get_empty(struct st_tx_video_sessions_mgr* mgr,
                                              int idx) {
  rte_spinlock_lock(&mgr->mutex[idx]);
  struct st_tx_video_session_impl* s = mgr->sessions[idx];
  if (s) {
    rte_spinlock_unlock(&mgr->mutex[idx]); /* not null, unlock it */
    return false;
  } else {
    tx_video_session_wait_tasklets(mgr, idx, 0);
    return true;
  }
}

static inline void tx_video_session_put(struct st_tx_video_sessions_mgr* mgr, int idx) {
  rte_spinlock_unlock(&mgr->mutex[idx]);
}

void tx_video_session_cal_cpu_busy(struct mtl_sch_impl* sch,
                                   struct st_tx_video_session_impl* s);
void tx_video_session_clear_cpu_busy(struct st_tx_video_session_impl* s);

static inline bool tx_video_session_is_cpu_busy(struct st_tx_video_session_impl* s) {
  if (s->cpu_busy_score > 95.0) return true;

  return false;
}

static inline float tx_video_session_get_cpu_busy(struct st_tx_video_session_impl* s) {
  return s->cpu_busy_score;
}

int st_tx_video_session_migrate(struct st_tx_video_sessions_mgr* mgr,
                                struct st_tx_video_session_impl* s, int idx);

void st_tx_video_transmitter_state_cleanup(struct st_tx_video_session_impl* s);

#endif
