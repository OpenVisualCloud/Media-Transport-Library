/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "mt_admin.h"

#include "dev/mt_dev.h"
#include "mt_log.h"
#include "mt_sch.h"
#include "st2110/pipeline/st_session.h"
#include "st2110/st_rx_video_session.h"
#include "st2110/st_tx_video_session.h"

static inline struct mt_admin* mt_get_admin(struct mtl_main_impl* impl) {
  return &impl->admin;
}

static int admin_cal_cpu_busy(struct mtl_main_impl* impl) {
  struct mtl_sch_impl* sch;
  struct st_tx_video_sessions_mgr* tx_mgr;
  struct st_tx_video_session_impl* tx_s;
  struct st_rx_video_sessions_mgr* rx_mgr;
  struct st_rx_video_session_impl* rx_s;

  for (int sch_idx = 0; sch_idx < MT_MAX_SCH_NUM; sch_idx++) {
    sch = mt_sch_instance(impl, sch_idx);
    if (!mt_sch_started(sch)) continue;

    /* cal tx video cpu */
    tx_mgr = &sch->tx_video_mgr;
    for (int j = 0; j < tx_mgr->max_idx; j++) {
      tx_s = tx_video_session_get(tx_mgr, j);
      if (tx_s) {
        tx_video_session_cal_cpu_busy(sch, tx_s);
        tx_video_session_put(tx_mgr, j);
      }
    }

    /* cal rx video cpu */
    rx_mgr = &sch->rx_video_mgr;
    for (int j = 0; j < rx_mgr->max_idx; j++) {
      rx_s = rx_video_session_get(rx_mgr, j);
      if (rx_s) {
        rx_video_session_cal_cpu_busy(sch, rx_s);
        rx_video_session_put(rx_mgr, j);
      }
    }
  }

  return 0;
}

static int admin_clear_cpu_busy(struct mtl_main_impl* impl) {
  struct mtl_sch_impl* sch;
  struct st_tx_video_sessions_mgr* tx_mgr;
  struct st_tx_video_session_impl* tx_s;
  struct st_rx_video_sessions_mgr* rx_mgr;
  struct st_rx_video_session_impl* rx_s;

  for (int sch_idx = 0; sch_idx < MT_MAX_SCH_NUM; sch_idx++) {
    sch = mt_sch_instance(impl, sch_idx);
    if (!mt_sch_started(sch)) continue;

    /* cal tx video cpu */
    tx_mgr = &sch->tx_video_mgr;
    for (int j = 0; j < tx_mgr->max_idx; j++) {
      tx_s = tx_video_session_get(tx_mgr, j);
      if (tx_s) {
        tx_video_session_clear_cpu_busy(tx_s);
        tx_video_session_put(tx_mgr, j);
      }
    }

    /* cal rx video cpu */
    rx_mgr = &sch->rx_video_mgr;
    for (int j = 0; j < rx_mgr->max_idx; j++) {
      rx_s = rx_video_session_get(rx_mgr, j);
      if (rx_s) {
        rx_video_session_clear_cpu_busy(rx_s);
        rx_video_session_put(rx_mgr, j);
      }
    }
  }

  return 0;
}

static inline int tx_video_quota_mbs(struct st_tx_video_session_impl* s) {
  if (s->st22_handle)
    return s->st22_handle->quota_mbs;
  else
    return s->st20_handle->quota_mbs;
}

static inline void tx_video_set_sch(struct st_tx_video_session_impl* s,
                                    struct mtl_sch_impl* sch) {
  if (s->st22_handle)
    s->st22_handle->sch = sch;
  else
    s->st20_handle->sch = sch;
}

