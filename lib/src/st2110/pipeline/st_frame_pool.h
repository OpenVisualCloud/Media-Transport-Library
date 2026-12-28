/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/*
 * The frame slots of a pipeline and the threads that wait for one.
 *
 * Every element of a pipeline's frame array starts with a struct st_frame_slot. A slot
 * has one owner at a time and its `stat` says which: a thread owns the slot after it
 * moved `stat` with a CAS (st_frame_slot_claim), and gives it away with a release store
 * (st_frame_slot_set). The states are the pipeline's own enum; the pool knows only that
 * 0 is free.
 *
 * Without the CAS: if only one thread takes slots in some state, it owns the slot as soon
 * as it sees that state. The session's tasklet does so for a FREE slot in RX and for the
 * drop of a late frame in TX. A second taker of such a state needs the CAS in both.
 *
 * TX: FREE -> IN_USER -> READY -> (codec states) -> IN_TRANSMITTING -> FREE
 * RX: FREE -> READY -> (codec states) -> IN_USER -> FREE
 *
 * To wake a thread blocked in st_frame_pool_claim_wait(): st_frame_slot_set() first, then
 * st_frame_waiter_notify(). In the other order the wake can be lost.
 *
 * The states are plain integers here and the slots void*, so each pipeline calls the pool
 * through a few functions with its own types.
 */

#ifndef _ST_LIB_PIPELINE_FRAME_POOL_HEAD_H_
#define _ST_LIB_PIPELINE_FRAME_POOL_HEAD_H_

#include "../st_main.h"

/* The first member of the pipeline's frame struct, next to it a _Static_assert. */
struct st_frame_slot {
  /* the pipeline's frame status enum, 0 is free; a plain read is st_frame_slot_get() */
  _Atomic uint32_t stat;
  uint16_t idx;
  uint32_t seq_number; /* TX only: order of the get_frame calls */
};

/* More than the states of any pipeline, for st_frame_pool_stat_str(). */
#define ST_FRAME_STAT_MAX (16)

struct st_frame_pool {
  void* slots;      /* array of the pipeline's frame struct, owned by the pipeline */
  size_t slot_size; /* sizeof the pipeline's frame struct */
  uint16_t cnt;
  _Atomic uint32_t seq_number; /* TX only: next slot seq_number */
};

/* What a wake_block() does. The pipelines differ. */
enum st_frame_wake {
  /* App TX: it ends the waits in progress, but wakes only one thread. The others end at
   * their next wake or timeout. With no thread waiting it does nothing. */
  ST_FRAME_WAKE_WAITING_ONLY,
  /* App RX and codec: it ends one wait, the next one if no thread waits. */
  ST_FRAME_WAKE_KEPT,
};

/* How st_frame_pool_claim_wait() ends after a wait. The pipelines differ, so each says it
 * where it calls. */
enum st_frame_wait_end {
  /* No slot at the timeout or wake_block(): claim once more. If destroy starts after the
   * wait claimed a slot, the slot is still returned. */
  ST_FRAME_WAIT_END_CLAIM_AGAIN,
  /* No slot at the timeout or wake_block(): return NULL. If destroy starts after the wait
   * claimed a slot, the slot goes back to its old state and NULL is returned. */
  ST_FRAME_WAIT_END_GIVE_BACK,
};

/* One place where threads wait for a slot: the app's get_frame or a codec's. */
struct st_frame_waiter {
  bool block; /* false: get never waits */
  enum st_frame_wake wake;
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  uint64_t timeout_ns;
  /* protected by mutex */
  bool wake_pending; /* ST_FRAME_WAKE_KEPT */
  uint32_t wake_cnt; /* ST_FRAME_WAKE_WAITING_ONLY */
};

/* Set all slots free. `slots` is an array of `cnt` frame structs. */
MT_PRIVATE void st_frame_pool_init(struct st_frame_pool* pool, void* slots,
                                   size_t slot_size, uint16_t cnt);
/* Forget the slots. Call it where the pipeline frees its frame array. */
MT_PRIVATE void st_frame_pool_uinit(struct st_frame_pool* pool);
/* Write the number of slots in each used state, like "F:1 T:2 ". */
MT_PRIVATE void st_frame_pool_stat_str(struct st_frame_pool* pool,
                                       const char** stat_names, uint32_t stat_cnt,
                                       char* str, size_t size);

MT_PRIVATE void st_frame_waiter_init(struct st_frame_waiter* w, bool block,
                                     enum st_frame_wake wake);
