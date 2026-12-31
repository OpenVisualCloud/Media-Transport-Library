/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/*
 * mt_handle_guard.h — public session-handle lifecycle gate. Closes the
 * use-after-free race where a reader thread is preempted between deciding
 * the handle is alive and dereferencing it, while another thread runs
 * *_free() on the same handle.
 *
 * Design:
 *   - Each public-API wrapper struct carries:
 *       _Atomic uint32_t lc_destroying;   (0 alive, MT_HANDLE_CLOSING or MT_HANDLE_GONE)
 *       _Atomic uint32_t lc_refcnt;       (in-flight public-API callers)
 *     plus, for the 8 blocking-capable pipeline ctx types:
 *       void (*wake_on_destroy)(void* self);
 *
 *   - Public APIs use MT_HANDLE_GUARD / MT_HANDLE_GUARD_VOID at entry to
 *     acquire one ref, and MT_HANDLE_RELEASE on every exit path. The
 *     intended pattern is single-exit:
 *
 *       int api(handle h, ...) {
 *         ctx_t* c = h;
 *         int ret;
 *         MT_HANDLE_GUARD(c, MT_HANDLE_X, -EIO);
 *         ...body...
 *         if (err) { ret = -EXXX; goto out; }
 *         ret = 0;
 *       out:
 *         MT_HANDLE_RELEASE(c);
 *         return ret;
 *       }
 *
 *     EVERY return after MT_HANDLE_GUARD must go through MT_HANDLE_RELEASE
 *     (typically via `goto out`). Missing a release is a ref leak that
 *     hangs *_free() forever in mt_handle_drain.
 *     An RX pipeline's transport callback also takes a ref around its call to the
 *     codec plugin. *_free() gives the plugin back while callbacks still run: it waits
 *     for a call in progress, and later callbacks skip the plugin.
 *
 *   - *_free() calls mt_handle_begin_destroy() (CAS 0->CLOSING; one winner; loser
 *     gets -EBUSY), wakes any blocking sleeper via wake_on_destroy, drains
 *     in-flight callers via mt_handle_drain(), then runs the existing
 *     teardown and finally mt_rte_free()s the wrapper. Safe because drain
 *     guarantees no thread holds a bare pointer to the wrapper — sleepers
 *     in the blocking get_frame/put_frame paths keep their ref held across
 *     pthread_cond_timedwait, and the wake_on_destroy hook (cond_broadcast
 *     under block_wake_mutex) wakes them within microseconds so drain
 *     returns promptly.
 *
 *   - A TX *_free() still runs callbacks of the app after mt_handle_begin_destroy(),
 *     until the session's last frame is sent. In a callback a call with
 *     MT_HANDLE_GUARD_CLOSING works until the *_free() calls mt_handle_end(), after the
 *     last callback and before the memory that these calls use is freed. Each other
 *     thread is refused from the start: one that polls until a call fails must stop long
 *     before the handle is freed.
 *     A callback that can run during a *_free() runs between mt_callbacks_begin() and
 *     mt_callbacks_end(): a scheduler has the pair around its loop, for all tasklets,
 *     and code that other threads may run has it around the callback. New code that runs
 *     callbacks outside a tasklet needs the pair. The mark covers the whole scheduler
 *     thread, so a tasklet of the app is not refused while closing.
 *     Use CLOSING if the call gives no new work, does not take the session's lock (the
 *     tasklet holds it in a callback) and does not use a pipeline's transport. If in
 *     doubt, use MT_HANDLE_GUARD.
 *
 * Memory ordering (Dekker store-buffer pattern):
 *   Reader (mt_handle_acquire):  fetch_add(refcnt) SEQ_CST; load(destroying) SEQ_CST.
 *   Writer (mt_handle_begin_destroy + mt_handle_drain):
 *                                CAS(destroying,CLOSING) SEQ_CST; load(refcnt) SEQ_CST.
 *   Writer (mt_handle_end):      store(destroying,GONE) SEQ_CST; load(refcnt) SEQ_CST.
 *   ALL these ops must be SEQ_CST so the C11 SC total order rules out the
 *   reordering window on weakly-ordered architectures (notably ARM).
 *
 * Portability: C11 atomics and DPDK's per-thread variables.
 */

#ifndef _MT_LIB_HANDLE_GUARD_HEAD_H_
#define _MT_LIB_HANDLE_GUARD_HEAD_H_

#include <errno.h>
#include <rte_pause.h>
#include <rte_per_lcore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "mt_header.h" /* enum mt_handle_type */

/* values of lc_destroying, 0 when no *_free() runs */
#define MT_HANDLE_CLOSING (1u) /* mt_handle_begin_destroy() */
#define MT_HANDLE_GONE (2u)    /* mt_handle_end() */

/* > 0 while this thread may run callbacks of a TX session */
RTE_DECLARE_PER_LCORE(int, mt_callback_depth);

static inline void mt_callbacks_begin(void) {
  RTE_PER_LCORE(mt_callback_depth)++;
}

static inline void mt_callbacks_end(void) {
  RTE_PER_LCORE(mt_callback_depth)--;
}

/* closing: the call is one that a callback may make while a *_free() runs */
static inline bool mt_handle_refused(uint32_t destroying, bool closing) {
  if (!destroying) return false;
  if (!closing || destroying == MT_HANDLE_GONE) return true;
  return !RTE_PER_LCORE(mt_callback_depth);
}

/* ---- acquire / release ---- */