static int tx_video_migrate_to(struct st_tx_video_session_impl* s, int from_idx,
                               int quota_mbs, struct mtl_sch_impl* from_sch,
                               struct mtl_sch_impl* to_sch) {
  struct st_tx_video_sessions_mgr* to_tx_mgr = &to_sch->tx_video_mgr;
  int to_midx = to_tx_mgr->idx;
  struct st_tx_video_sessions_mgr* from_tx_mgr = &from_sch->tx_video_mgr;
  int from_midx = from_tx_mgr->idx;

  mt_pthread_mutex_lock(&to_sch->tx_video_mgr_mutex);
  mt_pthread_mutex_lock(&from_sch->tx_video_mgr_mutex);
  struct st_tx_video_session_impl* got = tx_video_session_get(from_tx_mgr, from_idx);
  /* a free and a create since the scan may have put another session in the slot */
  if (!got || got != s || (!s->st20_handle && !s->st22_handle) ||
      tx_video_quota_mbs(s) != quota_mbs) {
    if (got) tx_video_session_put(from_tx_mgr, from_idx);
    err("%s, session(%d,%d) gone\n", __func__, from_midx, from_idx);
    mt_pthread_mutex_unlock(&from_sch->tx_video_mgr_mutex);
    mt_pthread_mutex_unlock(&to_sch->tx_video_mgr_mutex);
    return -EIO;
  }
  float busy = tx_video_session_get_cpu_busy(s);
  int i;
  /* find one empty slot in the new sch */
  for (i = 0; i < ST_SCH_MAX_TX_VIDEO_SESSIONS; i++) {
    if (!tx_video_session_get_empty(to_tx_mgr, i)) continue;
    /* remove from old sch */
    from_tx_mgr->sessions[from_idx] = NULL;
    /* migrate resource */
    st_tx_video_session_migrate(to_tx_mgr, s, i);
    /* link to new sch */
    to_tx_mgr->sessions[i] = s;
    to_tx_mgr->max_idx = RTE_MAX(to_tx_mgr->max_idx, i + 1);
    tx_video_set_sch(s, to_sch);
    tx_video_session_put(to_tx_mgr, i);
    break;
  }
  tx_video_session_put(from_tx_mgr, from_idx);
  mt_pthread_mutex_unlock(&from_sch->tx_video_mgr_mutex);
  mt_pthread_mutex_unlock(&to_sch->tx_video_mgr_mutex);
  /* the session stays where it is */
  if (i == ST_SCH_MAX_TX_VIDEO_SESSIONS) {
    info("%s, no free slot on (%d) for session(%d,%d)\n", __func__, to_midx, from_midx,
         from_idx);
    return -ENOSPC;
  }

  info("%s, session(%d,%d,%f) move to (%d,%d)\n", __func__, from_midx, from_idx, busy,
       to_midx, i);

  return 0;
}

