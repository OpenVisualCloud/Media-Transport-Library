/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * C harness API for the ST 2110-20 (video) RX session unit tests.
 *
 * The harness wraps a single `st_rx_video_session_impl` configured for a
 * tiny synthetic geometry (16x2 YUV422-10bit, 2 packets per frame). All
 * MTL internal types are kept opaque so the C++ test layer never includes
 * libmtl headers.
 *
 * Two feeder families are exposed:
 *
 *   ut20_feed_*   — call the per-packet handler directly.
 *                   Use to assert on filter/state behaviour.
 *   ut20_burst_*  — call rv_burst(), the burst entry of the session visit.
 *                   Use whenever the test asserts on per-port `err_packets`
 *                   or `packets` accounting.
 */

#ifndef _ST20_SESSION_HARNESS_H_
#define _ST20_SESSION_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#include "st20_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut20_test_ctx ut20_test_ctx;

/* Initialise the shared DPDK EAL and mempool. Idempotent — safe to call
 * once per gtest fixture SetUp(). Returns 0 on success, < 0 on failure. */
int ut20_init(void);

/* Create a context with `num_port` enabled (1 = single-port, 2 = redundant).
 * Caller owns the returned pointer and must free it with ut20_ctx_destroy().
 * Returns NULL on allocation failure. */
ut20_test_ctx* ut20_ctx_create(int num_port);

/* Same as ut20_ctx_create() but lets the test pick how many packets make
 * up one full frame. The harness keeps width=16 fixed and varies height to
 * yield `pkts_per_frame` packets/frame (one packet covers exactly one row).
 * Valid range: 1..32. Returns NULL on out-of-range or allocation failure.
 *
 * Default `ut20_ctx_create(num_port)` == `ut20_ctx_create_geom(num_port, 2)`.
 * Use a larger value when the test needs to exercise gap detection,
 * intra-frame reorder, or any code path conditioned on more than 2 packets
 * per frame (e.g. `pkt_idx > slot->last_pkt_idx + 1`). */
ut20_test_ctx* ut20_ctx_create_geom(int num_port, int pkts_per_frame);

void ut20_ctx_destroy(ut20_test_ctx* ctx);

/* Build and feed one RFC 4175 video packet directly to the per-packet
 * handler. `seq` is the RTP sequence number, `ts` the RTP timestamp,
 * `line_num/line_offset/line_length` describe the row covered.
 * Returns the production handler's return code (0 = accepted, < 0 = error
 * reason; see `rv_handle_st20_pkt`). */
int ut20_feed_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                  uint16_t line_offset, uint16_t line_length, enum mtl_session_port port);

int ut20_feed_continuation_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                               uint16_t line_num, uint16_t line_offset,
                               uint16_t line1_length, uint16_t line2_length,
                               enum mtl_session_port port);

/* Convenience: feed packet `pkt_idx` (0 .. UT20_PKTS_PER_FRAME-1) of a
 * frame at timestamp `ts`. Auto-derives line_num/offset/length and uses
 * `pkt_idx` as the RTP sequence number (no per-port sequence tracking). */
int ut20_feed_frame_pkt(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                        enum mtl_session_port port);
/* ut20_feed_frame_pkt() with every payload byte set to `fill`. */
int ut20_feed_frame_pkt_fill(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                             enum mtl_session_port port, uint8_t fill);

/* Same as ut20_feed_frame_pkt() but stamps the mbuf's HW RX-timestamp
 * dynfield with `hw_raw_ns` before feeding it. Requires a prior
 * ut20_ctx_enable_hw_timestamp(). */
int ut20_feed_frame_pkt_hw_ts(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                              enum mtl_session_port port, uint64_t hw_raw_ns);
/* Same, but leaves the RX timestamp validity flag clear, as for a stale dynfield. */
int ut20_feed_frame_pkt_stale_hw_ts(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                                    enum mtl_session_port port, uint64_t hw_raw_ns);

/* Same as ut20_feed_frame_pkt() but with an explicit RTP sequence number,
 * for tests that need to drive seq independently of pkt_idx (e.g. wrap or
 * threshold tests). */
int ut20_feed_frame_pkt_seq(ut20_test_ctx* ctx, int pkt_idx, uint32_t seq, uint32_t ts,
                            enum mtl_session_port port);

/* Feed every packet of one full frame on `port`, in pkt_idx order. */
void ut20_feed_full_frame(ut20_test_ctx* ctx, uint32_t ts, enum mtl_session_port port);

/* Switch the session into RTP-passthrough mode (ST20_TYPE_RTP_LEVEL): allocate
 * the rtps_ring, install a no-op notify_rtp_ready, and route packets through
 * rv_handle_rtp_pkt. Call once after ut20_ctx_create*() and before feeding. */
void ut20_ctx_enable_rtp(ut20_test_ctx* ctx);

/* Feed packet `pkt_idx` of an RTP-mode frame at timestamp `ts` with explicit
 * sequence `seq`, driving rv_handle_rtp_pkt directly. Requires a prior
 * ut20_ctx_enable_rtp(). */
int ut20_feed_rtp_pkt(ut20_test_ctx* ctx, int pkt_idx, uint32_t seq, uint32_t ts,
                      enum mtl_session_port port);

/* Attach the harness's 1024-byte user-meta buffer to every frame, i.e. what an
 * app that uses the MTL user-meta extension provides. Without this the frames
 * carry no buffer at all and every user-meta packet is refused for lack of room,
 * which would make a length test pass for the wrong reason. */
