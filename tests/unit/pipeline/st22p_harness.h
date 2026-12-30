/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C header for ST22p (compressed video) RX pipeline-layer concurrency and
 * blocking-wait unit tests.
 *
 * Exposes the role-halves of the lock-free RX framebuffer ring so a
 * gtest can drive them from independent threads:
 *   - producer (transport):    inject_frame (FREE->DECODED via frame_ready)
 *   - consumer (app):          get_frame (DECODED->IN_USER) / put_frame (->FREE)
 *   - decoder plugin:          decode_get_frame (READY->IN_DECODING)
 * plus the blocking-wait setup the app and plugin sides each have.
 *
 * The ctx is hand-initialised in the derive (no-decoder) path so frame_ready
 * advances a frame straight to DECODED, the state get_frame consumes. This
 * isolates the claim/lifecycle state machine so the test can hammer it with
 * many threads and assert single-ownership + conservation + deadlock-freedom.
 */

#ifndef _ST22P_RX_PIPELINE_HARNESS_H_
#define _ST22P_RX_PIPELINE_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#include "mtl_api.h"
#include "pipeline/rx_free_hooks.h"
#include "st_pipeline_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut22p_ctx ut22p_ctx;

int ut22p_init(void);

ut22p_ctx* ut22p_ctx_create(int framebuff_cnt);
void ut22p_ctx_destroy(ut22p_ctx* ctx);

/**
 * Turn on ST22P_RX_FLAG_BLOCK_GET behaviour: init the block cond/mutex and set
 * the blocking get_frame timeout. Call before any blocking get_frame. Mirrors
 * the block setup st22p_rx_create() performs.
 */
void ut22p_ctx_enable_blocking(ut22p_ctx* ctx, uint64_t timeout_ns);

/** Wake a blocking get_frame sleeper (wraps st22p_rx_wake_block). */
void ut22p_wake_block(ut22p_ctx* ctx);

/** Hold block_wake_mutex from the test so a woken waiter cannot read the token
 *  until unlock; post_wake_locked runs the st22p_rx_wake_block() body (token +
 *  broadcast) while the caller holds it. */
void ut22p_lock_block_mutex(ut22p_ctx* ctx);
void ut22p_post_wake_locked(ut22p_ctx* ctx);
void ut22p_unlock_block_mutex(ut22p_ctx* ctx);

/** Set framebuffer idx directly to DECODED, with no notify. */
void ut22p_set_frame_decoded(ut22p_ctx* ctx, int idx);

/**
 * Turn on ST22_DECODER_RESP_FLAG_BLOCK_GET behaviour for the decoder-plugin
 * side: init the decode block cond/mutex and set its wait timeout. Call before
 * any ut22p_decode_get_frame().
 */
void ut22p_ctx_enable_decode_blocking(ut22p_ctx* ctx, uint64_t timeout_ns);

/** Switch to the decoder path with a no-op decoder device: frame_ready leaves
 *  the frame READY for ut22p_decode_get_frame(). */
void ut22p_ctx_set_decoder(ut22p_ctx* ctx);

/** Set ctx->ready the way st22p_rx_create() does once the session is built. */
void ut22p_set_ready(ut22p_ctx* ctx, bool ready);

/** Wake a blocking decode_get_frame sleeper, via the callback the decoder
 * device is registered with (wraps rx_st22p_decode_wake_block). */
void ut22p_decode_wake_block(ut22p_ctx* ctx);

/** The first two steps of st22p_rx_free(): begin_destroy, then wake_on_destroy.
 *  That wakes both block conds, so enable both blockings first. */
void ut22p_begin_destroy(ut22p_ctx* ctx);

/* decoder-plugin side: claim READY->IN_DECODING. Returns 0 when a frame was
 * handed back, -EBUSY when none was. */
int ut22p_decode_get_frame(ut22p_ctx* ctx);
/* the same with the frame, and what the decoder does when it is done with it */
struct st22_decode_frame_meta* ut22p_decode_get_meta(ut22p_ctx* ctx);
int ut22p_decode_put_meta(ut22p_ctx* ctx, struct st22_decode_frame_meta* frame);

int ut22p_framebuff_cnt(const ut22p_ctx* ctx);

/* producer (transport) side: drive one frame to DECODED. Returns 0 on success,
 * -EBUSY when no FREE framebuffer is available. */
int ut22p_inject_frame(ut22p_ctx* ctx, enum st_frame_status status, uint32_t timestamp);

/* consumer (app) side */
struct st_frame* ut22p_get_frame(ut22p_ctx* ctx);
int ut22p_put_frame(ut22p_ctx* ctx, struct st_frame* frame);

/* Buffer index that a user-facing frame belongs to. */
int ut22p_frame_idx(const struct st_frame* frame);

/* Raw stat value of framebuffer i (for diagnostics). */
int ut22p_frame_stat(const ut22p_ctx* ctx, int i);

/* Times the harness stub ran; 0 means put_frame stopped reaching the transport
 * put path. */
uint64_t ut22p_stub_call_count(void);

/** The pipeline handle, for calling the public st*p API directly. */
st22p_rx_handle ut22p_handle(ut22p_ctx* ctx);

/** Force ctx->lc_destroying, as a *_free() in progress sets it. */
void ut22p_force_destroying(ut22p_ctx* ctx);
/** Whether a *_free() began to destroy ctx. */
bool ut22p_destroying(const ut22p_ctx* ctx);
/** Park an incomplete frame, as the callback does before create set ready. */
void ut22p_park_frame(ut22p_ctx* ctx);
/** The app's ops.query_ext_frame; NULL turns the ext frames off. */
void ut22p_set_query_ext_frame(ut22p_ctx* ctx,
                               int (*query)(void* priv, struct st_ext_frame* ext_frame,
                                            struct st22_rx_frame_meta* meta));
/** Point the pipeline at transport instead of its stub. */
void ut22p_set_transport(ut22p_ctx* ctx, st22_rx_handle transport);

/**
 * Call st22p_rx_create() on a bare instance with one port, named in
 * ops->port.port[0] by this call. For create paths that fail before any
 * transport or decoder is needed.
 */
st22p_rx_handle ut22p_rx_create(struct st22p_rx_ops* ops);

/** A session with a fake decoder plugin that calls hooks, for st22p_rx_free(). Its
 *  transport is a stub: the test delivers the frames. */
st22p_rx_handle ut22p_plugin_session(const struct ut_rx_free_hooks* hooks);
/** Deliver a complete frame, as the tasklet of the transport does. */
int ut22p_session_frame_ready(st22p_rx_handle handle);

#ifdef __cplusplus
}
#endif

#endif /* _ST22P_RX_PIPELINE_HARNESS_H_ */