static int admin_tx_video_migrate(struct mtl_main_impl* impl, bool* migrated) {
  struct st_tx_video_session_impl* busy_s = NULL;
  struct mtl_sch_impl* from_sch = NULL;
  int busy_idx = 0, quota_mbs = 0;
  int ret;

  for (int sch_idx = 0; sch_idx < MT_MAX_SCH_NUM; sch_idx++) {
    struct mtl_sch_impl* sch = mt_sch_instance(impl, sch_idx);
    if (!mt_sch_started(sch)) continue;
    if (!mt_sch_has_busy(sch)) continue;

    /* check if any busy session in this cpu */
    struct st_tx_video_session_impl* busy_s_in_sch = NULL;
    struct st_tx_video_sessions_mgr* tx_mgr = &sch->tx_video_mgr;
    for (int j = 0; j < tx_mgr->max_idx; j++) {
      struct st_tx_video_session_impl* tx_s = tx_video_session_get(tx_mgr, j);
      if (!tx_s) continue;
      /* a create publishes the session, then stores its handle under this lock */
      if ((tx_s->st20_handle || tx_s->st22_handle) &&
          tx_video_session_is_cpu_busy(tx_s)) {
        busy_s_in_sch = tx_s; /* last one as the busy one */
        busy_idx = j;
        /* a free may follow the put */
        quota_mbs = tx_video_quota_mbs(tx_s);
      }
      tx_video_session_put(tx_mgr, j);
    }

    if (busy_s_in_sch) {
      mt_sch_set_cpu_busy(sch, true);
      busy_s = busy_s_in_sch; /* last one as the busy one */
      from_sch = sch;
    }
  }

  if (!busy_s) return 0; /* no busy session */

  if (quota_mbs >= from_sch->data_quota_mbs_total) {
    return 0; /* only one video session in this sch */
  }

  dbg("%s, find one busy session(%d,%d)\n", __func__, from_sch->idx, busy_idx);
  mt_sch_mask_t mask = MT_SCH_MASK_ALL;
  do {
    struct mtl_sch_impl* to_sch = mt_sch_get_by_socket(impl, quota_mbs, from_sch->type,
                                                       mask, mt_sch_socket_id(from_sch));
    if (!to_sch) {
      err("%s, no idle sch for session(%d,%d)\n", __func__, from_sch->idx, busy_idx);
      return -EIO;
    }

    mt_pthread_mutex_lock(&to_sch->tx_video_mgr_mutex);
    st_tx_video_sessions_sch_init(impl, to_sch); /* ensure video sch context */
    mt_pthread_mutex_unlock(&to_sch->tx_video_mgr_mutex);

    ret = tx_video_migrate_to(busy_s, busy_idx, quota_mbs, from_sch, to_sch);
    if (ret < 0) mt_sch_put(to_sch, quota_mbs); /* put back new sch */
    mask &= ~MTL_BIT64(to_sch->idx);
  } while (ret == -ENOSPC);
  if (ret < 0) {
    err("%s, session(%d,%d) migrate to fail\n", __func__, from_sch->idx, busy_idx);
    return ret;
  }
  mt_sch_put(from_sch, quota_mbs); /* put back old sch */
  *migrated = true;
  return 0;
}

static inline int rx_video_quota_mbs(struct st_rx_video_session_impl* s) {
  if (s->st22_handle)
    return s->st22_handle->quota_mbs;
  else
    return s->st20_handle->quota_mbs;
}

static inline void rx_video_set_sch(struct st_rx_video_session_impl* s,
                                    struct mtl_sch_impl* sch) {
  if (s->st22_handle)
    s->st22_handle->sch = sch;
  else
    s->st20_handle->sch = sch;
}

static int rx_video_migrate_to(struct mtl_main_impl* impl,
                               struct st_rx_video_session_impl* s, int from_idx,
                               int quota_mbs, struct mtl_sch_impl* from_sch,
                               struct mtl_sch_impl* to_sch) {
  struct st_rx_video_sessions_mgr* to_rx_mgr = &to_sch->rx_video_mgr;
  int to_midx = to_rx_mgr->idx;
  struct st_rx_video_sessions_mgr* from_rx_mgr = &from_sch->rx_video_mgr;
  int from_midx = from_rx_mgr->idx;

  mt_pthread_mutex_lock(&to_sch->rx_video_mgr_mutex);
  mt_pthread_mutex_lock(&from_sch->rx_video_mgr_mutex);
  struct st_rx_video_session_impl* got = rx_video_session_get(from_rx_mgr, from_idx);
  /* a free and a create since the scan may have put another session in the slot */
  if (!got || got != s || (!s->st20_handle && !s->st22_handle) ||
      rx_video_quota_mbs(s) != quota_mbs || !rx_video_session_can_migrate(s)) {
    if (got) rx_video_session_put(from_rx_mgr, from_idx);
    err("%s, session(%d,%d) gone\n", __func__, from_midx, from_idx);
    mt_pthread_mutex_unlock(&from_sch->rx_video_mgr_mutex);
    mt_pthread_mutex_unlock(&to_sch->rx_video_mgr_mutex);
    return -EIO;
  }
  float busy = rx_video_session_get_cpu_busy(s);
  int i;
  /* find one empty slot in the new sch */
  for (i = 0; i < ST_SCH_MAX_RX_VIDEO_SESSIONS; i++) {
    if (!rx_video_session_get_empty(to_rx_mgr, i)) continue;
    /* remove from old sch */
    from_rx_mgr->sessions[from_idx] = NULL;
    /* migrate resource */
    st_rx_video_session_migrate(impl, to_rx_mgr, s, i);
    /* link to new sch */
    to_rx_mgr->sessions[i] = s;
    to_rx_mgr->max_idx = RTE_MAX(to_rx_mgr->max_idx, i + 1);
    rx_video_set_sch(s, to_sch);
    rx_video_session_put(to_rx_mgr, i);
    break;
  }
  rx_video_session_put(from_rx_mgr, from_idx);
  mt_pthread_mutex_unlock(&from_sch->rx_video_mgr_mutex);
  mt_pthread_mutex_unlock(&to_sch->rx_video_mgr_mutex);
  /* the session stays where it is */
  if (i == ST_SCH_MAX_RX_VIDEO_SESSIONS) {
    info("%s, no free slot on (%d) for session(%d,%d)\n", __func__, to_midx, from_midx,
         from_idx);
    return -ENOSPC;
  }

  info("%s, session(%d,%d,%f) move to (%d,%d)\n", __func__, from_midx, from_idx, busy,
       to_midx, i);

  return 0;
}