void ut20_ctx_enable_user_meta(ut20_test_ctx* ctx);

/* Feed one MTL user-meta packet (ST20_LEN_USER_META set in row_length).
 * `meta_len` is the length declared on the wire and `data_len` is what the
 * mbuf actually carries, so a test can declare more meta than the packet holds
 * — or a datagram shorter than the header, as the kernel socket path can
 * deliver. Requires a prior ut20_ctx_enable_user_meta(). */
int ut20_feed_user_meta_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                            uint16_t meta_len, uint16_t data_len,
                            enum mtl_session_port port);

/* Feed one packet with an overridden RTP payload type (`pt`) — for negative
 * tests that assert PT validation. All other fields as ut20_feed_pkt(). */
int ut20_feed_pkt_pt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                     uint16_t line_offset, uint16_t line_length,
                     enum mtl_session_port port, uint8_t pt);

/* Feed one packet with an overridden RTP SSRC — for SSRC-validation tests. */
int ut20_feed_pkt_ssrc(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                       uint16_t line_offset, uint16_t line_length,
                       enum mtl_session_port port, uint32_t ssrc);

/* Configure the session's expected RTP payload type / SSRC. Call after
 * ut20_ctx_create() and before feeding any packet. */
void ut20_ctx_set_pt(ut20_test_ctx* ctx, uint8_t pt);
void ut20_ctx_set_ssrc(ut20_test_ctx* ctx, uint32_t ssrc);
void ut20_ctx_set_linesize(ut20_test_ctx* ctx, uint32_t linesize);

/* Force a session port's physical link up/down. A link-down port is a dead
 * wire: it never receives data and is not charged per-port loss at frame
 * finalisation (see rv_slot_charge_loss). */
void ut20_set_port_down(ut20_test_ctx* ctx, enum mtl_session_port port, bool down);

/* Enable the HW RX-timestamp offload path on `port`: registers the DPDK
 * dynfield, installs an identity-mapped PTP correction, and sets
 * MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP so mt_mbuf_time_stamp() reads the
 * mbuf dynfield instead of falling back to the software PTP clock. */
/* Enable the ST 2110-21 timing parser on the session, as the public
 * ST20_RX_FLAG_TIMING_PARSER_META would, and optionally make the session
 * interlaced. Returns rv_tp_init()'s status; read the per-frame verdict with the
 * two ut20_last_tp_* accessors below. */
int ut20_ctx_enable_timing_parser(ut20_test_ctx* ctx, bool interlaced);
/* Start an asynchronous pcapng dump of max_pkts packets on port P, as
 * st20_rx_pcapng_dump() does; *name gets the file it created. Returns rv_start_pcap()'s
 * status. ut20_stop_pcap() closes it. */
int ut20_start_pcap(ut20_test_ctx* ctx, uint32_t max_pkts, char* name, size_t name_len);
void ut20_stop_pcap(ut20_test_ctx* ctx);
/* Run the session at fps, with frame time and ticks per frame as production derives
 * them; call before ut20_ctx_enable_timing_parser(). */
int ut20_ctx_set_fps(ut20_test_ctx* ctx, enum st_fps fps);

void ut20_ctx_enable_hw_timestamp(ut20_test_ctx* ctx, enum mtl_session_port port);

/* Enable the 10 s timing-parser stat, as ST20_RX_FLAG_TIMING_PARSER_STAT would. */
void ut20_ctx_enable_timing_parser_stat(ut20_test_ctx* ctx);
/* Fold one frame's timing-parser result into the 10 s stat rv_tp_stat() logs.
 * Requires a prior ut20_ctx_enable_timing_parser_stat(). */
void ut20_tp_stat_add_frame(ut20_test_ctx* ctx, enum mtl_session_port port,
                            int32_t vrx_min, int32_t vrx_max, int32_t ipt_min,
                            int32_t ipt_max);
int32_t ut20_tp_stat_vrx_max(const ut20_test_ctx* ctx, enum mtl_session_port port);
int32_t ut20_tp_stat_ipt_max(const ut20_test_ctx* ctx, enum mtl_session_port port);

/* Park a software PTP correction in the port's no_timesync_delta accumulator --
 * what a real no-timesync port (any VF) holds once PTP has synced. It must never
 * reach a HW RX timestamp. */
void ut20_ctx_set_ptp_no_timesync_delta(ut20_test_ctx* ctx, int64_t delta);

/* timestamp_first_pkt captured off the most recent delivered frame's meta. */
uint64_t ut20_last_timestamp_first_pkt(const ut20_test_ctx* ctx);
/* Timing-parser verdict for the last delivered frame, as the app reads it from
 * st20_rx_frame_meta.tp[]. ST_RX_TP_COMPLIANT_MAX until a frame carries one. */
enum st_rx_tp_compliant ut20_last_tp_compliant(const ut20_test_ctx* ctx);
const char* ut20_last_tp_failed_cause(const ut20_test_ctx* ctx);
uint32_t ut20_last_tp_pkts_cnt(const ut20_test_ctx* ctx);
int32_t ut20_last_tp_rtp_offset(const ut20_test_ctx* ctx);
int32_t ut20_last_tp_rtp_ts_delta(const ut20_test_ctx* ctx);

/* Make every following packet look like part of an RX burst, as the RX tasklet
 * would: successive burst count on the session, continuous-burst state on port P. */
