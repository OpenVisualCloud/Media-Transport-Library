/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C header for ST20p (video) pipeline-layer unit tests.
 *
 * Pins the pipeline-internal frame-count contract:
 *   - stat_frames_received bumps in st20p_rx_get_frame() (app consumes), NOT
 *     when the underlying transport completes a frame.
 *   - stat_frames_dropped bumps in rx_st20p_frame_ready() when no free
 *     framebuffer is available (back-pressure; the transport-side frame
 *     is discarded by the pipeline).
 *   - stat_frames_corrupted bumps in st20p_rx_get_frame() iff the delivered
 *     frame's status is ST_FRAME_STATUS_CORRUPTED.
 *
 * Drives rx_st20p_frame_ready() directly with synthetic meta. For
 * ST20P_RX_FLAG_PKT_CONVERT a test stitches in a session harness instead: it
 * feeds that session the ops from ut20p_ctx_enable_pkt_convert() and routes
 * st20_rx_put_framebuff() back to it with ut20p_set_put_framebuff().
 */

#ifndef _ST20P_PIPELINE_HARNESS_H_
#define _ST20P_PIPELINE_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#include "mtl_api.h"
#include "st_pipeline_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut20p_ctx ut20p_ctx;

int ut20p_init(void);

/** Create a pipeline test context with the given framebuffer ring depth. */
ut20p_ctx* ut20p_ctx_create(int framebuff_cnt);
void ut20p_ctx_destroy(ut20p_ctx* ctx);

/* The packing of the st20 RX ops rx_st20p_create_transport() builds from a transport
 * packing; -1 if it fails. */
int ut20p_transport_packing(enum st20_packing packing);
/* The st20p_rx_create() check of a hdr split session with a YUV 422 10 bit transport. */
int ut20p_check_hdr_split(enum st_frame_fmt output_fmt, bool pkt_convert);
/* the same with MTL_HDR_SPLIT_ST2110 */
int ut20p_check_split_st2110(enum st_frame_fmt output_fmt, bool gpu);
/* st20p_rx_create() of a hdr split session, true if it gave a handle. */
bool ut20p_create_hdr_split(enum st_frame_fmt output_fmt);
/* The frames are in GPU memory, st20_rx_sync_framebuff() returns sync_ret; its calls. */
void ut20p_set_gpu_frames(ut20p_ctx* ctx, int sync_ret);
int ut20p_frame_syncs(void);
/* st20p_rx_free() of a session whose st20_rx_free() returns transport_ret. */
int ut20p_free_with_transport_ret(int transport_ret);

/**
 * Turn on ST20P_RX_FLAG_BLOCK_GET behaviour: init the block cond/mutex as
 * st20p_rx_create() does and set the blocking get_frame timeout.
 */
void ut20p_ctx_enable_blocking(ut20p_ctx* ctx, uint64_t timeout_ns);

/** Wraps st20p_rx_wake_block(). */
void ut20p_wake_block(ut20p_ctx* ctx);

/** Wraps rx_st20p_notify_frame_available(): signals a blocked get, readies no frame. */
void ut20p_notify_frame_available(ut20p_ctx* ctx);

/** The first two steps of st20p_rx_free(): begin_destroy, then wake_on_destroy. */
void ut20p_begin_destroy(ut20p_ctx* ctx);

/**
 * Switch to the internal-converter path (derive = false, no-op converter):
 * frame_ready leaves the frame READY and get_frame claims READY->IN_USER.
 */
void ut20p_ctx_set_internal_converter(ut20p_ctx* ctx);

/**
 * Make the ctx a converting session as st20p_rx_create() does: the internal converter
 * from the 4:2:2 10-bit transport to output_fmt, zeroed width x height frames on both
 * sides, ops.flags = flags, then the NT scratch. Returns the scratch setup result.
 */
int ut20p_ctx_set_converting_frames(ut20p_ctx* ctx, enum st_frame_fmt output_fmt,
                                    uint32_t width, uint32_t height, uint32_t flags);

/** The instance's Sapphire Rapids tuning, on in a new ctx. Call before
 * ut20p_ctx_set_converting_frames() or ut20p_ctx_enable_pkt_convert(). */
void ut20p_ctx_set_spr_tuning(ut20p_ctx* ctx, bool spr_tuning);

/** Bytes of the session's NT scratch, 0 when it has none. */
size_t ut20p_nt_scratch_size(const ut20p_ctx* ctx);

/** The session's NT scratch, ut20p_nt_scratch_size() bytes. */
void* ut20p_nt_scratch(ut20p_ctx* ctx);

/** The transport-format frame of framebuffer idx. */
struct st_frame* ut20p_wire_frame(ut20p_ctx* ctx, int idx);

/** Call hook(arg) inside the internal converter's convert_func, i.e. after
 *  get_frame claimed the frame and before it returns. NULL clears. */
void ut20p_set_convert_hook(void (*hook)(void* arg), void* arg);

/** Hold block_wake_mutex from the test so a woken waiter cannot read the token
 *  until unlock; post_wake_locked runs the st20p_rx_wake_block() body (token +
 *  broadcast) while the caller holds it. */
void ut20p_lock_block_mutex(ut20p_ctx* ctx);
void ut20p_post_wake_locked(ut20p_ctx* ctx);
void ut20p_unlock_block_mutex(ut20p_ctx* ctx);

/** Inject one synthetic frame into the pipeline as if the transport just
 *  completed it.  status is ST_FRAME_STATUS_COMPLETE or _CORRUPTED.
 *  Returns 0 on accept, -EBUSY when no free framebuf (drives the
 *  stat_frames_dropped path). */