static int admin_rx_video_migrate(struct mtl_main_impl* impl, bool* migrated) {
  struct st_rx_video_session_impl* busy_s = NULL;
  struct mtl_sch_impl* from_sch = NULL;
  int busy_idx = 0, quota_mbs = 0;
  int ret;

  for (int sch_idx = 0; sch_idx < MT_MAX_SCH_NUM; sch_idx++) {
    struct mtl_sch_impl* sch = mt_sch_instance(impl, sch_idx);
    if (!mt_sch_started(sch)) continue;
    if (!mt_sch_has_busy(sch)) continue;

    /* check if any busy session in this cpu */
    struct st_rx_video_session_impl* busy_s_in_sch = NULL;
    struct st_rx_video_sessions_mgr* rx_mgr = &sch->rx_video_mgr;
    for (int j = 0; j < rx_mgr->max_idx; j++) {
      struct st_rx_video_session_impl* rx_s = rx_video_session_get(rx_mgr, j);
      if (!rx_s) continue;
      /* a create publishes the session, then stores its handle under this lock */
      if ((rx_s->st20_handle || rx_s->st22_handle) &&
          rx_video_session_can_migrate(rx_s) && rx_video_session_is_cpu_busy(rx_s)) {
        busy_s_in_sch = rx_s; /* last one as the busy one */
        busy_idx = j;
        /* a free may follow the put */
        quota_mbs = rx_video_quota_mbs(rx_s);
      }
      rx_video_session_put(rx_mgr, j);
    }

    if (busy_s_in_sch) {
      mt_sch_set_cpu_busy(sch, true);
      busy_s = busy_s_in_sch; /* last one as the busy one */
      from_sch = sch;
    }
  }

  if (!busy_s) return 0; /* no busy session */

  if (quota_mbs >= from_sch->data_quota_mbs_total) {
    return 0; /* only one video session in this sch */
  }

  dbg("%s, find one busy session(%d,%d)\n", __func__, from_sch->idx, busy_idx);
  struct mtl_sch_impl* to_sch = mt_sch_get_by_socket(
      impl, quota_mbs, from_sch->type, MT_SCH_MASK_ALL, mt_sch_socket_id(from_sch));
  if (!to_sch) {
    err("%s, no idle sch for session(%d,%d)\n", __func__, from_sch->idx, busy_idx);
    return -EIO;
  }

  mt_pthread_mutex_lock(&to_sch->rx_video_mgr_mutex);
  st_rx_video_sessions_sch_init(impl, to_sch); /* ensure video sch context */
  mt_pthread_mutex_unlock(&to_sch->rx_video_mgr_mutex);

  ret = rx_video_migrate_to(impl, busy_s, busy_idx, quota_mbs, from_sch, to_sch);
  if (ret < 0) {
    err("%s, session(%d,%d) migrate fail\n", __func__, from_sch->idx, busy_idx);
    mt_sch_put(to_sch, quota_mbs); /* put back new sch */
    return ret;
  }
  mt_sch_put(from_sch, quota_mbs); /* put back old sch */
  *migrated = true;
  return 0;
}