void ut20_ctx_set_rx_burst(ut20_test_ctx* ctx, uint16_t succ_burst_cnt, bool continuous);

/* Burst feeders — drive rv_burst() instead of the per-packet handler. Use
 * these (not the direct feeders above) whenever the test asserts on per-port
 * `err_packets` or per-port `packets`, since those counters live in the burst
 * and not the per-packet handler.
 * `pt`/`ssrc` are sent on the wire (use the session-configured values
 * to test the happy path; pass mismatched values to test error paths). */
int ut20_burst_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts, uint16_t line_num,
                   uint16_t line_offset, uint16_t line_length, enum mtl_session_port port,
                   uint8_t pt, uint32_t ssrc);
int ut20_burst_frame_pkt(ut20_test_ctx* ctx, int pkt_idx, uint32_t ts,
                         enum mtl_session_port port);
/* Feed `nb` frame packets as one burst, so the wrapper's dispatch loop runs
 * with more than one packet in the array. The array is sized to exactly `nb`. */
int ut20_burst_frame_pkts(ut20_test_ctx* ctx, const int* pkt_idx, int nb, uint32_t ts,
                          enum mtl_session_port port);
/* rv_frame_memcpy() of the ctx session; `pkt_lcore` makes it a session whose
 * frames a pkt lcore and the tasklet both write. */
void* ut20_frame_memcpy(ut20_test_ctx* ctx, bool pkt_lcore, void* dst, const void* src,
                        size_t n);

/* Per-port counter accessors (live inside `port_user_stats.common.port[]`). */
uint64_t ut20_stat_port_err_packets(const ut20_test_ctx* ctx, enum mtl_session_port port);
uint64_t ut20_stat_port_packets(const ut20_test_ctx* ctx, enum mtl_session_port port);
uint64_t ut20_stat_port_reordered(const ut20_test_ctx* ctx, enum mtl_session_port port);
uint64_t ut20_stat_port_lost(const ut20_test_ctx* ctx, enum mtl_session_port port);

/* Per-port frame accounting (frame-mode ST20 only).
 *
 *   port[i].frames        — incremented per-port iff that port delivered every
 *                           packet of the completed frame on its own (i.e.
 *                           `pkts_recv_per_port[i] >= pkts_received`). With
 *                           cross-port reconstruction NEITHER port is
 *                           credited; the session-wide `stat_frames_received`
 *                           still bumps. See `rv_st20_frame_deliver` in
 *                           `lib/src/st2110/st_rx_video_handle.c`.
 *   frames_partial[i]     — incremented per-port iff the completed frame
 *                           needed packets from the OTHER port to fill in.
 *                           Together with `port[i].frames` it sums to
 *                           `stat_frames_received` per redundant session.
 */
uint64_t ut20_stat_port_frames(const ut20_test_ctx* ctx, enum mtl_session_port port);
uint64_t ut20_stat_frames_partial(const ut20_test_ctx* ctx, enum mtl_session_port port);

/* Session-wide counters. */
uint64_t ut20_stat_received(const ut20_test_ctx* ctx);
uint64_t ut20_stat_redundant(const ut20_test_ctx* ctx);
uint64_t ut20_stat_lost_pkts(const ut20_test_ctx* ctx);
uint64_t ut20_stat_no_slot(const ut20_test_ctx* ctx);
uint64_t ut20_stat_slot_get_frame_fail(const ut20_test_ctx* ctx);

/* Suppress the harness refcnt-dec in notify_frame_ready to simulate an
 * application that stops calling st20_rx_put_framebuff. The
 * hold→release transition drains the withheld refcnts. */
void ut20_set_hold_frames(ut20_test_ctx* ctx, bool hold);
/* Take every frame buffer, as an app that gives none back, or give them all back. */
void ut20_ctx_take_all_frames(ut20_test_ctx* ctx, bool take);

/* Bump stat_pkts_no_slot by `n` without touching stat_pkts_pool_empty —
 * simulates a non-back-pressure no_slot bump path (e.g. past-tmstamp
 * drop, DMA-busy drop) so tests can prove the warn line's pkts number
 * is driven by stat_pkts_pool_empty alone, not the wider no_slot total. */
void ut20_bump_pkts_no_slot_past_ts(ut20_test_ctx* ctx, uint64_t n);

/* Live value of the segregated pool-empty packet counter that drives the
 * back-pressure warn line's pkts number. */
uint64_t ut20_stat_pkts_pool_empty(const ut20_test_ctx* ctx);
uint64_t ut20_stat_idx_oo_bitmap(const ut20_test_ctx* ctx);
uint64_t ut20_stat_frames_incomplete(const ut20_test_ctx* ctx);
uint64_t ut20_stat_pkts_unrecovered(const ut20_test_ctx* ctx);

/* Invoke the production rv_stat() against the harness session without
 * standing up an mt_stat thread. Tests assert on its real log output. */
void ut20_invoke_rv_stat(ut20_test_ctx* ctx);
/* frames that showed another format, since the last ut20_invoke_rv_stat() */
uint32_t ut20_stat_frames_other_format(const ut20_test_ctx* ctx);
/* st20_rx_reset_session_stats() and rv_update_src() on the harness session */
int ut20_reset_session_stats(ut20_test_ctx* ctx);
int ut20_update_src(ut20_test_ctx* ctx);

