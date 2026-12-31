/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C header for ST20p (video) TX pipeline-layer concurrency unit tests.
 *
 * Exposes the two role-halves of the lock-free TX framebuffer ring so a
 * gtest can drive them from independent threads:
 *   - producer (app):       get_frame (FREE->IN_USER) / put_frame (->CONVERTED)
 *   - consumer (transport):  next_frame (CONVERTED->IN_TRANSMITTING) /
 *                            frame_done (->FREE)
 *
 * The ctx is hand-initialised in the derive (no-conversion) path so put_frame
 * advances a frame straight to CONVERTED, the state next_frame consumes. This
 * isolates the claim/lifecycle state machine so the test can hammer it with
 * many threads and assert single-ownership + conservation + deadlock-freedom.
 */

#ifndef _ST20P_TX_PIPELINE_HARNESS_H_
#define _ST20P_TX_PIPELINE_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#include "mtl_api.h"
#include "st_pipeline_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut20p_tx_ctx ut20p_tx_ctx;

int ut20p_tx_init(void);

ut20p_tx_ctx* ut20p_tx_ctx_create(int framebuff_cnt);
void ut20p_tx_ctx_destroy(ut20p_tx_ctx* ctx);

/**
 * Turn on ST20P_TX_FLAG_BLOCK_GET behaviour: init the block cond/mutex, arm the
 * wake_on_destroy hook, and set the blocking get_frame timeout. Call before any
 * blocking get_frame. Mirrors the block setup st20p_tx_create() performs.
 *
 * timeout_ns is how long a blocking get_frame() should wait for a free frame
 * before giving up and returning NULL.
 */
void ut20p_tx_ctx_enable_blocking(ut20p_tx_ctx* ctx, uint64_t timeout_ns);

/** Wait until n threads are blocked in get_frame(); false after 10 s. */
bool ut20p_tx_wait_blocked(ut20p_tx_ctx* ctx, unsigned int n);

/** The app's ops.notify_frame_available, called with priv. */
void ut20p_tx_set_notify_frame_available(ut20p_tx_ctx* ctx, int (*notify)(void* priv),
                                         void* priv);

/**
 * App wake (wraps st20p_tx_wake_block()). Ends a get_frame() blocked at the
 * time of the call; a wake with no thread blocked is a no-op.
 */
void ut20p_tx_wake_block(ut20p_tx_ctx* ctx);

/** The wake a frame done sends (wraps tx_st20p_notify_frame_available()). */
void ut20p_tx_frame_free_wake(ut20p_tx_ctx* ctx);

/**
 * Force ctx->lc_destroying, bypassing the CAS handshake real st20p_tx_free()
 * uses. Lets a test flip the flag mid-call to race the destroy-vs-claim
 * window inside the blocking wait loop, without a full teardown.
 */
void ut20p_tx_force_destroying(ut20p_tx_ctx* ctx);

/** The first two steps of st20p_tx_free(): begin_destroy, then wake_on_destroy. */
void ut20p_tx_begin_destroy(ut20p_tx_ctx* ctx);

int ut20p_tx_framebuff_cnt(const ut20p_tx_ctx* ctx);

/* producer (app) side */
struct st_frame* ut20p_tx_get_frame(ut20p_tx_ctx* ctx);
int ut20p_tx_put_frame(ut20p_tx_ctx* ctx, struct st_frame* frame);

/* Cancel a got frame: IN_USER -> FREE (wraps st20p_tx_put_frame_abort). */
int ut20p_tx_put_frame_abort(ut20p_tx_ctx* ctx, struct st_frame* frame);

/* consumer (transport) side: returns 0 and sets *idx on success, -EBUSY when
 * no CONVERTED frame is pending. */
int ut20p_tx_next_frame(ut20p_tx_ctx* ctx, uint16_t* idx);
int ut20p_tx_frame_done(ut20p_tx_ctx* ctx, uint16_t idx);
/* the same with the status the transport tells */
int ut20p_tx_frame_done_status(ut20p_tx_ctx* ctx, uint16_t idx,
                               enum st_frame_status status);
/* stat_frames_sent and stat_frames_dropped */
void ut20p_tx_frames_counted(ut20p_tx_ctx* ctx, uint64_t* sent, uint64_t* dropped);

/**
 * Enable the two-phase external-frame release lifecycle
 * (ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE). frame_done then parks the frame in
 * IN_USER instead of returning it straight to FREE; the app must call
 * ut20p_tx_notify_ext_frame_free() to hand the slot back. Call before starting
 * any worker thread.
 */
void ut20p_tx_ctx_set_manual_release(ut20p_tx_ctx* ctx);

/**
 * Turn on ST20P_TX_FLAG_DROP_WHEN_LATE with ST20P_TX_FLAG_USER_PACING: next_frame
 * drops a CONVERTED frame whose TAI timestamp is a frame_period_ns or more before
 * ptp_ns, the PTP time the session reads.
 */
void ut20p_tx_ctx_set_drop_when_late(ut20p_tx_ctx* ctx, uint64_t frame_period_ns,
                                     uint64_t ptp_ns);

/**
 * Switch the ctx to the internal-converter path (ctx->derive = false, a stub
 * converter installed): put_ext_frame then converts synchronously and fires
 * notify_frame_done early. Also sets ST20P_TX_FLAG_EXT_FRAME. Call before
 * ut20p_tx_get_frame().
 */
void ut20p_tx_ctx_set_internal_converter(ut20p_tx_ctx* ctx);

