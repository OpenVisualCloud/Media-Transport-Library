/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C header for ST22p (compressed video) TX pipeline-layer concurrency unit
 * tests.
 *
 * Exposes the two role-halves of the lock-free TX framebuffer ring so a
 * gtest can drive them from independent threads:
 *   - producer (app):       get_frame (FREE->IN_USER) / put_frame (->ENCODED)
 *   - consumer (transport):  next_frame (ENCODED->IN_TRANSMITTING) /
 *                            frame_done (->FREE)
 *
 * The ctx is hand-initialised in the derive (no-encoder) path so put_frame
 * advances a frame straight to ENCODED, the state next_frame consumes. This
 * isolates the claim/lifecycle state machine so the test can hammer it with
 * many threads and assert single-ownership + conservation + deadlock-freedom.
 */

#ifndef _ST22P_TX_PIPELINE_HARNESS_H_
#define _ST22P_TX_PIPELINE_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#include "mtl_api.h"
#include "st_pipeline_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut22p_tx_ctx ut22p_tx_ctx;

int ut22p_tx_init(void);

ut22p_tx_ctx* ut22p_tx_ctx_create(int framebuff_cnt);
void ut22p_tx_ctx_destroy(ut22p_tx_ctx* ctx);

int ut22p_tx_framebuff_cnt(const ut22p_tx_ctx* ctx);

/**
 * Turn on ST22P_TX_FLAG_BLOCK_GET behaviour for the app side: init the block
 * cond/mutex and set the wait timeout of ut22p_tx_get_frame(). Call before
 * any ut22p_tx_get_frame().
 */
void ut22p_tx_ctx_enable_blocking(ut22p_tx_ctx* ctx, uint64_t timeout_ns);

/** Wait until n threads are blocked in get_frame(); false after 10 s. */
bool ut22p_tx_wait_blocked(ut22p_tx_ctx* ctx, unsigned int n);

/** Frame done of n frames under the wake lock, so no waiter runs before the last. Each
 *  takes that lock too, so it must be recursive: allow it before any thread waits. */
void ut22p_tx_ctx_allow_frames_done_at_once(ut22p_tx_ctx* ctx);
int ut22p_tx_frames_done_at_once(ut22p_tx_ctx* ctx, const uint16_t* idx, int n);

/** The app's ops.notify_frame_available, called with priv. */
void ut22p_tx_set_notify_frame_available(ut22p_tx_ctx* ctx, int (*notify)(void* priv),
                                         void* priv);

/**
 * Turn on ST22_ENCODER_RESP_FLAG_BLOCK_GET behaviour for the encoder-plugin
 * side: init the encode block cond/mutex and set its wait timeout. Call before
 * any ut22p_tx_encode_get_frame().
 */
void ut22p_tx_ctx_enable_encode_blocking(ut22p_tx_ctx* ctx, uint64_t timeout_ns);

/** Switch to the encoder path with a no-op encoder device: put_frame leaves
 *  the frame READY for ut22p_tx_encode_get_frame(). */
void ut22p_tx_ctx_set_encoder(ut22p_tx_ctx* ctx);

/** Set ctx->ready, as st22p_tx_create() does once the session is built. */
void ut22p_tx_set_ready(ut22p_tx_ctx* ctx, bool ready);

/** Wake a blocking get_frame sleeper (wraps st22p_tx_wake_block). */
void ut22p_tx_wake_block(ut22p_tx_ctx* ctx);
/* Runs once, before the next lock of a mutex of the pipeline. */
void ut22p_tx_before_lock(void (*hook)(void* arg), void* arg);
int ut22p_tx_set_block_timeout(ut22p_tx_ctx* ctx, uint64_t timeout_ns);

/** Wake a blocking encode_get_frame sleeper, via the callback the encoder
 * device is registered with (wraps tx_st22p_encode_wake_block). */
void ut22p_tx_encode_wake_block(ut22p_tx_ctx* ctx);

/** The first two steps of st22p_tx_free(): begin_destroy, then wake_on_destroy.
 *  That wakes both block conds, so enable both blockings first. */
void ut22p_tx_begin_destroy(ut22p_tx_ctx* ctx);

/* encoder-plugin side: claim READY->IN_ENCODING. Returns 0 when a frame was
 * handed back, -EBUSY when none was. */