/* Returns 0 on success (caller owns one ref);
 *        -EIO if the handle is dying, see mt_handle_refused(), or of the wrong type.
 *
 * On failure no ref is held and no further cleanup is needed. */
static inline int mt_handle_acquire_as(_Atomic uint32_t* destroying,
                                       _Atomic uint32_t* refcnt,
                                       enum mt_handle_type* type,
                                       enum mt_handle_type want, bool closing) {
  /* Fast type reject: the type field is set once at *_create before the
   * handle is published to the caller and never mutated, so a plain load
   * is race-free. */
  if (*type != want) return -EIO;

  /* Fast destroying reject: avoid the inc-then-undo dance in the common
   * post-destroy case. ACQUIRE pairs with the writer's RELEASE-ish
   * publication of the destroying flag (the SEQ_CST CAS). */
  if (mt_handle_refused(atomic_load_explicit(destroying, memory_order_acquire), closing))
    return -EIO;

  /* SEQ_CST mandatory here: this fetch_add and the following destroying
   * load form one half of a store-buffer / Dekker pair with the writer's
   * SEQ_CST CAS on destroying and SEQ_CST drain-load on refcnt. All four
   * ops must lie in the C11 SC total order. */
  atomic_fetch_add_explicit(refcnt, 1, memory_order_seq_cst);
  if (mt_handle_refused(atomic_load_explicit(destroying, memory_order_seq_cst),
                        closing)) {
    atomic_fetch_sub_explicit(refcnt, 1, memory_order_release);
    return -EIO;
  }
  return 0;
}

static inline int mt_handle_acquire(_Atomic uint32_t* destroying,
                                    _Atomic uint32_t* refcnt, enum mt_handle_type* type,
                                    enum mt_handle_type want) {
  return mt_handle_acquire_as(destroying, refcnt, type, want, false);
}

static inline void mt_handle_release(_Atomic uint32_t* refcnt) {
  atomic_fetch_sub_explicit(refcnt, 1, memory_order_release);
}

/* ---- destroy claim (CAS) + drain ---- */

/* Returns 0 if THIS caller wins the destroy race (caller proceeds to tear
 * down the inner session);
 *        -EIO on type mismatch (no state mutation; matches the historic
 *              return value of every *_free type check);
 *        -EBUSY if another thread is already destroying this handle. */
static inline int mt_handle_begin_destroy(_Atomic uint32_t* destroying,
                                          enum mt_handle_type* type,
                                          enum mt_handle_type want) {
  if (*type != want) return -EIO;
  uint32_t expected = 0;
  if (!atomic_compare_exchange_strong_explicit(destroying, &expected, MT_HANDLE_CLOSING,
                                               memory_order_seq_cst,  /* success */
                                               memory_order_acquire)) /* failure */
    return -EBUSY;
  return 0;
}

/* Spin until all in-flight public-API callers have decremented refcnt.
 *
 * SEQ_CST mandatory on the load (Dekker pair completion). DO NOT relax to
 * ACQUIRE: ACQUIRE loads are not part of the C11 SC total order, opening a
 * reordering window where a reader's inc lands AFTER this load returns 0
 * but BEFORE the reader observes destroying=1. */
static inline void mt_handle_drain(_Atomic uint32_t* refcnt) {
  while (atomic_load_explicit(refcnt, memory_order_seq_cst) > 0) rte_pause();
}

/* The winner of mt_handle_begin_destroy() refuses the last calls, too, and waits for
 * those that run. */
static inline void mt_handle_end(_Atomic uint32_t* destroying, _Atomic uint32_t* refcnt) {
  atomic_store_explicit(destroying, MT_HANDLE_GONE, memory_order_seq_cst);
  mt_handle_drain(refcnt);
}

/* ---- acquire-or-return macros ---- */

/* MT_HANDLE_GUARD: acquire one ref or fail-return.
 * Use as the FIRST executable statement of every public API.
 *
 * Every exit path after this macro MUST call MT_HANDLE_RELEASE (typically
 * via single-exit `goto out;`). A missing release leaks a ref and hangs
 * *_free() forever in mt_handle_drain. */
#define MT_HANDLE_GUARD(impl, want_type, errret)                                     \
  do {                                                                               \
    if (mt_handle_acquire(&(impl)->lc_destroying, &(impl)->lc_refcnt, &(impl)->type, \
                          (want_type)) < 0)                                          \
      return (errret);                                                               \
  } while (0)

/* MT_HANDLE_GUARD for a call that a callback may make while a TX *_free() runs. */
#define MT_HANDLE_GUARD_CLOSING(impl, want_type, errret)                                \
  do {                                                                                  \
    if (mt_handle_acquire_as(&(impl)->lc_destroying, &(impl)->lc_refcnt, &(impl)->type, \
                             (want_type), true) < 0)                                    \
      return (errret);                                                                  \
  } while (0)

/* For void-returning APIs (the 5 *_rx_put_mbuf entry points). */
#define MT_HANDLE_GUARD_VOID(impl, want_type)                                        \
  do {                                                                               \
    if (mt_handle_acquire(&(impl)->lc_destroying, &(impl)->lc_refcnt, &(impl)->type, \
                          (want_type)) < 0)                                          \
      return;                                                                        \
  } while (0)

/* Pair with MT_HANDLE_GUARD / MT_HANDLE_GUARD_VOID. */
#define MT_HANDLE_RELEASE(impl) mt_handle_release(&(impl)->lc_refcnt)

#endif /* _MT_LIB_HANDLE_GUARD_HEAD_H_ */