MT_PRIVATE void st_frame_waiter_uinit(struct st_frame_waiter* w);
/* A slot changed to the state this waiter wants. Call it after st_frame_slot_set(). */
MT_PRIVATE void st_frame_waiter_notify(struct st_frame_waiter* w);
/* End a wait without a slot, see enum st_frame_wake. */
MT_PRIVATE void st_frame_waiter_wake_block(struct st_frame_waiter* w);
/* End the wait of all threads. Call it after lc_destroying is set. */
MT_PRIVATE void st_frame_waiter_wake_destroy(struct st_frame_waiter* w);
/* For a codec that asks for a frame before the pipeline is ready: wait for a notify, the
 * timeout, a wake_block() or destroy. Nothing wakes it when the pipeline gets ready, and
 * the caller returns no frame in any case. */
MT_PRIVATE void st_frame_waiter_wait_ready(struct st_frame_waiter* w,
                                           _Atomic uint32_t* lc_destroying,
                                           const bool* ready);

/* Claim a slot `from` -> `to`. If there is none and the waiter blocks, wait until there
 * is one, the timeout, a wake_block() or destroy. NULL if no slot. `cursor` is the slot
 * to scan first, NULL for slot 0. The caller holds the handle ref (mt_handle_guard.h). */
MT_PRIVATE void* st_frame_pool_claim_wait(struct st_frame_pool* pool,
                                          struct st_frame_waiter* w,
                                          _Atomic uint32_t* lc_destroying,
                                          const uint16_t* cursor, uint32_t from,
                                          uint32_t to, enum st_frame_wait_end end);

static inline struct st_frame_slot* st_frame_pool_slot(struct st_frame_pool* pool,
                                                       uint16_t idx) {
  return (struct st_frame_slot*)((uint8_t*)pool->slots + idx * pool->slot_size);
}

static inline uint16_t st_frame_pool_next_idx(struct st_frame_pool* pool, uint16_t idx) {
  return (idx + 1 >= pool->cnt) ? 0 : idx + 1;
}

/* It pairs with the store in st_frame_slot_set(): what the last owner wrote to the frame
 * is visible to a thread that sees the new state. Acquire is enough for that; seq_cst is
 * what some of the scans had before they moved here. */
static inline uint32_t st_frame_slot_get(struct st_frame_slot* slot) {
  return atomic_load_explicit(&slot->stat, memory_order_seq_cst);
}

/* Give the slot to the owner of state `stat`. Only the present owner may call it, see the
 * top of this file. */
static inline void st_frame_slot_set(struct st_frame_slot* slot, uint32_t stat) {
  atomic_store_explicit(&slot->stat, stat, memory_order_release);
}

/* False if the slot is no longer in state `from`: another thread was faster. */
static inline bool st_frame_slot_claim(struct st_frame_slot* slot, uint32_t from,
                                       uint32_t to) {
  return atomic_compare_exchange_strong_explicit(
      &slot->stat, &from, to, memory_order_acq_rel, memory_order_relaxed);
}

/* First slot in state `stat`, scanning once around from `start`. It is not claimed. */
static inline void* st_frame_pool_find(struct st_frame_pool* pool, uint16_t start,
                                       uint32_t stat) {
  uint16_t idx = start;

  do {
    struct st_frame_slot* slot = st_frame_pool_slot(pool, idx);
    if (st_frame_slot_get(slot) == stat) return slot;
    idx = st_frame_pool_next_idx(pool, idx);
  } while (idx != start);

  return NULL;
}

/* Slot in state `stat` with the lowest seq_number. It is not claimed. With more than one
 * taker of `stat`, a seq_number read here may already be that of the slot's next use. */
static inline void* st_frame_pool_find_oldest(struct st_frame_pool* pool, uint32_t stat) {
  struct st_frame_slot* oldest = NULL;

  for (uint16_t idx = 0; idx < pool->cnt; idx++) {
    struct st_frame_slot* slot = st_frame_pool_slot(pool, idx);
    if (st_frame_slot_get(slot) == stat &&
        (!oldest || !mt_seq32_greater(slot->seq_number, oldest->seq_number)))
      oldest = slot;
  }

  return oldest;
}

/* Find and claim. After a lost race it scans again, so NULL means that each slot was seen
 * in another state, not that another thread was faster. */
static inline void* st_frame_pool_claim(struct st_frame_pool* pool, uint16_t start,
                                        uint32_t from, uint32_t to) {
  struct st_frame_slot* slot;

  while ((slot = st_frame_pool_find(pool, start, from))) {
    if (st_frame_slot_claim(slot, from, to)) break;
  }

  return slot;
}

/* TX: give a slot just claimed from FREE its place in the order. */
static inline void st_frame_pool_number(struct st_frame_pool* pool,
                                        struct st_frame_slot* slot) {
  slot->seq_number =
      atomic_fetch_add_explicit(&pool->seq_number, 1, memory_order_relaxed);
}

#endif