int ut22p_tx_encode_get_frame(ut22p_tx_ctx* ctx);
/* the same with the frame, and what the encoder does when it is done with it */
struct st22_encode_frame_meta* ut22p_tx_encode_get_meta(ut22p_tx_ctx* ctx);
int ut22p_tx_encode_put_meta(ut22p_tx_ctx* ctx, struct st22_encode_frame_meta* frame);

/** Set the mock PTP wall-clock time returned by mt_get_ptp_time(). */
void ut22p_tx_set_ptp_ns(ut22p_tx_ctx* ctx, uint64_t ns);

/** OR the given bits into ops.flags (e.g. ST22P_TX_FLAG_DROP_WHEN_LATE). */
void ut22p_tx_set_flags(ut22p_tx_ctx* ctx, uint32_t flags);

/** Set ops.fps and the cached frame period tx_st22p_if_frame_late() reads. */
void ut22p_tx_set_fps(ut22p_tx_ctx* ctx, enum st_fps fps);

/** Cache the period of cached_fps as create() does, then point ops.fps at
 * ops_fps. One call, so the two writes cannot be ordered the other way. */
void ut22p_tx_set_fps_mismatch(ut22p_tx_ctx* ctx, enum st_fps cached_fps,
                               enum st_fps ops_fps);

/** Register ops.notify_frame_done. */
void ut22p_tx_set_notify_frame_done(ut22p_tx_ctx* ctx,
                                    int (*cb)(void* priv, struct st_frame* frame),
                                    void* priv);

/** Register ops.notify_frame_late. */
void ut22p_tx_set_notify_frame_late(ut22p_tx_ctx* ctx,
                                    int (*cb)(void* priv, uint64_t epoch_skipped),
                                    void* priv);

/* producer (app) side */
struct st_frame* ut22p_tx_get_frame(ut22p_tx_ctx* ctx);
int ut22p_tx_put_frame(ut22p_tx_ctx* ctx, struct st_frame* frame);

/* Cancel a got frame: IN_USER -> FREE (wraps st22p_tx_put_frame_abort). */
int ut22p_tx_put_frame_abort(ut22p_tx_ctx* ctx, struct st_frame* frame);

/* consumer (transport) side: returns 0 and sets *idx on success, -EBUSY when
 * no ENCODED frame is pending. */
int ut22p_tx_next_frame(ut22p_tx_ctx* ctx, uint16_t* idx);
int ut22p_tx_frame_done(ut22p_tx_ctx* ctx, uint16_t idx);
/* the same with the status the transport tells */
int ut22p_tx_frame_done_status(ut22p_tx_ctx* ctx, uint16_t idx,
                               enum st_frame_status status);

/* Buffer index that a user-facing frame belongs to. */
int ut22p_tx_frame_idx(const struct st_frame* frame);

/* 1 if every framebuffer is back in the FREE state (no leak). */
int ut22p_tx_all_free(const ut22p_tx_ctx* ctx);

/* Raw stat value of framebuffer i (for diagnostics). */
int ut22p_tx_frame_stat(const ut22p_tx_ctx* ctx, int i);

/**
 * Run create_transport against a stub transport create, then fire the late
 * callback it registered the way the transport session does. Returns the
 * callback's return, or -ENOENT when no late callback was registered.
 */
int ut22p_tx_transport_report_late(ut22p_tx_ctx* ctx, uint64_t epoch_skipped);

/**
 * Call st22p_tx_create() on a bare instance with one port, named in
 * ops->port.port[0] by this call. For create paths that fail before any
 * transport or encoder is needed.
 */
st22p_tx_handle ut22p_tx_create(struct st22p_tx_ops* ops);

/** st22p_tx_free() of a session with frame_cnt frames put and an encoder plugin that has
 *  not seen them yet. Returns how many of them the transport took. */
int ut22p_tx_free_with_plugin(int frame_cnt);

/** The same with 3 frames, for the app's callbacks on the plugin's thread that read the
 *  handle: how many ran during the free, and in how many the read failed. fails: the
 *  plugin fails each frame. */
int ut22p_tx_free_plugin_reads(bool fails, int* bad_reads);
/** The same with no frame and a worker that waits up to 10 s in get_frame of the plugin.
 *  Returns the ms that it took; *calls_left: the calls of the worker that still run when
 *  the plugin is given back. */
int ut22p_tx_free_with_blocked_encoder(uint32_t* calls_left);

#ifdef __cplusplus
}
#endif

#endif /* _ST22P_TX_PIPELINE_HARNESS_H_ */
