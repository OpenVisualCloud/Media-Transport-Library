/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C header for ST40p (ancillary) TX pipeline-layer concurrency unit tests.
 *
 * Exposes the two role-halves of the lock-free TX framebuffer ring so a
 * gtest can drive them from independent threads:
 *   - producer (app):       get_frame (FREE->IN_USER) / put_frame (->READY)
 *   - consumer (transport):  next_frame (READY->IN_TRANSMITTING) /
 *                            frame_done (->FREE)
 *
 * The harness bypasses create_transport: there is no real DPDK session, the
 * framebuffers are plain heap memory and the ctx is hand-initialised into the
 * "ready" state. This isolates the claim/lifecycle state machine so the test
 * can hammer it with many threads and assert single-ownership + conservation +
 * deadlock-freedom.
 */

#ifndef _ST40P_TX_PIPELINE_HARNESS_H_
#define _ST40P_TX_PIPELINE_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#include "mtl_api.h"
#include "st40_pipeline_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut40p_tx_ctx ut40p_tx_ctx;

int ut40p_tx_init(void);

ut40p_tx_ctx* ut40p_tx_ctx_create(int framebuff_cnt);
void ut40p_tx_ctx_destroy(ut40p_tx_ctx* ctx);

/**
 * Turn on ST40P_TX_FLAG_BLOCK_GET behaviour: init the block cond/mutex, arm the
 * wake_on_destroy hook, and set the blocking get_frame timeout. Call before any
 * blocking get_frame. Mirrors the block setup st40p_tx_create() performs.
 *
 * timeout_ns is how long a blocking get_frame() should wait for a free frame
 * before giving up and returning NULL.
 */
void ut40p_tx_ctx_enable_blocking(ut40p_tx_ctx* ctx, uint64_t timeout_ns);

/** Wait until n threads are blocked in get_frame(); false after 10 s. */
bool ut40p_tx_wait_blocked(ut40p_tx_ctx* ctx, unsigned int n);

/** The app's ops.notify_frame_available, called with priv. */
void ut40p_tx_set_notify_frame_available(ut40p_tx_ctx* ctx, int (*notify)(void* priv),
                                         void* priv);

/**
 * App wake (wraps st40p_tx_wake_block()). Ends a get_frame() blocked at the
 * time of the call; a wake with no thread blocked is a no-op.
 */
void ut40p_tx_wake_block(ut40p_tx_ctx* ctx);

/** The wake a frame done sends (wraps tx_st40p_notify_frame_available()). */
void ut40p_tx_frame_free_wake(ut40p_tx_ctx* ctx);

/**
 * Force ctx->lc_destroying, bypassing the CAS handshake real st40p_tx_free()
 * uses. Lets a test flip the flag mid-call to race the destroy-vs-claim
 * window inside the blocking wait loop, without a full teardown.
 */
void ut40p_tx_force_destroying(ut40p_tx_ctx* ctx);

/** The first two steps of st40p_tx_free(): begin_destroy, then wake_on_destroy. */
void ut40p_tx_begin_destroy(ut40p_tx_ctx* ctx);

/** Turn on ST40P_TX_FLAG_USER_PACING alone. */
void ut40p_tx_ctx_set_user_pacing(ut40p_tx_ctx* ctx);

/**
 * Turn on ST40P_TX_FLAG_DROP_WHEN_LATE with ST40P_TX_FLAG_USER_PACING: next_frame
 * drops a READY frame whose TAI timestamp is a frame_period_ns or more before ptp_ns,
 * the PTP time the session reads.
 */
void ut40p_tx_ctx_set_drop_when_late(ut40p_tx_ctx* ctx, uint64_t frame_period_ns,
                                     uint64_t ptp_ns);

/** Run create_transport against a stub transport create; returns the ops it passed. */
const struct st40_tx_ops* ut40p_tx_transport_ops_of(ut40p_tx_ctx* ctx);

int ut40p_tx_framebuff_cnt(const ut40p_tx_ctx* ctx);

/* producer (app) side */
struct st40_frame_info* ut40p_tx_get_frame(ut40p_tx_ctx* ctx);
int ut40p_tx_put_frame(ut40p_tx_ctx* ctx, struct st40_frame_info* frame);

/* Cancel a got frame: IN_USER -> FREE (wraps st40p_tx_put_frame_abort). */
int ut40p_tx_put_frame_abort(ut40p_tx_ctx* ctx, struct st40_frame_info* frame);

/* consumer (transport) side: returns 0 and sets *idx on success, -EBUSY when
 * no READY frame is pending. */
int ut40p_tx_next_frame(ut40p_tx_ctx* ctx, uint16_t* idx);
int ut40p_tx_frame_done(ut40p_tx_ctx* ctx, uint16_t idx);

/**
 * Set framebuffer i directly to READY state so concurrent-transport tests
 * can prime slots without going through get_frame/put_frame.
 */
void ut40p_tx_set_frame_ready(ut40p_tx_ctx* ctx, int idx);

/* Buffer index that a user-facing frame belongs to. */
int ut40p_tx_frame_idx(const struct st40_frame_info* frame);

/* 1 if every framebuffer is back in the FREE state (no leak). */
int ut40p_tx_all_free(const ut40p_tx_ctx* ctx);

/* Raw stat value of framebuffer i (for diagnostics). */
int ut40p_tx_frame_stat(const ut40p_tx_ctx* ctx, int i);

uint64_t ut40p_tx_stat_frames_sent(const ut40p_tx_ctx* ctx);

/** Register ops.notify_frame_late (and ops.priv). */
void ut40p_tx_set_notify_frame_late(ut40p_tx_ctx* ctx,
                                    int (*cb)(void* priv, uint64_t epoch_skipped),
                                    void* priv);

/**
 * Run create_transport against a stub transport create, then fire the late
 * callback it registered the way the transport session does. Returns the
 * callback's return, or -ENOENT when no late callback was registered.
 */
int ut40p_tx_transport_report_late(ut40p_tx_ctx* ctx, uint64_t epoch_skipped);

/** The pipeline handle, for calling the public st*p API directly. */
st40p_tx_handle ut40p_tx_handle(ut40p_tx_ctx* ctx);

/**
 * Run tx_st40p_init_fbs() then tx_st40p_uinit_fbs() on a fresh ctx, the
 * create-then-free (or create-failure) path. Returns the init result.
 */
int ut40p_tx_fbs_init_uinit(uint16_t framebuff_cnt, uint32_t max_udw_buff_size);

/** Register ops.notify_frame_done (and ops.priv). */
void ut40p_tx_set_notify_frame_done(ut40p_tx_ctx* ctx,
                                    int (*cb)(void* priv, struct st40_frame_info* frame),
                                    void* priv);

#ifdef __cplusplus
}
#endif

#endif /* _ST40P_TX_PIPELINE_HARNESS_H_ */
