/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "st_frame_pool.h"

void st_frame_pool_init(struct st_frame_pool* pool, void* slots, size_t slot_size,
                        uint16_t cnt) {
  pool->slots = slots;
  pool->slot_size = slot_size;
  pool->cnt = cnt;
  atomic_store_explicit(&pool->seq_number, 0, memory_order_relaxed);

  for (uint16_t i = 0; i < cnt; i++) {
    struct st_frame_slot* slot = st_frame_pool_slot(pool, i);
    slot->idx = i;
    atomic_store(&slot->stat, 0);
  }
}

void st_frame_pool_uinit(struct st_frame_pool* pool) {
  pool->slots = NULL;
  pool->cnt = 0;
}

void st_frame_pool_stat_str(struct st_frame_pool* pool, const char** stat_names,
                            uint32_t stat_cnt, char* str, size_t size) {
  uint16_t cnt[ST_FRAME_STAT_MAX] = {0};
  size_t offset = 0;

  for (uint16_t i = 0; i < pool->cnt; i++) {
    uint32_t stat = st_frame_slot_get(st_frame_pool_slot(pool, i));
    if (stat < stat_cnt && stat < ST_FRAME_STAT_MAX) cnt[stat]++;
  }

  str[0] = '\0';
  for (uint32_t stat = 0; stat < ST_FRAME_STAT_MAX; stat++) {
    if (cnt[stat] && offset < size)
      offset +=
          snprintf(str + offset, size - offset, "%s:%u ", stat_names[stat], cnt[stat]);
  }
}

void st_frame_waiter_init(struct st_frame_waiter* w, bool block,
                          enum st_frame_wake wake) {
  mt_pthread_mutex_init(&w->mutex, NULL);
  mt_pthread_cond_wait_init(&w->cond);
  w->timeout_ns = NS_PER_S;
  w->block = block;
  w->wake = wake;
  w->wake_pending = false;
  w->wake_cnt = 0;
}

void st_frame_waiter_uinit(struct st_frame_waiter* w) {
  mt_pthread_mutex_destroy(&w->mutex);
  mt_pthread_cond_destroy(&w->cond);
}

void st_frame_waiter_notify(struct st_frame_waiter* w) {
  if (!w->block) return;
  /* signal only, the waiter claims the frame itself */
  mt_pthread_mutex_lock(&w->mutex);
  mt_pthread_cond_signal(&w->cond);
  mt_pthread_mutex_unlock(&w->mutex);
}

void st_frame_waiter_wake_block(struct st_frame_waiter* w) {
  mt_pthread_mutex_lock(&w->mutex);
  if (w->wake == ST_FRAME_WAKE_KEPT) {
    w->wake_pending = true;
    mt_pthread_cond_broadcast(&w->cond); /* the first thread to run takes it */
  } else {
    w->wake_cnt++;
    mt_pthread_cond_signal(&w->cond);
  }
  mt_pthread_mutex_unlock(&w->mutex);
}

void st_frame_waiter_wake_destroy(struct st_frame_waiter* w) {
  mt_pthread_mutex_lock(&w->mutex);
  mt_pthread_cond_broadcast(&w->cond);
  mt_pthread_mutex_unlock(&w->mutex);
}

void st_frame_waiter_wait_ready(struct st_frame_waiter* w,
                                _Atomic uint32_t* lc_destroying, const bool* ready) {
  if (!w->block) return;
  mt_pthread_mutex_lock(&w->mutex);
  while (!w->wake_pending && !*ready &&
         !atomic_load_explicit(lc_destroying, memory_order_acquire)) {
    if (mt_pthread_cond_timedwait_ns(&w->cond, &w->mutex, w->timeout_ns)) break;
  }
  w->wake_pending = false;
  mt_pthread_mutex_unlock(&w->mutex);
}

void* st_frame_pool_claim_wait(struct st_frame_pool* pool, struct st_frame_waiter* w,
                               _Atomic uint32_t* lc_destroying, const uint16_t* cursor,
                               uint32_t from, uint32_t to, enum st_frame_wait_end end) {
  struct st_frame_slot* slot = st_frame_pool_claim(pool, cursor ? *cursor : 0, from, to);
  if (slot || !w->block) return slot;

  struct timespec deadline;
  (void)clock_gettime(MT_THREAD_TIMEDWAIT_CLOCK_ID, &deadline);
  timespec_add_ns(&deadline, w->timeout_ns);

  mt_pthread_mutex_lock(&w->mutex);
  uint32_t wake_cnt = w->wake_cnt;
  /* Claim with the mutex held, before each sleep: st_frame_waiter_notify() takes the
   * mutex after the slot changed, so either this claim sees the slot or the signal comes
   * after the sleep started. */
  while (!w->wake_pending && !atomic_load_explicit(lc_destroying, memory_order_acquire)) {
    slot = st_frame_pool_claim(pool, cursor ? *cursor : 0, from, to);
    if (slot || w->wake_cnt != wake_cnt) break;
    if (mt_pthread_cond_timedwait(&w->cond, &w->mutex, &deadline)) break;
  }
  w->wake_pending = false;
  mt_pthread_mutex_unlock(&w->mutex);

  bool destroying = atomic_load_explicit(lc_destroying, memory_order_acquire);
  if (end == ST_FRAME_WAIT_END_GIVE_BACK) {
    if (slot && destroying) {
      st_frame_slot_set(slot, from);
      slot = NULL;
    }
  } else if (!slot && !destroying) {
    slot = st_frame_pool_claim(pool, cursor ? *cursor : 0, from, to);
  }
  return slot;
}