/* Route payload copies through a fake DMA engine: a copy completes only after it
 * is submitted, and never while the engine is stalled. */
void ut20_ctx_enable_dma(ut20_test_ctx* ctx);
void ut20_dma_set_stalled(ut20_test_ctx* ctx, bool stalled);
/* End the current burst as the RX tasklet does (submit queued copies), then run one
 * rv_session_visit() pass: it reaps completions, and receives what ut20_rxq_push() left
 * on the fake rx queues. Returns true when the visit had work (MTL_TASKLET_HAS_PENDING).
 */
bool ut20_session_visit(ut20_test_ctx* ctx);
/* copies the session handed to the DMA engine */
uint64_t ut20_dma_copies(const ut20_test_ctx* ctx);
/* completion polls the session made on the DMA engine */
uint64_t ut20_dma_polls(const ut20_test_ctx* ctx);
/* new-frame packets dropped because the previous frame's DMA did not finish */
int ut20_dma_busy_drops(const ut20_test_ctx* ctx);
/* new frames whose bounded flush of the previous frame's DMA timed out */
uint64_t ut20_dma_flush_timeouts(const ut20_test_ctx* ctx);

/* Number of frames the production handler has marked completed/delivered
 * since session reset. Returns the live value of `stat_frames_received`. */
int ut20_frames_received(const ut20_test_ctx* ctx);

/* Per-reason drop counters (each rejection bumps exactly one of these). */
uint64_t ut20_stat_wrong_pt(const ut20_test_ctx* ctx);
uint64_t ut20_stat_wrong_ssrc(const ut20_test_ctx* ctx);
uint64_t ut20_stat_wrong_interlace(const ut20_test_ctx* ctx);
uint64_t ut20_stat_offset_dropped(const ut20_test_ctx* ctx);
uint64_t ut20_stat_wrong_len(const ut20_test_ctx* ctx);
uint64_t ut20_stat_user_meta(const ut20_test_ctx* ctx);
uint64_t ut20_stat_user_meta_err(const ut20_test_ctx* ctx);
/* Bumped when a pkt cannot be placed in the frame: no seq base yet, or an
 * ST 2110-22 box parse failure. */
uint64_t ut20_stat_idx_dropped(const ut20_test_ctx* ctx);
/* Bumped once per frame whose first pkt carried accepted ST 2110-22 boxes. */
uint64_t ut20_stat_st22_boxes(const ut20_test_ctx* ctx);

/* ── user frame callbacks ─────────────────────────────────────────────── */

/* Hand every payload to a harness uframe_pg_callback, as a user frame session
 * does, that refuses (-EBUSY) the payload of row `refuse_row`. */
void ut20_ctx_enable_uframe(ut20_test_ctx* ctx, int refuse_row);

/* Ask for incomplete frames and take them. */
void ut20_ctx_receive_incomplete_frames(ut20_test_ctx* ctx);
/* Ask for incomplete frames, then in notify_frame_ready put each one back and
 * return -1, as an app that drops them does. */
void ut20_ctx_refuse_incomplete_frames(ut20_test_ctx* ctx);

/* Take the flags, priv, notify_frame_ready, uframe_pg_callback and uframe_size
 * a pipeline passed to st20_rx_create(), so the packets fed here reach it. */
void ut20_ctx_set_rx_ops(ut20_test_ctx* ctx, const struct st20_rx_ops* ops);

/* Return a frame the pipeline held, as st20_rx_put_framebuff() does. */
int ut20_put_framebuff(ut20_test_ctx* ctx, void* frame);

/* Frames neither assembling nor held: a frame put twice or never stops counting. */
int ut20_free_frames(const ut20_test_ctx* ctx);

/* ── external frames ──────────────────────────────────────────────────── */

/* Switch to dynamic ext frames: query_ext_frame hands out a harness buffer of the
 * session's frame size, or a NULL address when !has_addr, with `iova`. */
void ut20_ctx_enable_query_ext_frame(ut20_test_ctx* ctx, bool has_addr, uint64_t iova);

/* Give the session a DMA device with nothing in flight. The harness pkts are below
 * the DMA copy threshold, so it is never asked to copy. */
void ut20_ctx_attach_idle_dma(ut20_test_ctx* ctx);

/* Run the production frame allocation over dedicated ext frames of `buf_len`
 * bytes each, release them again, and return rv_frames_alloc()'s status. */
int ut20_alloc_ext_frames(ut20_test_ctx* ctx, size_t buf_len);

uint64_t ut20_stat_slot_query_ext_fail(const ut20_test_ctx* ctx);

/* Run the production rv_init_sw() with ST20_RX_FLAG_DMA_OFFLOAD over dedicated
 * ext frames, marked as GPU VRAM frames when `gpu_frames`, then rv_uinit_sw().
 * Ext frames keep the GPU allocator out, so only the flag is under test.
 * Returns how many DMA devices it requested, or rv_init_sw()'s error. The
 * context cannot be fed packets afterwards. */
int ut20_init_sw_dma_requests(ut20_test_ctx* ctx, bool gpu_frames);

/* ── ST 2110-22 (codestream) mode ─────────────────────────────────────── */

/* Switch the session into ST 2110-22 frame mode: install the st22 rx info and
 * route packets through rv_handle_st22_pkt. Call once after ut20_ctx_create*()
 * and before feeding. The synthetic geometry is reused as-is, so
 * st20_frame_size (40 * pkts_per_frame) is the codestream frame budget. */