static void admin_wakeup_thread(struct mt_admin* admin) {
  mt_pthread_mutex_lock(&admin->admin_wake_mutex);
  admin->admin_wake = true;
  mt_pthread_cond_signal(&admin->admin_wake_cond);
  mt_pthread_mutex_unlock(&admin->admin_wake_mutex);
}

static void admin_alarm_handler(void* param) {
  struct mtl_main_impl* impl = param;
  struct mt_admin* admin = mt_get_admin(impl);

  admin_wakeup_thread(admin);
}

static int admin_func(struct mtl_main_impl* impl) {
  struct mt_admin* admin = mt_get_admin(impl);

  mt_dev_link_poll(impl);
  st_session_watch_all(impl);
  if (!rte_atomic32_read(&admin->admin_stop))
    rte_eal_alarm_set(MT_ADMIN_LINK_POLL_US, admin_alarm_handler, impl);
  admin->link_polls++;
  if ((uint64_t)admin->link_polls * MT_ADMIN_LINK_POLL_US < admin->period_us) return 0;
  admin->link_polls = 0;
  dbg("%s, start\n", __func__);

  mt_update_admin_port_stats(impl);

  admin_cal_cpu_busy(impl);

  bool migrated = false;
  /* only one migrate(both tx and rx) for this period */
  if (mt_user_tx_video_migrate(impl)) {
    admin_tx_video_migrate(impl, &migrated);
  }
  if (!migrated && mt_user_rx_video_migrate(impl)) {
    admin_rx_video_migrate(impl, &migrated);
  }

  if (migrated) admin_clear_cpu_busy(impl);

  mt_reset_admin_port_stats(impl);

  return 0;
}

static void* admin_thread(void* arg) {
  struct mtl_main_impl* impl = arg;
  struct mt_admin* admin = mt_get_admin(impl);

  info("%s, start\n", __func__);
  while (rte_atomic32_read(&admin->admin_stop) == 0) {
    mt_pthread_mutex_lock(&admin->admin_wake_mutex);
    while (!admin->admin_wake && !rte_atomic32_read(&admin->admin_stop))
      mt_pthread_cond_wait(&admin->admin_wake_cond, &admin->admin_wake_mutex);
    admin->admin_wake = false;
    mt_pthread_mutex_unlock(&admin->admin_wake_mutex);

    if (!rte_atomic32_read(&admin->admin_stop)) admin_func(impl);
  }
  info("%s, stop\n", __func__);

  return NULL;
}

int mt_admin_init(struct mtl_main_impl* impl) {
  struct mt_admin* admin = mt_get_admin(impl);

  admin->period_us = 6 * US_PER_S; /* 6s */
  mt_pthread_mutex_init(&admin->admin_wake_mutex, NULL);
  mt_pthread_cond_init(&admin->admin_wake_cond, NULL);
  rte_atomic32_set(&admin->admin_stop, 0);

  int ret = pthread_create(&admin->admin_tid, NULL, admin_thread, impl);
  if (ret < 0) return ret;
  mtl_thread_setname(admin->admin_tid, "mtl_admin");

  rte_eal_alarm_set(MT_ADMIN_LINK_POLL_US, admin_alarm_handler, impl);

  return 0;
}

int mt_admin_uinit(struct mtl_main_impl* impl) {
  struct mt_admin* admin = mt_get_admin(impl);

  if (admin->admin_tid) {
    rte_atomic32_set(&admin->admin_stop, 1);
    admin_wakeup_thread(admin);
    pthread_join(admin->admin_tid, NULL);
    admin->admin_tid = 0;
  }
  while (rte_eal_alarm_cancel(admin_alarm_handler, impl) == -EINPROGRESS) mt_sleep_ms(1);

  mt_pthread_mutex_destroy(&admin->admin_wake_mutex);
  mt_pthread_cond_destroy(&admin->admin_wake_cond);
  return 0;
}