int ut20p_inject_frame(ut20p_ctx* ctx, enum st_frame_status status, uint32_t timestamp);

/**
 * Configure ST20P_RX_FLAG_PKT_CONVERT | flags from a width x height 422 10bit
 * transport to output_fmt and run the production rx_st20p_create_transport()
 * with st20_rx_create() stubbed. On success *ops_rx holds the ops it passed to
 * st20_rx_create() and each framebuffer has a zeroed dst buffer.
 */
int ut20p_ctx_enable_pkt_convert(ut20p_ctx* ctx, enum st_frame_fmt output_fmt,
                                 uint32_t width, uint32_t height, enum st_fps fps,
                                 uint32_t flags, struct st20_rx_ops* ops_rx);

/** Route st20_rx_put_framebuff() to put(arg, frame); NULL makes it a no-op again. */
void ut20p_set_put_framebuff(int (*put)(void* arg, void* frame), void* arg);

/** pg_cnt pgroups of payload through the per-packet converter, at row and pixel offset
 * of the frame at timestamp: 0 or its error. */
int ut20p_pkt_convert(ut20p_ctx* ctx, void* payload, uint16_t row, uint16_t offset,
                      uint16_t pg_cnt, uint32_t timestamp);
/** The frame converting the frame at timestamp, NULL if none. */
struct st_frame* ut20p_pkt_convert_dst(ut20p_ctx* ctx, uint32_t timestamp);
/** The per-packet convert stage, NULL if per-packet convert stores straight. */
void* ut20p_pkt_stage(ut20p_ctx* ctx);
/** Whether the build gives per-packet convert a stage: SSE2 and enable_rx_video_nt_store.
 */
bool ut20p_pkt_stage_built(void);

/** Clear ctx->ready, or set it as st20p_rx_create() does once the transport exists. */
void ut20p_set_ready(ut20p_ctx* ctx, bool ready);

/** Set ctx->ready as if create's flush of parked frames had already run, so a frame
 *  parked before is left to the next frame_ready. */
void ut20p_set_ready_past_flush(ut20p_ctx* ctx);

/** Wraps st20p_rx_get_frame(). */
struct st_frame* ut20p_get_frame(ut20p_ctx* ctx);

/** Wraps st20p_rx_put_frame(). */
int ut20p_put_frame(ut20p_ctx* ctx, struct st_frame* frame);

/**
 * Set framebuffer i directly to READY state, bypassing the normal
 * inject path.  Used by the concurrent-converter tests which need
 * frames in READY (not CONVERTED) so that rx_st20p_convert_get_frame
 * finds them and tries to claim them.
 */
void ut20p_set_frame_ready(ut20p_ctx* ctx, int idx);

/** Set framebuffer idx directly to CONVERTED, with no notify. */
void ut20p_set_frame_converted(ut20p_ctx* ctx, int idx);

/** Wraps rx_st20p_convert_get_frame() — the external converter claim. */
struct st20_convert_frame_meta* ut20p_convert_get_frame(ut20p_ctx* ctx);

/** Wraps rx_st20p_convert_put_frame(). result 0 = success, <0 = fail. */
int ut20p_convert_put_frame(ut20p_ctx* ctx, struct st20_convert_frame_meta* frame,
                            int result);

/** Buffer index encoded in a convert-frame meta pointer. */
int ut20p_convert_frame_idx(const struct st20_convert_frame_meta* meta);

/* ── concurrency-test helpers ─────────────────────────────────────────── */

/** Buffer index that a user-facing frame belongs to. */
int ut20p_frame_idx(const struct st_frame* frame);

/** Total framebuffer count. */
int ut20p_framebuff_cnt(const ut20p_ctx* ctx);

/** Raw stat value of framebuffer i (for diagnostics). */
int ut20p_frame_stat(const ut20p_ctx* ctx, int i);

/* ── stat accessors ───────────────────────────────────────────────── */

uint64_t ut20p_stat_frames_received(const ut20p_ctx* ctx);
uint64_t ut20p_stat_frames_dropped(const ut20p_ctx* ctx);
uint64_t ut20p_stat_frames_corrupted(const ut20p_ctx* ctx);
uint32_t ut20p_stat_busy(const ut20p_ctx* ctx);

/* ── public-API wrappers ─────────────────────────────────────────── */

/** Wraps st20p_rx_get_session_stats() — exercises the atomic overlay. */
int ut20p_get_session_stats(ut20p_ctx* ctx, struct st20_rx_user_stats* stats);

/** Wraps st20p_rx_reset_session_stats(). */
int ut20p_reset_session_stats(ut20p_ctx* ctx);

/** The pipeline handle, for calling the public st*p API directly. */
st20p_rx_handle ut20p_handle(ut20p_ctx* ctx);

/** Force ctx->lc_destroying, as a *_free() in progress sets it. */
void ut20p_force_destroying(ut20p_ctx* ctx);
/** Whether a *_free() began to destroy ctx. */
bool ut20p_destroying(const ut20p_ctx* ctx);

/** Point the pipeline at transport instead of its stub. */
void ut20p_set_transport(ut20p_ctx* ctx, st20_rx_handle transport);
/** The result of the stubbed st20_rx_get/reset_session_stats(), 0 by default. */
void ut20p_set_transport_stats_ret(int ret);

#ifdef __cplusplus
}
#endif

#endif /* _ST20P_PIPELINE_HARNESS_H_ */