void ut20_ctx_enable_st22(ut20_test_ctx* ctx);

/* Run the production rv_attach() of a single port 1080p ST 2110-22 frame session
 * with boxes disabled, as st22_rx_create() would, over fake rx queues. The session
 * then owns its frames and bitmaps; ut20_ctx_destroy() detaches it. With
 * -Denable_asan=true the frames are freed by libmtl's tracking mt_rte_free(),
 * which logs a spurious "already freed" for each, as they were not allocated
 * through it. */
int ut20_ctx_attach_st22(ut20_test_ctx* ctx, bool interlaced, size_t framebuff_max_size);

struct ut20_fault_case {
  enum st20_type type;
  bool st22;
  int num_port;
  bool dma; /* ST20_RX_FLAG_DMA_OFFLOAD, granted a fake DMA device */
};
struct ut_res_count;
/* rv_attach() of a new 1080p session of c, with its fail_at-th fallible call failing (0:
 * none), then rv_detach() if it attached. Returns rv_attach()'s; count has what the
 * seams saw */
int ut20_attach_fault(ut20_test_ctx* ctx, const struct ut20_fault_case* c, int fail_at,
                      struct ut_res_count* count);

/* Frames handed to the st22 notify_frame_ready callback. */
uint64_t ut20_st22_frames_ready(const ut20_test_ctx* ctx);
/* frame_total_size reported with the last delivered st22 frame. */
size_t ut20_st22_last_frame_size(const ut20_test_ctx* ctx);

/* Feed one RFC 9134 codestream packet directly to rv_handle_st22_pkt, marked
 * as a first field pkt on an interlaced session.
 * `pkt_counter` is the combined P&Sep counter (0 selects the first-packet path
 * that parses the boxes), `payload`/`payload_length` the bytes after the rtp
 * hdr. Returns the production handler's return code. */
int ut20_feed_st22_pkt(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                       uint32_t pkt_counter, bool marker, const void* payload,
                       uint16_t payload_length, enum mtl_session_port port);

/* Feed a first packet whose mbuf->data_len claims `data_len` bytes regardless of
 * the `payload_length` bytes actually written. Below ut20_st22_hdr_len() this
 * forges a runt datagram; above the payload end it leaves planted bytes past the
 * declared datagram, where a parser that overreads sees them. */
int ut20_feed_st22_pkt_data_len(ut20_test_ctx* ctx, uint32_t seq, uint32_t ts,
                                const void* payload, uint16_t payload_length,
                                uint16_t data_len, enum mtl_session_port port);

/* Bytes of RFC 9134 headers that precede the codestream payload in a packet. */
uint16_t ut20_st22_hdr_len(void);

/* Write a jpvs box followed by a colr box into `buf` (needs 60 bytes) with the
 * given on-the-wire lbox values, and return the bytes written. Pass the real
 * struct sizes (42 / 18) for a well-formed pair. */
uint16_t ut20_st22_build_boxes(void* buf, uint32_t jpvs_lbox, uint32_t colr_lbox);

/* Fixed geometry constant: number of packets that make up one full frame
 * in the harness's synthetic 16x2 YUV422-10bit configuration. Tests use it
 * to derive expected counts without hard-coding the value. */
int ut20_total_frame_pkts(void);

/* Live geometry: number of packets per frame for THIS context. Returns
 * the value passed to ut20_ctx_create_geom() (or 2 for ut20_ctx_create()). */
int ut20_pkts_per_frame(const ut20_test_ctx* ctx);

/* Framebuffer size in bytes for THIS context. */
size_t ut20_frame_size(const ut20_test_ctx* ctx);

/* true while every byte the harness keeps past the declared slot bitmaps is
 * still zero, i.e. no packet index wrote outside its bitmap. */
bool ut20_bitmap_guard_intact(const ut20_test_ctx* ctx);

/* Drive the production detach-time flush of any slot still holding a deferred
 * per-port deficit (test-only). Exercises `rv_slots_charge_pending`, the path the
 * production `rv_detach` runs before its final stat dump. */
void ut20_session_detach(ut20_test_ctx* ctx);

/* rv_ops_check() / rv_st22_ops_check() on valid two-port RTP-level ops with the IPs of
 * `src`. */
int ut20_ops_check_source(const struct st_rx_source_info* src);
int ut20_st22_ops_check_source(const struct st_rx_source_info* src);

/* ── own-callback rules ───────────────────────────────────────────────── */

/* Sessions 0 and 1 of scheduler 0, each on a fake RX queue that
 * rvs_tasklet_handler() polls. Handles of session 0: ut20_cb_handle() and,
 * on the same session, ut20_cb_handle22(); ut20_cb_st20rc_handle() is a combined
 * session with ut20_cb_handle() as its primary transport. */
typedef struct ut20_cb_ctx ut20_cb_ctx;

enum ut20_cb_api {
  UT20_CB_STATS_GET,
  UT20_CB_STATS_RESET,
  UT20_CB_UPDATE_SRC,
  UT20_CB_FREE,
  UT20_CB_ST22_UPDATE_SRC,
  UT20_CB_ST22_FREE,
};