/* As ut20p_tx_ctx_set_internal_converter(), but with no internal converter, as
 * when a converter plugin is loaded: frames go through convert_get_frame and
 * convert_put_frame. */
void ut20p_tx_ctx_set_plugin_converter(ut20p_tx_ctx* ctx);

/** Wraps st20p_tx_put_ext_frame(). */
int ut20p_tx_put_ext_frame(ut20p_tx_ctx* ctx, struct st_frame* frame,
                           struct st_ext_frame* ext_frame);

/** Wraps st20p_tx_notify_ext_frame_free(). */
int ut20p_tx_notify_ext_frame_free(ut20p_tx_ctx* ctx, uint16_t idx);

/** Register ops.notify_frame_done, so frame_done()/if_frame_late() invoke it. */
void ut20p_tx_set_notify_frame_done(ut20p_tx_ctx* ctx,
                                    int (*cb)(void* priv, struct st_frame* frame),
                                    void* priv);

/**
 * Set framebuffer i to READY state (not yet converted), so that
 * tx_st20p_convert_get_frame finds it in the concurrent-converter tests.
 */
void ut20p_tx_set_frame_ready(ut20p_tx_ctx* ctx, int idx);

/** Wraps tx_st20p_convert_get_frame() — the external converter claim. */
struct st20_convert_frame_meta* ut20p_tx_convert_get_frame(ut20p_tx_ctx* ctx);

/** Wraps tx_st20p_convert_put_frame(). result 0 = success, <0 = fail. */
int ut20p_tx_convert_put_frame(ut20p_tx_ctx* ctx, struct st20_convert_frame_meta* frame,
                               int result);

/** Buffer index encoded in a convert-frame meta pointer. */
int ut20p_tx_convert_frame_idx(const struct st20_convert_frame_meta* meta);

/* Buffer index that a user-facing frame belongs to. */
int ut20p_tx_frame_idx(const struct st_frame* frame);

/* 1 if every framebuffer is back in the FREE state (no leak). */
int ut20p_tx_all_free(const ut20p_tx_ctx* ctx);

/* Raw stat value of framebuffer i (for diagnostics). */
int ut20p_tx_frame_stat(const ut20p_tx_ctx* ctx, int i);

uint64_t ut20p_tx_stat_frames_sent(const ut20p_tx_ctx* ctx);

/** Register ops.notify_frame_late (and ops.priv). */
void ut20p_tx_set_notify_frame_late(ut20p_tx_ctx* ctx,
                                    int (*cb)(void* priv, uint64_t epoch_skipped),
                                    void* priv);

/**
 * Run create_transport against a stub transport create, then fire the late
 * callback it registered the way the transport session does. Returns the
 * callback's return, or -ENOENT when no late callback was registered.
 */
int ut20p_tx_transport_report_late(ut20p_tx_ctx* ctx, uint64_t epoch_skipped);

/**
 * Set up the ctx as st20p_tx_create() does for ops: input_fmt, transport_fmt, width,
 * height, interlaced, transport_linesize and flags. Every framebuffer gets a contiguous
 * transport-format frame; a converting session also gets the internal converter and a
 * contiguous input_fmt frame. Then the NT scratch is set up.
 */
int ut20p_tx_ctx_set_wire_frames(ut20p_tx_ctx* ctx, const struct st20p_tx_ops* ops);

/** The instance's Sapphire Rapids tuning, on in a new ctx. Call before
 * ut20p_tx_ctx_set_wire_frames(). */
void ut20p_tx_ctx_set_spr_tuning(ut20p_tx_ctx* ctx, bool spr_tuning);

/** Make the next NT scratch allocation fail as an exhausted heap would. */
void ut20p_tx_fail_next_nt_scratch(void);

/** Bytes of the session's NT scratch, 0 when it has none. */
size_t ut20p_tx_nt_scratch_size(const ut20p_tx_ctx* ctx);

/** The session's NT scratch, ut20p_tx_nt_scratch_size() bytes. */
void* ut20p_tx_nt_scratch(ut20p_tx_ctx* ctx);

/** Hold the NT scratch as another app thread converting would, or let it go. */
void ut20p_tx_hold_nt_scratch(ut20p_tx_ctx* ctx, bool hold);

/** Whether the NT scratch is held. */
bool ut20p_tx_nt_scratch_held(const ut20p_tx_ctx* ctx);

/** The transport-format frame of framebuffer idx. */
struct st_frame* ut20p_tx_wire_frame(ut20p_tx_ctx* ctx, int idx);

/** The pipeline handle, for calling the public st*p API directly. */
st20p_tx_handle ut20p_tx_handle(ut20p_tx_ctx* ctx);

/**
 * st20p_tx_free() from the transport session's scheduler thread, as from a callback.
 * Returns its result; *destroying is whether it began tearing the ctx down.
 */
int ut20p_tx_free_in_callback(ut20p_tx_ctx* ctx, bool* destroying);

/** st20p_tx_free() of a session with frame_cnt frames put and a converter plugin that has
 *  not seen them yet. Returns how many of them the transport took. */
int ut20p_tx_free_with_plugin(int frame_cnt);

/** The same with 3 frames, for the app's callbacks on the plugin's thread that read the
 *  handle: how many ran during the free, and in how many the read failed. fails: the
 *  plugin fails each frame. */
int ut20p_tx_free_plugin_reads(bool fails, int* bad_reads);

#ifdef __cplusplus
}
#endif

#endif /* _ST20P_TX_PIPELINE_HARNESS_H_ */