ut20_cb_ctx* ut20_cb_create(void);
/* Leaks the ctx if ut20_cb_wedged(): a thread stuck in a call still uses it. */
void ut20_cb_destroy(ut20_cb_ctx* ctx);
bool ut20_cb_wedged(const ut20_cb_ctx* ctx);
st20_rx_handle ut20_cb_handle(ut20_cb_ctx* ctx);
st22_rx_handle ut20_cb_handle22(ut20_cb_ctx* ctx);
/* The st20 handle as a free that has begun leaves it. */
void ut20_cb_force_destroying(ut20_cb_ctx* ctx);
struct st20rc_rx_ctx* ut20_cb_st20rc_handle(ut20_cb_ctx* ctx);
/* Whether the combined session is still ready and holds its transport. */
bool ut20_cb_st20rc_kept(const ut20_cb_ctx* ctx);

/* The call on session 0 from this thread. */
int ut20_cb_call(ut20_cb_ctx* ctx, enum ut20_cb_api call);
/* Whether session 0 shows the call's effect: stats copied or cleared, the new source
 * set, the session freed. */
bool ut20_cb_took_effect(ut20_cb_ctx* ctx, enum ut20_cb_api call);
/* One tasklet pass on this thread; ut20_cb_polls() counts the polls of session idx. */
int ut20_cb_run_pass(ut20_cb_ctx* ctx);
int ut20_cb_polls(const ut20_cb_ctx* ctx, int idx);

/* fn(arg) in the poll of session idx on scheduler 0's own thread, where the session's
 * callbacks run: its result, or -ETIMEDOUT if the pass did not end within 1 s. */
int ut20_cb_run_in_poll(ut20_cb_ctx* ctx, int idx, int (*fn)(void* arg), void* arg);
/* The call on session 0 that way. */
int ut20_cb_call_in_poll(ut20_cb_ctx* ctx, enum ut20_cb_api call, int idx);
/* The call on session 0 from another thread while session 0's poll runs:
 * *returned_during_poll whether it returned before that poll did. */
int ut20_cb_call_during_poll(ut20_cb_ctx* ctx, enum ut20_cb_api call,
                             bool* returned_during_poll);
/* The call on session 0, which the admin moves to scheduler 1 after the call read its
 * slot and before it locked it. reused: a create put session 1 in the slot meanwhile,
 * else it is empty. *other_kept: session 1 has the source it had. */
int ut20_cb_call_racing_migration(ut20_cb_ctx* ctx, enum ut20_cb_api call, bool reused,
                                  bool* other_kept);
/* The last source update held the lock of the slot session 0 is in, not of another. */
bool ut20_cb_own_slot_locked(const ut20_cb_ctx* ctx);

/* A port as the no-DMA packing reads it: mt_if_nb_rx_desc(), mt_if_rx_l3_fit() and
 * mt_if_rx_l3_desc(). */
struct ut20_rx_port {
  uint16_t nb_rx_desc;
  bool l3_fit;
  uint32_t l3_desc;
};

/* The quota (Mb/s) a frame or slice session of type and bandwidth quota_mbs takes
 * without a DMA dev under the default scheduler quota, on port p and, if r is not NULL,
 * on port r too. */
int ut20_rx_quota_mbs_wo_dma(enum st20_type type, const struct ut20_rx_port* p,
                             const struct ut20_rx_port* r, int quota_mbs);
/* ST_QUOTA_TX1080P_PER_SCH: the 1080p59 bandwidths of the default scheduler quota. */
int ut20_quota_tx1080p_per_sch(void);

/* Two frame-level ST20 RX sessions st20_rx_create() gives no DMA dev, a 720p59.94 one and
 * then a 480p25 one, on schedulers whose limit is the sum of their with-DMA charges; then
 * both freed. */
struct ut20_rx_pair {
  int limit_mbs;
  int dma_quota_mbs[2];    /* the charge each would make with a DMA dev */
  int wo_dma_quota_mbs[2]; /* and without one */
  int sch[2];              /* the scheduler each got */
  int quota_mbs[2];        /* the charge each made */
  int freed_quota_mbs[2];  /* schedulers 0 and 1 after the frees */
  int freed_refs[2];
};
int ut20_rx_create_pair(struct ut20_rx_pair* r);

/* The RX ring of port, as dev_config_port() sets it; 0 until set. */
void ut20_ctx_set_nb_rx_desc(ut20_test_ctx* ctx, enum mtl_port port, uint16_t nb_rx_desc);
/* Port as one without a DPDK PMD (kernel socket, native AF_XDP). */
void ut20_ctx_set_not_dpdk_pmd(ut20_test_ctx* ctx, enum mtl_port port);

/* Run the production rv_attach() of an ST20 session of width x height at fps, as
 * st20_rx_create() would, over fake rx queues, on the ports ut20_ctx_create() gave the
 * ctx: an RTP-level one, or with auto_detect a frame-level ST20_RX_FLAG_AUTO_DETECT one,
 * whose frames wait for the detector. */
int ut20_ctx_attach_st20(ut20_test_ctx* ctx, bool auto_detect, uint32_t width,
                         uint32_t height, enum st_fps fps);
/* The same for a frame-level session with the ST20_RX_FLAG_* of flags. */
int ut20_ctx_attach_st20_frame(ut20_test_ctx* ctx, uint32_t flags, uint32_t width,
                               uint32_t height, enum st_fps fps);

/* ── whole-stream feeding through rv_burst() ──────────────────────────── */

#define UT20_MAX_BURST 128
#define UT20_MAX_DELIVERIES 32
#define UT20_MAX_EVENTS 64
#define UT20_DELIVERY_BYTES 1280
/* the "user meta" flag of row_length, as on the wire */
#define UT20_ROW_LEN_USER_META 0x8000

/* The rtp marker of a packet: AUTO sets it as a sender of the session's format does, on
 * the packet with the last bytes of the frame or field. */
enum ut20_marker { UT20_MARKER_AUTO, UT20_MARKER_ON, UT20_MARKER_OFF };

/* One packet as it is on the wire: row_number may carry ST20_SECOND_FIELD, row_offset
 * ST20_SRD_OFFSET_CONTINUATION, row_length ST20_RETRANSMIT or UT20_ROW_LEN_USER_META.
 * With the continuation flag a second line of row2_length bytes follows the first.
 * Payload byte j is (uint8_t)(fill + j); data_len 0 sends exactly the declared bytes. */
struct ut20_pkt {
  uint8_t port; /* enum mtl_session_port */
  uint8_t pt;
  uint32_t ssrc;
  uint32_t seq;
  uint32_t ts;
  uint16_t row_number;
  uint16_t row_offset;
  uint16_t row_length;
  uint16_t row2_length;
  uint16_t data_len;
  uint8_t fill;
  uint8_t marker; /* enum ut20_marker */
};

/* Give the session another format with the production rv_init_format(), its lines
 * line_pad bytes apart, and new buffers. */
int ut20_ctx_set_format(ut20_test_ctx* ctx, enum st20_fmt fmt, uint32_t width,
                        uint32_t height, bool interlaced, uint32_t line_pad);
const uint8_t* ut20_frame_addr(const ut20_test_ctx* ctx, int idx);
/* Feed a whole packet as a sender built it, from the Ethernet header on. */
int ut20_feed_wire(ut20_test_ctx* ctx, const void* pkt, size_t len, uint8_t port);
/* Feed the packets in order through rv_burst(), in bursts of at most `burst`
 * (<= UT20_MAX_BURST) consecutive packets of one port. Returns the sum of the burst
 * return values, or -errno when an mbuf cannot be built. */
int ut20_feed_burst(ut20_test_ctx* ctx, const struct ut20_pkt* pkts, int n, int burst);

/* ST 2110-22: nb_frames frames of pkts_per_frame packets of payload_len bytes (<= 1024),
 * packet idx carrying (uint8_t)(idx + j), the marker on the last of each frame, rtp
 * timestamps ts + 3003 * frame and sequence numbers from first_seq, fed through
 * rv_burst() in bursts. Needs ut20_ctx_attach_st22(). */
int ut20_feed_st22_burst(ut20_test_ctx* ctx, uint32_t first_seq, uint32_t ts,
                         int nb_frames, int pkts_per_frame, uint16_t payload_len,
                         int burst);
uint64_t ut20_st22_last_frame_hash(const ut20_test_ctx* ctx);
uint64_t ut20_fnv1a_hash(const void* data, size_t len);
uint16_t ut20_video_hdr_len(void);

/* ── observation ──────────────────────────────────────────────────────── */

/* A frame as notify_frame_ready saw it. Once enabled, the frame buffer is zeroed after
 * the notification, so every frame starts from zeros. */
struct ut20_delivery {
  enum st_frame_status status;
  uint64_t timestamp;
  uint32_t rtp_timestamp;
  size_t frame_total_size;
  size_t uframe_total_size;
  size_t frame_recv_size;
  bool second_field;
  uint32_t pkts_total;
  uint32_t pkts_recv[MTL_SESSION_PORT_MAX];
  size_t user_meta_size;
  uint8_t user_meta[64];
  uint8_t bytes[UT20_DELIVERY_BYTES]; /* the first bytes of the frame buffer */
};
struct ut20_slice_event {
  uint64_t timestamp;
  size_t frame_recv_size;
  uint32_t frame_recv_lines;
  bool second_field;
};
struct ut20_uframe_event {
  uint32_t row_number;
  uint32_t row_offset;
  uint32_t row_length;
  uint32_t pg_cnt;
  uint32_t timestamp;
  uint8_t first_byte;
};
struct ut20_rtcp_rx_stats {
  uint32_t ssrc;
  uint16_t last_seq;
  uint16_t last_cont;
  uint32_t rtp_received;
};

void ut20_ctx_enable_delivery_log(ut20_test_ctx* ctx);
int ut20_delivery_count(const ut20_test_ctx* ctx); /* at most UT20_MAX_DELIVERIES */
const struct ut20_delivery* ut20_delivery_get(const ut20_test_ctx* ctx, int idx);
/* every uframe_pg_callback call and every notify_slice_ready call, in order */
int ut20_uframe_event_count(const ut20_test_ctx* ctx);
const struct ut20_uframe_event* ut20_uframe_event_get(const ut20_test_ctx* ctx, int idx);
int ut20_slice_event_count(const ut20_test_ctx* ctx);
const struct ut20_slice_event* ut20_slice_event_get(const ut20_test_ctx* ctx, int idx);
/* the session's whole port_user_stats */
void ut20_user_stats(const ut20_test_ctx* ctx, struct st20_rx_user_stats* out);
uint32_t ut20_redundant_error_cnt(const ut20_test_ctx* ctx, enum mtl_session_port port);
/* the burst function rv_burst() calls: "plain_st20", "st20", "st22", "rtp",
 * "hdr_split", "detect", "detect_err", or NULL if none is set */
const char* ut20_handle_burst(const ut20_test_ctx* ctx);
/* mark the session header split, as a NIC that splits would, select its burst function
 * again with rv_select_handle_burst() and return it as ut20_handle_burst() does */
const char* ut20_reselect_hdr_split(ut20_test_ctx* ctx);
/* Header split on port P, as rv_init_hdr_split_frame() sets it up: frames of
 * pkts_per_frame packets of ST_VIDEO_BPM_SIZE bytes whose payloads the nic writes in
 * place into a harness buffer; pool_ready false is a session whose header split pool is
 * not ready. */
int ut20_ctx_enable_hdr_split(ut20_test_ctx* ctx, int pkts_per_frame, bool pool_ready);
/* Lay the header split frame out in `lines` lines; it has one after the enable. */
void ut20_ctx_set_hdr_split_lines(ut20_test_ctx* ctx, int lines);
/* Feed one header split packet through rv_burst(): its header in the first
 * segment, its payload (data_len or the declared bytes of fill + j) in a second one at
 * payload place `place` of the buffer. Returns rv_burst()'s result. */
int ut20_feed_hdr_split_pkt(ut20_test_ctx* ctx, const struct ut20_pkt* p, int place);
/* The payload at place `place` of the header split buffer, where a frame that starts at
 * place 0 holds its packet `place`. */
const uint8_t* ut20_hdr_split_payload(const ut20_test_ctx* ctx, int place);

/* ── optional features ────────────────────────────────────────────────── */

void ut20_ctx_set_interlaced(ut20_test_ctx* ctx, bool interlaced);
/* ST20_TYPE_SLICE_LEVEL with slices of slice_lines lines */
void ut20_ctx_enable_slice(ut20_test_ctx* ctx, uint32_t slice_lines);
/* ST20_RX_FLAG_SIMULATE_PKT_LOSS: each packet starts a burst of 1..burst_loss_max drops
 * with probability rate; the RNG is seeded here. */
void ut20_ctx_enable_sim_loss(ut20_test_ctx* ctx, float rate, uint16_t burst_loss_max,
                              uint64_t seed);
/* an RTCP RX on the port and ST20_RX_FLAG_ENABLE_RTCP, as attach makes them */
int ut20_ctx_enable_rtcp_rx(ut20_test_ctx* ctx, enum mtl_session_port port);
void ut20_rtcp_rx_stats(const ut20_test_ctx* ctx, enum mtl_session_port port,
                        struct ut20_rtcp_rx_stats* out);
void ut20_ctx_disable_rtcp_rx(ut20_test_ctx* ctx, enum mtl_session_port port);
/* a packet handling lcore ring of `count` slots; bursts are handed to it while it has
 * room. The drain frees what it holds, and returns how many of those mbufs the ring held
 * the only reference to, as the feeder had released its own. */
int ut20_ctx_enable_pkt_ring(ut20_test_ctx* ctx, unsigned int count);
int ut20_pkt_ring_count(const ut20_test_ctx* ctx);
uint32_t ut20_pkt_ring_drain(ut20_test_ctx* ctx);

/* ── session visit, detection and the pkt lcore ───────────────────────── */

/* Give each port a fake rx queue the visit polls in bursts of rx_burst_size. */
int ut20_ctx_enable_rxq(ut20_test_ctx* ctx, uint16_t rx_burst_size);
/* Leave the packets on the rx queue of their port, for the next visit. */
int ut20_rxq_push(ut20_test_ctx* ctx, const struct ut20_pkt* pkts, int n);
/* free mbufs of the harness pool: a visit frees every mbuf it received */
unsigned int ut20_pool_avail(void);
/* ST20_RX_FLAG_ENABLE_VSYNC with an epoch that already passed, so the next visit
 * signals ST_EVENT_VSYNC */
void ut20_ctx_enable_vsync(ut20_test_ctx* ctx);
/* the app callbacks in call order: 'F' notify_frame_ready, 'V' vsync */
const char* ut20_event_order(const ut20_test_ctx* ctx);
void ut20_ctx_set_attached(ut20_test_ctx* ctx, bool attached);
/* notify_detected replies slice_lines and uframe_size, and returns ret */
void ut20_ctx_set_notify_detected(ut20_test_ctx* ctx, int ret, uint32_t slice_lines,
                                  size_t uframe_size);
/* ops.linesize alone, as the app passed it, for the detector to check */
void ut20_ctx_set_ops_linesize(ut20_test_ctx* ctx, uint32_t linesize);
/* ext frames of buf_len bytes in ops, for the frame allocation after detection */
void ut20_ctx_set_ext_frames(ut20_test_ctx* ctx, size_t buf_len);
uint32_t ut20_slice_lines(const ut20_test_ctx* ctx);
size_t ut20_uframe_size(const ut20_test_ctx* ctx);
/* Run rv_pkt_lcore_func() on a thread until it has handled every packet the pkt ring
 * holds, then stop it. Needs ut20_ctx_enable_pkt_ring(). */
int ut20_pkt_lcore_run(ut20_test_ctx* ctx);
/* the bytes of a slot's frame that the tasklet (or, pkt_lcore, the slot owner) added */
uint64_t ut20_slot_recv_size(const ut20_test_ctx* ctx, int slot, bool pkt_lcore);

#ifdef __cplusplus
}
#endif

#endif /* _ST20_SESSION_HARNESS_H_ */
