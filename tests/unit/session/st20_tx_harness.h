/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the ST 2110-20 (video) TX epoch/pacing math unit tests.
 *
 * Wraps a single `st_tx_video_session_impl` and exposes thin wrappers over
 * the file-local `tv_frame_count_since_epoch()` and `tv_pacing_sync()`.
 * Both mocked time sources (PTP and TSC) are fully controllable so tests can
 * hit exact boundary values deterministically. All MTL internal types are
 * kept opaque so the C++ test layer never includes libmtl headers.
 */

#ifndef _ST20_TX_SESSION_HARNESS_H_
#define _ST20_TX_SESSION_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#include "st20_api.h"
#include "st_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut_txv_ctx ut_txv_ctx;

/* enum st21_tx_pacing_way */
enum ut_txv_pacing_way {
  UT_TXV_PACING_AUTO = 0,
  UT_TXV_PACING_RL = 1,
  UT_TXV_PACING_TSC = 2,
  UT_TXV_PACING_TSN = 3,
  UT_TXV_PACING_PTP = 4,
  UT_TXV_PACING_BE = 5,
  UT_TXV_PACING_TSC_NARROW = 6,
};

/* Initialise the shared DPDK EAL. Idempotent — safe to call once per gtest
 * fixture SetUp(). Returns 0 on success, < 0 on failure. */
int ut_txv_init(void);

/* Create a context with default pacing (frame_time=1ms, max_onward_epochs=3,
 * all other pacing fields zeroed). Caller owns the returned pointer and must
 * free it with ut_txv_destroy(). Returns NULL on allocation failure. */
ut_txv_ctx* ut_txv_create(void);
void ut_txv_destroy(ut_txv_ctx* ctx);

/* ── pacing setup ──────────────────────────────────────────────────────── */
/* pacing->frame_time and the epoch period of fps_tm, both frame_time_ns */
void ut_txv_set_frame_time(ut_txv_ctx* ctx, uint32_t frame_time_ns);
void ut_txv_set_max_onward_epochs(ut_txv_ctx* ctx, uint32_t max_onward_epochs);
void ut_txv_set_cur_epochs(ut_txv_ctx* ctx, uint64_t cur_epochs);
void ut_txv_set_epoch_resync(ut_txv_ctx* ctx, bool resync);
void ut_txv_set_tr_offset(ut_txv_ctx* ctx, long double tr_offset_ns);
void ut_txv_set_vrx(ut_txv_ctx* ctx, uint32_t vrx);
/* ops.start_vrx, the user's vrx tv_init_pacing() takes */
void ut_txv_set_start_vrx(ut_txv_ctx* ctx, uint16_t start_vrx);
void ut_txv_set_trs(ut_txv_ctx* ctx, long double trs_ns);
void ut_txv_set_warm_pkts(ut_txv_ctx* ctx, uint32_t warm_pkts);
/* ops.interlaced: selects the ST 2110-21 6.2 field/frame-grid schedule. */
void ut_txv_set_interlaced(ut_txv_ctx* ctx, bool enable);
/* s->s_type: the ST22 shape st22_tx_create() gives an ST22_TYPE_RTP_LEVEL session.
 * st22_info stays NULL, which is what distinguishes it from ST22 frame level and
 * makes its field parity unreadable. */
void ut_txv_set_st22_rtp_level(ut_txv_ctx* ctx, bool enable);
/* s->second_field -- the parity tv_st20_frame_init_meta() hands the NEXT frame. The
 * tasklet paths read it from there, and production flips it after each frame. */
void ut_txv_set_second_field(ut_txv_ctx* ctx, bool second_field);
/* Toggle ST20_TX_FLAG_EXACT_USER_PACING on the session's ops.flags. */
void ut_txv_set_exact_user_pacing(ut_txv_ctx* ctx, bool enable);
/* Toggle ST20_TX_FLAG_USER_PACING on the session's ops.flags. */
void ut_txv_set_user_pacing(ut_txv_ctx* ctx, bool enable);
/* Toggle ST20_TX_FLAG_USER_TIMESTAMP on the session's ops.flags: the RTP
 * timestamp is taken verbatim from the app-supplied timestamp instead of the
 * pacing-scheduled instant. Selects the branch of tv_pacing_rtp_stamp()
 * whose returned "reporting" TAI instant must match the RTP timestamp it
 * derived. */
void ut_txv_set_user_timestamp(ut_txv_ctx* ctx, bool enable);
/* Toggle ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH on the session's ops.flags: the RTP
 * timestamp is derived from the bare epoch, omitting tr_offset. Added to pin
 * that this basis (not pacing->ptp_time_cursor) is also what gets reported
 * back as frame->timestamp. */
void ut_txv_set_rtp_timestamp_epoch(ut_txv_ctx* ctx, bool enable);
/* Set ops.rtp_timestamp_delta_us, added to the RTP-timestamp source instant
 * (never to the actual TX schedule). Added to pin that the reported
 * frame->timestamp includes this delta too, so it still reconstructs
 * frame->rtp_timestamp. */
void ut_txv_set_rtp_timestamp_delta_us(ut_txv_ctx* ctx, int32_t delta_us);
/* Media (RTP) sampling clock rate, e.g. 90000 for video. */
void ut_txv_set_sampling_clock_rate(ut_txv_ctx* ctx, uint32_t sampling_rate);
/* Real TAI wall-clock cursor used as the source time for the non-user-
 * timestamp RTP derivation path in tv_pacing_rtp_stamp(). */
void ut_txv_set_ptp_time_cursor(ut_txv_ctx* ctx, uint64_t tai_ns);

/* Mocked time sources consumed by tv_pacing_sync() via mt_get_ptp_time()/
 * mt_get_tsc(). Take effect immediately; no auto-advance between calls. */
void ut_txv_set_mock_ptp_time(ut_txv_ctx* ctx, uint64_t ptp_ns);
void ut_txv_set_mock_tsc_time(ut_txv_ctx* ctx, uint64_t tsc_ns);

/* ── code under test ───────────────────────────────────────────────────── */
uint64_t ut_txv_calc_frame_count_since_epoch(ut_txv_ctx* ctx, uint64_t cur_tai,
                                             uint64_t required_tai);
/* Drives the mocked ptp/tsc values set above; required_tai as in the
 * production st20_tx_ops (0 = no user-supplied timestamp). */
int ut_txv_sync_pacing(ut_txv_ctx* ctx, uint64_t required_tai);
uint64_t ut_txv_pacing_required_tai(ut_txv_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                    uint64_t timestamp);
int ut_txv_run_frame_tasklet(ut_txv_ctx* ctx, enum st10_timestamp_fmt tfmt,
                             uint64_t timestamp, uint64_t* packet_tsc,
                             uint64_t* packet_ptp);
enum { UT_TXV_STAMP_PKTS = 16 };
/* what a pkt the builder did not stamp carries */
#define UT_TXV_NO_STAMP UINT64_MAX
/* the TSC/PTP stamp of each pkt of each session port, in ring order */
struct ut_txv_stamps {
  uint64_t tsc[MTL_SESSION_PORT_MAX][UT_TXV_STAMP_PKTS];
  uint64_t ptp[MTL_SESSION_PORT_MAX][UT_TXV_STAMP_PKTS];
};
/* Drives tv_build_st20_burst() over one copy-mode frame of total_pkts pkts, bulk pkts a
 * build, on num_port session ports. ways[] holds the pacing way of all
 * MTL_SESSION_PORT_MAX ports, used or not; NULL keeps the ways and stamping rule the
 * session has. The cursors start where tv_pacing_sync()
 * puts them for the mocked clocks; the mock TSC then advances build_ns after each
 * build. Returns the pkts each port got, dummies included, < 0 on failure. */
int ut_txv_run_frame_stamps(ut_txv_ctx* ctx, const enum st21_tx_pacing_way* ways,
                            int num_port, unsigned int bulk, int total_pkts,
                            uint64_t build_ns, struct ut_txv_stamps* stamps);
enum { UT_TXV_IOVA_PAGES_MAX = 2, UT_TXV_IOVA_PAGE_LEN = 64 };
/* tv_frame_get_offset_iova() of a frame at iova or, with pages > 0, of one whose page
 * table maps page i of UT_TXV_IOVA_PAGE_LEN bytes at page_iova[i] */
mtl_iova_t ut_txv_frame_offset_iova(ut_txv_ctx* ctx, mtl_iova_t iova,
                                    const mtl_iova_t* page_iova, uint16_t pages,
                                    size_t offset);
/* Drives tv_build_st20_burst() one visit at pkt_idx of a 2-pkt frame, its next pkt due
 * ahead_ns past the tsc. Returns the shortest lead the builder measured. */
int64_t ut_txv_run_frame_visit(ut_txv_ctx* ctx, int pkt_idx, int64_t ahead_ns);
/* the same, its next pkt due at tsc cursor_ns */
int64_t ut_txv_run_frame_visit_cursor(ut_txv_ctx* ctx, int pkt_idx,
                                      long double cursor_ns);
/* The next ut_txv_run_frame_visit() is slice level, the app reporting lines ready; -1,
 * the default, keeps it frame level. */
void ut_txv_set_visit_slice_lines(ut_txv_ctx* ctx, int lines);
/* a frame visit's transmitter call read the clock lag_ns before it */
void ut_txv_set_visit_lag_ns(ut_txv_ctx* ctx, uint64_t lag_ns);
/* a slice-level frame visit's lines-ready callback takes lines_ns */
void ut_txv_set_visit_lines_ns(ut_txv_ctx* ctx, uint64_t lines_ns);
/* Drives tv_build_rtp_burst() with one app packet whose st20_rfc4175_rtp_hdr row
 * number carries the given field parity, so the production builders' F-bit
 * extraction is what tv_pacing_sync() is told. tx_no_chain selects tv_build_rtp()
 * over tv_build_rtp_chain(). Sets ops.type to ST20_TYPE_RTP_LEVEL; combine with
 * ut_txv_set_st22_rtp_level() for the ST22 shape. Outputs pacing->cur_epochs, and
 * fails if no packet reached the TX ring. Returns 0 on success. */
int ut_txv_run_rtp_tasklet(ut_txv_ctx* ctx, bool second_field, bool tx_no_chain,
                           uint64_t* epoch);
enum { UT_TXV_RTP_PKTS_MAX = 8 };
/* An app packet: the RTP timestamp of its header and the TAI it is put with. */
struct ut_txv_rtp_pkt {
  uint32_t rtp_ts;
  uint64_t tai;
};
/* A built packet: its pacing stamps and RTP timestamp, and the epoch it was built on. */
struct ut_txv_rtp_sent {
  uint64_t ptp;
  uint64_t tsc;
  uint32_t rtp_ts;
  uint64_t epoch;
};
/* Gets and puts all nb_pkts app packets through the public RTP-level API before the
 * tasklet runs -- st20_tx_put_mbuf_tai(), or st22_tx_put_mbuf_tai() with
 * ut_txv_set_st22_rtp_level(), and the plain put_mbuf for a tai of 0 -- then has
 * tv_build_rtp_burst() build them one a call. tx_no_chain selects tv_build_rtp() over
 * tv_build_rtp_chain(), whose app mbufs come from a pool with no private area, as in
 * production. A non-NULL sent_r makes the session redundant and takes what the R leg
 * built. Returns the packets built into sent[], < 0 on setup failure or if the legs
 * built different counts. */
int ut_txv_run_rtp_pkts(ut_txv_ctx* ctx, bool tx_no_chain,
                        const struct ut_txv_rtp_pkt* pkts, int nb_pkts,
                        struct ut_txv_rtp_sent* sent, struct ut_txv_rtp_sent* sent_r);
/* An RTP-level session after a link resync and a reclaim period, the link flag of P down
 * or up: true while its frames still follow the epoch rule of a link drain. */
bool ut_txv_rtp_link_drain(ut_txv_ctx* ctx, bool down);
/* An RTP-level session with framebuff_cnt set, as an app sets it, and no frames, through
 * a link down and up: true while the drain goes on after the up. */
bool ut_txv_rtp_link_flap(ut_txv_ctx* ctx, uint16_t framebuff_cnt);
/* An RTP-level session that takes a link resync mid-frame, then receives the rest of
 * that frame and the start of the next frame. Reports built packets of each frame,
 * the pkt_idx and TSC stamp of the first built packet after the resync, and whether
 * every mbuf returned to the pool. */
struct ut_txv_rtp_resync_result {
  unsigned int old_frame_pkts;
  unsigned int new_frame_pkts;
  uint32_t first_pkt_idx;
  uint64_t first_pkt_tsc;
  uint64_t resync_tsc;
  bool pool_clean;
};
int ut_txv_rtp_resync_mid_frame(ut_txv_ctx* ctx, bool tx_no_chain,
                                struct ut_txv_rtp_resync_result* out);
/* Triggers link resync with queued packets in packet_ring; returns notify_rtp_done calls
 * emitted during the resync so blocked RTP apps wake up. */
int ut_txv_rtp_resync_notifies_app(ut_txv_ctx* ctx);
/* Drives tv_st22_frame_begin()'s frame->tx_st22_meta assignment -- the compressed-
 * video (ST22) mirror of tv_st20_frame_begin()'s frame->tv_meta assignment above,
 * so both production call sites are held to the same timestamp/rtp_timestamp
 * contract, not just the uncompressed-video one. tv_build_st22_burst() returns
 * before building any packet, so this needs only a ring (for its
 * rte_ring_full() guard), no mempool or packet payload setup. Outputs the
 * frame's timestamp/rtp_timestamp directly rather than routing through a
 * notify_frame_done callback, since st22_tx_video_info has no equivalent mock
 * plumbing in this harness yet. */
int ut_txv_run_st22_next_frame_step(ut_txv_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                    uint64_t timestamp, uint64_t* frame_timestamp,
                                    uint32_t* frame_rtp_timestamp);
/* What the app hands over at the first frame begin of ut_txv_run_frame_begin(). */
enum ut_txv_begin_app {
  UT_TXV_BEGIN_OK,       /* frame 0, free, with 4 bytes of st20 user meta */
  UT_TXV_BEGIN_BUSY,     /* get_next_frame() fails */
  UT_TXV_BEGIN_IN_USE,   /* frame 0 is still referenced */
  UT_TXV_BEGIN_BAD_META, /* st20 user meta or st22 codestream larger than allowed */
};
struct ut_txv_begin_out {
  int visit_ret; /* the builder tasklet's return at the last visit */
  int ret_code;  /* stat_build_ret_code */
  bool sending;  /* the session builds the frame */
  int refcnt;    /* of frame 0 */
  int next_calls;
  int done_calls;
  uint16_t done_idx;
  uint64_t user_busy;
  uint64_t user_meta_cnt;
  uint64_t first_field;
  uint64_t second_field;
  uint32_t max_next_frame_us; /* stat_max_next_frame_us */
};
/* visits builder visits of an interlaced one-port st20 (copy mode, one pkt a frame) or
 * st22 frame-level session that waits for its first frame. Returns < 0 on setup failure.
 */
int ut_txv_run_frame_begin(ut_txv_ctx* ctx, bool st22, enum ut_txv_begin_app app,
                           int visits, struct ut_txv_begin_out* out);
/* MTL_FLAG_TASKLET_TIME_MEASURE on or off, and the mock clock time each get_next_frame()
 * call of the app takes */
void ut_txv_set_time_measure(ut_txv_ctx* ctx, bool enable, uint64_t next_frame_ns);
/* What the rtcp queue of a session holds at a visit. */
enum ut_txv_rtcp_pkt {
  UT_TXV_RTCP_NONE,       /* nothing */
  UT_TXV_RTCP_NACK,       /* a NACK of pkt 0 */
  UT_TXV_RTCP_RUNT,       /* a pkt shorter than its eth/ipv4/udp headers */
  UT_TXV_RTCP_IP_OPTIONS, /* a NACK behind an ipv4 header with options */
};
struct ut_txv_rtcp_visit_out {
  int polls;              /* mt_rxq_burst() calls on the rtcp queue */
  int next_calls_at_poll; /* get_next_frame() calls before the poll */
  int next_calls;         /* get_next_frame() calls of the visit */
  uint32_t nack_received; /* the rtcp tx's stats */
  uint32_t retransmit_fail;
  uint32_t drop_invalid;
  bool rx_pkts_freed; /* the visit gave the rtcp pkts back */
};
/* One visit of a one-pkt copy-mode st20 frame session whose rtcp queue holds kind and
 * whose rtcp tx has sent nothing yet, with ST20_TX_FLAG_ENABLE_RTCP or without.
 * Returns < 0 on setup failure. */
int ut_txv_run_rtcp_visit(ut_txv_ctx* ctx, enum ut_txv_rtcp_pkt kind, bool rtcp,
                          struct ut_txv_rtcp_visit_out* out);
/* s->stamp_all: the builder stamps every pkt, not only a frame's first */
bool ut_txv_stamp_all(const ut_txv_ctx* ctx);
/* What the harness session has to do in ut_txv_run_tasklet_slots(). */
enum ut_txv_work {
  UT_TXV_WORK_NONE,  /* frame level, get_next_frame busy */
  UT_TXV_WORK_FRAME, /* frame level, starts a two-packet frame */
  UT_TXV_WORK_RTP,   /* RTP level, one app packet queued */
  UT_TXV_WORK_ST22,  /* ST22 frame level, starts a frame */
};
enum ut_txv_slot {
  UT_TXV_SLOT_SELF,     /* the harness session */
  UT_TXV_SLOT_IDLE,     /* a frame-level peer whose get_next_frame is always busy */
  UT_TXV_SLOT_INACTIVE, /* the same peer, not active */
  UT_TXV_SLOT_EMPTY,    /* no session */
};
/* Runs tvs_tasklet_handler() once over the manager slots in slots[], exactly one of
 * them UT_TXV_SLOT_SELF. Returns the handler's result, < 0 on setup failure. */
int ut_txv_run_tasklet_slots(ut_txv_ctx* ctx, enum ut_txv_work work,
                             const enum ut_txv_slot* slots, int nb_slots);
/* get_next_frame calls the peers of the last ut_txv_run_tasklet_slots() received. */
int ut_txv_peer_get_next_frame_calls(const ut_txv_ctx* ctx);

enum ut_txv_tasklet {
  UT_TXV_TASKLET_BUILDER,     /* tvs_tasklet_handler() */
  UT_TXV_TASKLET_TRANSMITTER, /* video_trs_tasklet_handler() */
};
/* One pass of a TX video tasklet over a session in slot 0, its lock held by the control
 * plane or not. Returns how often the tasklet ran the session; *locked_in_run is whether
 * the lock was held while it did, *locked_after whether it is held after the pass. */
int ut_txv_run_tasklet_lock_probe(ut_txv_ctx* ctx, enum ut_txv_tasklet tasklet,
                                  bool hold_lock, bool* locked_in_run,
                                  bool* locked_after);
/* The slot the tasklet published in the last probe's session (0), and the one it left
 * published after its run. */
void ut_txv_lock_probe_slots(const ut_txv_ctx* ctx, int* in_run, int* after);
enum ut_txv_control {
  UT_TXV_GET,         /* tx_video_session_get() */
  UT_TXV_GET_TIMEOUT, /* tx_video_session_get_timeout() */
  UT_TXV_GET_EMPTY,   /* tx_video_session_get_empty(), of an empty slot */
  UT_TXV_STATS_GET,   /* st20_tx_get_session_stats() */
  UT_TXV_STATS_RESET, /* st20_tx_reset_session_stats() */
  UT_TXV_UPDATE_DST,  /* st20_tx_update_destination() */
  UT_TXV_FREE,        /* st20_tx_free() */
};
/* Runs a control-plane call on the session while a thread acting as its scheduler, in a
 * pass, ends the pass on each quiescent wait. Returns how many waits the call began, < 0
 * if it failed; *locked_at_wait is whether the session lock was held at each. */
int ut_txv_run_control(ut_txv_ctx* ctx, enum ut_txv_control call, bool* locked_at_wait);
/* The same once the session migrated to another slot of another scheduler, which then
 * acts as the one in a pass. */
int ut_txv_run_control_after_migration(ut_txv_ctx* ctx, enum ut_txv_control call,
                                       bool* locked_at_wait);
/* The call while the session migrates to another scheduler during the call's wait on the
 * old slot's scheduler, so the slot no longer holds it once waited. Returns the result.
 */
int ut_txv_run_control_racing_migration(ut_txv_ctx* ctx, enum ut_txv_control call);
/* The call while a migration holds the old slot, as tx_video_migrate_to() does: the call
 * blocks on it and finds it empty once locked. Returns the call's result. */
int ut_txv_run_control_blocked_by_migration(ut_txv_ctx* ctx, enum ut_txv_control call);
/* The call from the scheduler's own thread, as from a callback, while (held) a writer
 * holds the session lock and waits for the pass in flight. Returns the call's result, or
 * -ETIMEDOUT if the call hung until a watchdog ended that pass after 1 s. */
int ut_txv_run_control_in_callback(ut_txv_ctx* ctx, enum ut_txv_control call, bool held);
/* tx_video_session_get_timeout() while the scheduler is in a pass that never ends.
 * Returns whether it got the session; *locked_after whether the lock stayed held. */
bool ut_txv_get_timeout_on_endless_pass(ut_txv_ctx* ctx, int timeout_us,
                                        bool* locked_after);
/* The control call (update destination, or a get of a slot) while a peer's callback in
 * the scheduler's pass needs the caller's mutex. */
bool ut_txv_control_with_peer_callback_completes(ut_txv_ctx* ctx,
                                                 enum ut_txv_control call,
                                                 int timeout_ms);
/* Scenario 4: S's frame-done callback, run on scheduler 1's thread under a lock that
 * scheduler 0's pass needs, takes S with tx_video_session_get(). */
bool ut_txv_own_query_from_other_scheduler_completes(ut_txv_ctx* ctx, int timeout_ms);
/* Runs two scheduler callbacks that each take a session of the other scheduler, not the
 * one it runs, with tx_video_session_get(). */
bool ut_txv_cross_scheduler_gets_complete(ut_txv_ctx* ctx, int timeout_ms);
/* Migrates the source while a destination callback takes its old slot with
 * tx_video_session_get(). */
bool ut_txv_migration_with_destination_callback_completes(ut_txv_ctx* ctx,
                                                          int timeout_ms);
/* The tasklets fence each slot store, as without membarrier(2), or rely on it. */
void ut_txv_set_dp_fence(ut_txv_ctx* ctx, bool fence);
/* The call, from another thread, on a session (slot 1) whose own callback runs on its
 * scheduler: *done_in_callback whether it returned before that callback did. Returns the
 * call's result. */
int ut_txv_control_during_own_callback(ut_txv_ctx* ctx, enum ut_txv_control call,
                                       bool* done_in_callback);
/* What the last UT_TXV_STATS_GET control call read. */
void ut_txv_control_stats(const ut_txv_ctx* ctx, struct st20_tx_user_stats* stats);

/* Adds add to the session's counters field by field, as its tasklets count. */
void ut_txv_add_user_stats(ut_txv_ctx* ctx, const struct st20_tx_user_stats* add);
/* st20_tx_get_session_stats() / st20_tx_reset_session_stats() of the session */
int ut_txv_get_stats(ut_txv_ctx* ctx, struct st20_tx_user_stats* stats);
int ut_txv_reset_stats(ut_txv_ctx* ctx);
/* The get while another thread is in a reset of the session, for up to 1 s. Returns the
 * get's result; *reset_at_return whether that reset was still in flight then. */
int ut_txv_get_stats_during_reset(ut_txv_ctx* ctx, struct st20_tx_user_stats* stats,
                                  bool* reset_at_return);

/* The CPUs the process may run on but the one the EAL pinned the caller to, for the
 * threads of ut_txv_run_readers(): its scheduler and each reader need one. */
int ut_txv_spare_cpus(void);
/* Passes of a tasklet over two slots, a peer that works 5 us a pass in slot 0 and the
 * read session in slot 1, on a thread acting as their scheduler. Each run of the read
 * session adds one to each of its counters. Meanwhile `getters` threads call the stats
 * get on it in a loop and `resetters` threads call the reset, pausing get_pause_us and
 * reset_pause_us after each call. */
struct ut_txv_reader_load {
  enum ut_txv_tasklet tasklet;
  int passes;
  int getters;
  int resetters;
  int get_pause_us;
  int reset_pause_us;
};
struct ut_txv_reader_result {
  int ran;          /* passes that ran the read session */
  int longest_skip; /* consecutive passes that skipped it */
  uint64_t longest_skip_ns;
  uint64_t passes_ns;
  uint64_t gets;
  uint64_t resets;
  int call_err; /* the first failed call's result, else 0 */
  /* gets with a field above 2^63, i.e. below the reset it is counted from */
  uint64_t wrapped;
  /* gets compared to their thread's last one, with no reset since, and those of them
   * with a field below it */
  uint64_t compared;
  uint64_t backwards;
  bool hung; /* a get or reset had not returned 5 s after the passes */
};
/* Returns 0, -ENOSPC if a thread has no spare CPU, or < 0 if the threads or sessions
 * could not be set up. */
int ut_txv_run_readers(ut_txv_ctx* ctx, const struct ut_txv_reader_load* load,
                       struct ut_txv_reader_result* out);

/* A frame-level session of UT_TXV_ZC_FRAMES one-pkt frames, run by tvs_tasklet_handler()
 * against an app that hands over a chosen frame, or is busy, with reclaim.enabled or not.
 * Pkts keep a frame referenced (refs); mt_txq_reclaim() frees those ut_txv_zc_nic_sent()
 * marks sent. Frames are built by copy: the build path is not under test. Every leg last
 * burst at setup, and the hang threshold is off until ut_txv_zc_set_hang_ns(). */
int ut_txv_zc_setup(ut_txv_ctx* ctx, bool tx_reclaim, int num_port);
void ut_txv_zc_teardown(ut_txv_ctx* ctx);
void ut_txv_zc_set_nic_refs(ut_txv_ctx* ctx, int frame, int refs);
/* the frame is held over a link resync: it waits for the NIC ring, not for a reclaim */
void ut_txv_zc_set_link_held(ut_txv_ctx* ctx, int frame);
void ut_txv_zc_nic_sent(ut_txv_ctx* ctx, int frame);
void ut_txv_zc_set_app(ut_txv_ctx* ctx, int frame, bool busy);
/* the frame the session built last, whose pkts are still on their way */
void ut_txv_zc_set_last_built(ut_txv_ctx* ctx, int frame);
void ut_txv_zc_run(ut_txv_ctx* ctx);
/* tv_frames_out() alone, the step before the app is asked, for any num_port */
bool ut_txv_zc_frames_out(ut_txv_ctx* ctx);
int ut_txv_zc_reclaim_calls(const ut_txv_ctx* ctx);
/* mt_txq_reclaim() calls on the queue of session port leg */
int ut_txv_zc_leg_reclaims(const ut_txv_ctx* ctx, int leg);
void ut_txv_zc_set_hang_ns(ut_txv_ctx* ctx, uint64_t hang_ns);
/* the transmitter of leg sent a burst at the mock time */
void ut_txv_zc_leg_burst_now(ut_txv_ctx* ctx, int leg);
/* the link flag of port, as mt_dev_link_poll() sets it */
void ut_txv_set_link_down(ut_txv_ctx* ctx, int port, bool down);
/* each leg gets an rtcp_tx whose mt_rtcp_tx_buffer_reset() calls are counted */
void ut_txv_set_rtcp_legs(ut_txv_ctx* ctx);
int ut_txv_rtcp_resets(const ut_txv_ctx* ctx, int leg);
/* the RTCP buffer of leg keeps a pkt of the frame the pipe session builds, a count on it
 * that the next reset of the buffer frees; -EINVAL if no chain frame is in build */
int ut_txv_pipe_rtcp_keep(ut_txv_ctx* ctx, int leg);
/* tv_link_resync(), the start over of the builder after a port lost its link */
void ut_txv_link_resync(ut_txv_ctx* ctx);
/* recovery of leg pending, cleared as the transmitter would on handling it */
bool ut_txv_zc_take_recovery(ut_txv_ctx* ctx, int leg);
/* packet 0 target of the frame built last, pacing.tsc_time_frame_start */
void ut_txv_zc_set_next_frame_due(ut_txv_ctx* ctx, uint64_t tsc_ns);
unsigned int ut_txv_zc_built_pkts(const ut_txv_ctx* ctx);
/* ST_TX_VIDEO_RECLAIM_NS: the least time between two reclaims of a session */
uint64_t ut_txv_reclaim_interval_ns(void);
int ut_txv_run_transmitter_boundary(ut_txv_ctx* ctx, enum ut_txv_pacing_way way,
                                    uint64_t delta_ns, int* bursts_before_target,
                                    int* bursts_at_target);
/* Starts a frame of late_pkt + 1 pkts at the mocked ptp time. Port P's RL transmitter,
 * without a plan, sends each pkt as it is built at its target, and late_pkt late_ns past
 * it. Returns the frames it added to stat_rl.vrx_frames, < 0 on setup failure. */
int ut_txv_run_frame_rl_late(ut_txv_ctx* ctx, uint32_t late_pkt, uint64_t late_ns);
/* the same, pkt late_pkt late_ns[port] late on each port */
int ut_txv_run_frame_rl_late_ports(ut_txv_ctx* ctx, uint32_t late_pkt,
                                   const uint64_t* late_ns);
/* the pkts of the next ut_txv_run_frame_rl_late() carry this TSC/PTP stamp from their
 * mbufs' last use until the builder stamps them */
void ut_txv_set_stale_stamps(ut_txv_ctx* ctx, uint64_t stamp);
/* Runs the BE transmitter once over a dummy pkt, which it frees and bursts none of.
 * Sets *freed_reads to its reads of a freed pkt's index. Returns 0, < 0 if it freed
 * none or on setup failure. */
int ut_txv_run_be_dummy(ut_txv_ctx* ctx, uint32_t* freed_reads);
/* Runs the launch-time (TSN) transmitter once over one packet whose PTP target is
 * target_ptp, with the tx timestamp dynfield and flag registered as mt_dev.c does.
 * Sets *launch_time to the packet's timestamp dynfield and *launch_flag to whether it
 * carries the tx timestamp flag, as handed to the queue. Returns 0, < 0 if the packet
 * did not reach the queue or on setup failure. */
int ut_txv_run_launch_time(ut_txv_ctx* ctx, uint64_t target_ptp, uint64_t* launch_time,
                           bool* launch_flag);
/* Drives tv_init_hw() for a one-port session whose logical port P maps to
 * phy_port, after recording a rate-limiter training result (trained_bps) for the
 * session's bitrate on phy_port only. The TX queue request is intercepted and
 * failed; outputs the physical port and bytes_per_sec it carried. Returns 0 if
 * exactly one queue was requested. */
int ut_txv_run_init_hw_rl_lookup(ut_txv_ctx* ctx, enum mtl_port phy_port,
                                 uint64_t trained_bps, enum mtl_port* queue_port,
                                 uint64_t* queue_bps);
/* Toggle MTL_FLAG_RANDOM_SRC_PORT in the instance's init flags. */
void ut_txv_set_random_src_port(ut_txv_ctx* ctx, bool enable);
/* Drives tv_dst_eth() and tv_update_dst() on a one-port session with the given
 * ops.udp_src_port and the source port st20_tx_create() chose (created_src_port). A
 * user-supplied destination MAC keeps ARP out of it. Outputs the UDP ports now in the
 * session's packet header template, host order. Returns 0 on success. */
int ut_txv_update_dst(ut_txv_ctx* ctx, uint16_t udp_src_port, uint16_t created_src_port,
                      uint16_t new_udp_port, uint16_t* hdr_src_port,
                      uint16_t* hdr_dst_port);
/* Drives tv_pacing_rtp_stamp() directly with the pacing state set up
 * above (ptp_time_cursor, sampling_clock_rate). Returns the TAI the RTP timestamp
 * was derived from. */
uint64_t ut_txv_update_rtp_time_stamp(ut_txv_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                      uint64_t timestamp);
/* Drives the real tv_init_pacing() -- the only place pacing->tr_offset is derived
 * for a live session. Forces TSC pacing so no NIC queue or rate-limiter training
 * is needed. Returns tv_init_pacing()'s status; read the result with
 * ut_txv_pacing_tr_offset() below. */
int ut_txv_init_pacing(ut_txv_ctx* ctx, uint32_t height, bool interlaced,
                       enum st_fps fps);
/* tv_pacing_train() of a one-port 1080p59.94 RL session without a pre-train result,
 * GPM_SL or BPM, against an RL queue of nb_tx_desc descriptors draining a NORMAL pad in
 * pad_ns and any other by its bytes. */
int ut_txv_train_rl_pacing(ut_txv_ctx* ctx, uint16_t nb_tx_desc, long double pad_ns,
                           bool bpm);
/* A one-port 25 fps session of fmt in packing, laid out by the real tv_init_pkt(); an
 * interlaced one packs a field. */
int ut_txv_init_frame(ut_txv_ctx* ctx, enum st20_packing packing, enum st20_fmt fmt,
                      uint32_t width, uint32_t height, bool interlaced);
/* Pkts of that session's frame, as tv_build_st20() builds them, whose training pad
 * differs from them in bytes. */
int ut_txv_mis_sized_pads(ut_txv_ctx* ctx);
/* tv_pacing_train() of the ut_txv_init_frame() GPM_SL session of fmt at fps, against the
 * same RL queue mock as ut_txv_train_rl_pacing(): a NORMAL pad drains in pad_trs of a
 * trs, any other pad by its bytes. */
int ut_txv_train_rl_gpm_sl(ut_txv_ctx* ctx, enum st20_fmt fmt, uint32_t width,
                           uint32_t height, enum st_fps fps, long double pad_trs);
/* Shaper time of one frame of that session at the trained pad_interval: every line's
 * pkts by their bytes, from the line geometry, plus the NORMAL pads between them. */
long double ut_txv_gpm_sl_frame_ns(const ut_txv_ctx* ctx);
uint32_t ut_txv_line_tail_pkts(const ut_txv_ctx* ctx);
uint32_t ut_txv_normal_pkts(const ut_txv_ctx* ctx);
/* bytes of the NORMAL pkt */
uint16_t ut_txv_normal_size(const ut_txv_ctx* ctx);
float ut_txv_pad_interval(const ut_txv_ctx* ctx);
/* ops.type of the next ut_txv_train_rl_pacing(): RTP level trains on NORMAL pads only */
void ut_txv_set_rtp_level(ut_txv_ctx* ctx, bool enable);
/* mt_pacing_train_pad_result_add() and _search() of port P with that pad mix, on a queue
 * programmed at queue_bps */
int ut_txv_pad_result_add(ut_txv_ctx* ctx, uint64_t bps, uint64_t queue_bps,
                          uint64_t bytes, uint32_t normal, uint32_t pkts,
                          float pad_interval);
int ut_txv_pad_result_search(ut_txv_ctx* ctx, uint64_t bps, uint64_t queue_bps,
                             uint64_t bytes, uint32_t normal, uint32_t pkts,
                             float* pad_interval);
/* a bps retrain result for the rate of the session ut_txv_train_rl_pacing() set up */
int ut_txv_add_trained_bps(ut_txv_ctx* ctx, uint64_t bps);
/* Training traffic still in that queue, as shaper time. */
uint64_t ut_txv_train_queued_ns(const ut_txv_ctx* ctx);
uint64_t ut_txv_slept_ns(const ut_txv_ctx* ctx);
/* the bytes/s on the RL queue of session port port, as the last training left it */
uint64_t ut_txv_rl_queue_bps(const ut_txv_ctx* ctx, int port);
/* The training queue keeps its first drain when the training reprograms it, as a PF
 * that applies a VF queue rate only at the next queue enable. */
void ut_txv_set_train_rate_deferred(ut_txv_ctx* ctx, bool deferred);
/* The next ut_txv_train_rl_pacing() runs through tv_init_pacing(), which falls back to
 * TSC on a failed training. */
void ut_txv_set_train_init_pacing(ut_txv_ctx* ctx, bool init_pacing);
/* the bytes/s tv_init_hw() asks mt_txq_get() for on port P, and tv_rl_bps() */
uint64_t ut_txv_queue_request_bps(ut_txv_ctx* ctx);
uint64_t ut_txv_session_rl_bps(ut_txv_ctx* ctx);
/* A session for tv_tx_reclaims() and tv_init_tx_chain(), on ports that reclaim or not,
 * on shared TX queues or dedicated ones */
struct ut_txv_reclaim_case {
  uint16_t port_rs_thresh[2]; /* mt_if_tx_reclaim_rs_thresh(), 0 for no reclaim */
  int num_port;
  bool shared_txq;
  bool rtcp;
  bool rtp_level;
  int total_pkts;
  int frames_cnt;
  bool no_chain; /* the ports cannot chain mbufs */
};
bool ut_txv_tx_reclaims(ut_txv_ctx* ctx, const struct ut_txv_reclaim_case* c);
/* tv_init_tx_chain() of that session at nb_tx_desc: zero copy, and reclaimed or not */
void ut_txv_init_tx_chain(ut_txv_ctx* ctx, const struct ut_txv_reclaim_case* c,
                          uint16_t nb_tx_desc, bool* zero_copy, bool* tx_reclaim);
/* ut_txv_init_rl_pacing() without the pre-arm and trim pads tv_init_hw() builds for RL
 * ports */
void ut_txv_set_no_trim_pads(ut_txv_ctx* ctx);
/* tv_init_trim_pads() of port P with that pacing way and NORMAL pkt size, then
 * tv_uinit_hw(): the lengths of the coarse and fine trim pads and of the uncut pre-arm
 * pad it builds, 0 for none */
int ut_txv_init_trim_pads(ut_txv_ctx* ctx, enum st21_tx_pacing_way way,
                          uint32_t normal_size, uint32_t lens[3]);
/* Drives the real tv_init_pacing() for a GPM RL session of ut_txv_set_rl_format() on
 * num_port ports, each with its RL queue (port i on physical port i, an iavf VF unless
 * ut_txv_set_ice_pf() made it an ice PF). tv_pacing_train() resolves pad_interval without
 * the NIC: from user_pad_interval when non-zero, else the static table when static_pad,
 * else the pre-train result trained_pad_interval[port]; a port without one (0) trains,
 * which ut_txv_set_ptp_wait_ret() can make fail. */
int ut_txv_init_rl_pacing(ut_txv_ctx* ctx, int num_port, uint16_t user_pad_interval,
                          bool static_pad, const float* trained_pad_interval, bool wide);
/* The YUV 4:2:2 10-bit GPM format of the next ut_txv_init_rl_pacing(), 1080p59.94 unless
 * set; fps is the field rate when interlaced. */
void ut_txv_set_rl_format(ut_txv_ctx* ctx, uint32_t width, uint32_t height,
                          bool interlaced, enum st_fps fps);
/* The next ut_txv_init_rl_pacing() lays the frame out in packing and fmt by the real
 * tv_init_pkt(), on RL queues of nb_tx_desc descriptors. */
void ut_txv_set_rl_layout(ut_txv_ctx* ctx, enum st20_packing packing, enum st20_fmt fmt,
                          uint16_t nb_tx_desc);
/* The bytes/s on the RL queue of session port port at ut_txv_init_rl_pacing(), as a
 * retrain left it; unset, what tv_init_hw() asks mt_txq_get() for. */
void ut_txv_set_rl_queue_bps(ut_txv_ctx* ctx, int port, uint64_t bps);
/* Each burst call of the next RL training costs the CPU that many trs, 0 unset */
void ut_txv_set_train_burst_trs(ut_txv_ctx* ctx, long double trs);
/* mt_ptp_wait_stable()'s return to tv_pacing_train(), 0 again at ut_txv_create() */
void ut_txv_set_ptp_wait_ret(int ret);
/* Physical port is a DPDK-driven ice PF with this mtl_port_init_params.rl_burst_size
 * (0 = the PMD default). Call before ut_txv_init_rl_pacing(). */
void ut_txv_set_ice_pf(ut_txv_ctx* ctx, int port, uint32_t rl_burst_size);
long double ut_txv_pacing_trs(const ut_txv_ctx* ctx);
uint32_t ut_txv_pacing_warm_pkts(const ut_txv_ctx* ctx);
/* the rl_plan[] pad_ns / bucket_ns of a session port, in ns */
long double ut_txv_rl_drain(const ut_txv_ctx* ctx, int port);
long double ut_txv_rl_credit(const ut_txv_ctx* ctx, int port);
long double ut_txv_rl_absorb(const ut_txv_ctx* ctx, int port);
/* the plan's anchor_pads, as tv_rl_plan_init() sized it */
uint16_t ut_txv_rl_anchor_pads(const ut_txv_ctx* ctx, int port);
int64_t ut_txv_rl_vrx_budget(const ut_txv_ctx* ctx, int port);
long double ut_txv_rl_refill(const ut_txv_ctx* ctx, int port);
/* the frames of ut_txv_run_frame_rl_late() go ST 2022-7, their R port RL with this VRX
 * budget */
void ut_txv_set_redundant_budget(ut_txv_ctx* ctx, int64_t vrx_budget_ns);
/* the pacing way of every port of the next ut_txv_init_rl_pacing(), RL unless set */
void ut_txv_set_init_pacing_way(ut_txv_ctx* ctx, enum ut_txv_pacing_way way);
/* Toggle ST20_TX_FLAG_DISABLE_BULK: the next ut_txv_init_rl_pacing() uses bulk 1. */
void ut_txv_set_disable_bulk(ut_txv_ctx* ctx, bool enable);
/* s->trs_wire_tsc[port], the wire end only an RL port keeps */
uint64_t ut_txv_trs_wire_tsc(const ut_txv_ctx* ctx, int port);
uint64_t ut_txv_rl_vrx_frames(const ut_txv_ctx* ctx);
/* one port paced way, its RL plan's vrx_budget_ns (0: judges no pkt) */
void ut_txv_set_port_pacing(ut_txv_ctx* ctx, enum ut_txv_pacing_way way,
                            int64_t vrx_budget_ns);
/* stat_rl.start_late, the frames tv_pacing_sync() started past their target */
uint64_t ut_txv_rl_start_late(const ut_txv_ctx* ctx);
uint32_t ut_txv_pacing_vrx(const ut_txv_ctx* ctx);
/* the rest of the rl_plan[] the transmitter's pre-arm reads */
bool ut_txv_rl_armed(const ut_txv_ctx* ctx, int port);
uint16_t ut_txv_rl_pad_size(const ut_txv_ctx* ctx, int port);
int64_t ut_txv_rl_trim_pads(const ut_txv_ctx* ctx, int port);
/* Drives st_tai_round_to_media_clk_ns() -- the snap tv_pacing_sync() applies to the
 * scheduled instant unless a non-RL pre-fill spans a tick, so tests can express an
 * expectation as the raw ST 2110-21 sum instead of a pre-rounded constant. */
uint64_t ut_txv_round_to_media_clk(uint64_t tai_ns, uint32_t sampling_rate);

/* ── session-owned mempool release (tv_mempool_free) ──────────────────── */
/* Install a private header mempool on port P, as tv_mempool_init() would.
 * Returns 0 on success. ut_txv_destroy() releases whatever is left over. */
int ut_txv_install_hdr_mempool(ut_txv_ctx* ctx);
/* Take one mbuf out of the installed pool, mimicking an mbuf the transmitter
 * still holds. Returns 0 on success. */
int ut_txv_hold_hdr_mbuf(ut_txv_ctx* ctx);
void ut_txv_release_hdr_mbuf(ut_txv_ctx* ctx);
/* Mark the installed pool as borrowed rather than session-owned. */
void ut_txv_set_tx_mono_pool(ut_txv_ctx* ctx, bool enable);
void ut_txv_set_hdr_mempool_reuse_rx(ut_txv_ctx* ctx, bool enable);
/* Drives tv_mempool_free(): 0 when every pool was released, < 0 otherwise. */
int ut_txv_mempool_free(ut_txv_ctx* ctx);
/* Whether the session still points at the pool. */
bool ut_txv_hdr_mempool_installed(const ut_txv_ctx* ctx);
/* Whether the pool itself still exists, independent of the session's pointer. */
bool ut_txv_hdr_mempool_alive(const ut_txv_ctx* ctx);

/* ── ext-frame completion (tv_frame_free_cb) ───────────── */
enum { UT_TXV_FRAME_SIZE = 4 };
/* the frames of the ut_txv_zc_*() zero-copy session */
enum { UT_TXV_ZC_FRAMES = 2 };
/* One ST_FT_FLAG_EXT frame holding buf, fully built and still in flight in the
 * transmitter. Buffers are UT_TXV_FRAME_SIZE bytes. Returns 0 on success. */
int ut_txv_ext_frame_setup(ut_txv_ctx* ctx, void* buf);
/* st20_tx_set_ext_frame() on the session's public handle. */
int ut_txv_set_ext_frame(ut_txv_ctx* ctx, uint16_t idx, void* buf);
/* Releases the ext buffer the way the last mbuf free does
 * (tv_frame_free_cb). */
void ut_txv_ext_frame_complete(ut_txv_ctx* ctx);
/* notify_frame_done re-arms the completed frame with buf, as st20p_tx_put_ext_frame()
 * does. */
void ut_txv_set_rearm_on_done(ut_txv_ctx* ctx, void* buf);
/* notify_frame_done runs the builder once; get_next_frame hands back the frame. */
void ut_txv_set_build_on_done(ut_txv_ctx* ctx);
int ut_txv_rearm_ret(const ut_txv_ctx* ctx);
/* st20_tx_get_framebuffer() of the completed frame, read inside notify_frame_done. */
void* ut_txv_done_framebuffer(const ut_txv_ctx* ctx);
/* The same, read inside notify_frame_done after the re-arm. */
void* ut_txv_rearmed_framebuffer(const ut_txv_ctx* ctx);
/* Packets on the TX ring after the builder run started from notify_frame_done. */
unsigned int ut_txv_built_on_done(const ut_txv_ctx* ctx);
/* Whether the meta notify_frame_done got was unchanged after that builder run. */
bool ut_txv_done_meta_kept(const ut_txv_ctx* ctx);
void* ut_txv_framebuffer(const ut_txv_ctx* ctx);
mtl_iova_t ut_txv_ext_frame_iova(const ut_txv_ctx* ctx);

/* ── accessors ─────────────────────────────────────────────────────────── */
uint64_t ut_txv_cur_epochs(const ut_txv_ctx* ctx);
long double ut_txv_pacing_tr_offset(const ut_txv_ctx* ctx);
long double ut_txv_tsc_time_cursor(const ut_txv_ctx* ctx);
long double ut_txv_ptp_time_cursor(const ut_txv_ctx* ctx);
uint64_t ut_txv_tsc_time_frame_start(const ut_txv_ctx* ctx);
uint64_t ut_txv_stat_epoch_onward(const ut_txv_ctx* ctx);
uint64_t ut_txv_stat_epoch_drop(const ut_txv_ctx* ctx);
uint64_t ut_txv_stat_error_user_timestamp(const ut_txv_ctx* ctx);
uint64_t ut_txv_stat_epoch_mismatch(const ut_txv_ctx* ctx);
int ut_txv_notify_late_calls(const ut_txv_ctx* ctx);
uint64_t ut_txv_notify_late_last_delta(const ut_txv_ctx* ctx);
int ut_txv_get_next_frame_calls(const ut_txv_ctx* ctx);
int ut_txv_notify_frame_done_calls(const ut_txv_ctx* ctx);
uint16_t ut_txv_notify_frame_done_idx(const ut_txv_ctx* ctx);
uint64_t ut_txv_notify_frame_done_timestamp(const ut_txv_ctx* ctx);
uint64_t ut_txv_notify_frame_done_epoch(const ut_txv_ctx* ctx);
/* Parity the session actually scheduled, as the app sees it in notify_frame_done(). */
bool ut_txv_notify_frame_done_second_field(const ut_txv_ctx* ctx);
/* The frame->rtp_timestamp the app would see in notify_frame_done(); paired
 * with ut_txv_notify_frame_done_timestamp() above to check that one
 * reconstructs the other via st10_tai_to_media_clk(). */
uint32_t ut_txv_notify_frame_done_rtp_timestamp(const ut_txv_ctx* ctx);
bool ut_txv_frame_is_waiting(const ut_txv_ctx* ctx);
int ut_txv_frame_refcnt(const ut_txv_ctx* ctx);
uint64_t ut_txv_stat_port_build(const ut_txv_ctx* ctx);
uint64_t ut_txv_stat_port_frames(const ut_txv_ctx* ctx);
uint64_t ut_txv_stat_exceed_frame_time(const ut_txv_ctx* ctx);
/* Result of the last ut_txv_update_rtp_time_stamp() call. */
uint32_t ut_txv_rtp_time_stamp(const ut_txv_ctx* ctx);

/* Run the periodic TX video stats dump (tv_sessions_stat) with a capturing log
 * printer. Returns the number of log lines emitted; *locked_lines receives how
 * many of them were emitted while the session spinlock was held. */
int ut_txv_run_sessions_stat(ut_txv_ctx* ctx, int* locked_lines);
/* the pool frees of the last ut_txv_run_sessions_stat() under the session lock */
int ut_txv_stat_locked_pool_frees(void);
/* tv_detach() of the session, as st20_tx_free() does; its ERR lines */
int ut_txv_run_detach(ut_txv_ctx* ctx);
/* s->trs_released[port], the transmitter call that last released the port */
void ut_txv_set_trs_released(ut_txv_ctx* ctx, int port, uint64_t visit);
uint64_t ut_txv_trs_released(const ut_txv_ctx* ctx, int port);
/* mgr->trs_refused[] of slot 0 of scheduler 0, the session's before any migrate */
void ut_txv_set_slot_refused(ut_txv_ctx* ctx, uint8_t ports);
int ut_txv_slot_refused(const ut_txv_ctx* ctx);
/* the same of the slot the last ut_txv_run_migrate() moved the session to */
int ut_txv_migrated_slot_refused(const ut_txv_ctx* ctx);
/* st_tx_video_session_migrate() of the session to scheduler 1, then its links restored;
 * its ERR lines */
int ut_txv_run_migrate(ut_txv_ctx* ctx);
/* First log line captured by the last ut_txv_run_sessions_stat() call. */
const char* ut_txv_stat_first_log_line(void);
/* its first error line, "" without one */
const char* ut_txv_stat_error_log_line(void);
/* stat_rl as the tasklet leaves it after frames flagged, pkt0 of them at packet 0, the
 * latest late_ns past its target */
void ut_txv_set_rl_vrx(ut_txv_ctx* ctx, uint64_t frames, uint64_t pkt0, uint64_t late_ns);
/* adds frames whose pre-arm found the frame before still queued and in-frame pads left
 * out behind a held RL queue end */
void ut_txv_set_rl_queue_behind(ut_txv_ctx* ctx, uint64_t frames, uint64_t pads);
/* one stats dump: the log lines that hold needle */
int ut_txv_stat_lines_with(ut_txv_ctx* ctx, const char* needle);
void ut_txv_set_stat_link_down_drops(ut_txv_ctx* ctx, int pkts);
void ut_txv_set_stat_port_frames(ut_txv_ctx* ctx, uint64_t frames);
/* sch->allow_sleep of the session's mgr's scheduler */
void ut_txv_set_sch_allow_sleep(ut_txv_ctx* ctx, bool allow_sleep);
/* other's session in slot 1 of ctx's mgr, so the stats dump judges both; NULL removes it
 */
void ut_txv_set_mgr_neighbour(ut_txv_ctx* ctx, ut_txv_ctx* other);
/* ERR lines of the last ut_txv_run_sessions_stat() call */
int ut_txv_stat_err_lines(void);
/* the avg_ns_per_loop of the session's mgr's scheduler */
void ut_txv_set_sch_avg_loop_ns(ut_txv_ctx* ctx, uint64_t ns);
/* the shortest lead the session's builder measured since the stats took it */
void ut_txv_set_lead_ns(ut_txv_ctx* ctx, int64_t lead_ns);
/* epochs the session dropped as its app gave a frame late */
void ut_txv_add_epoch_drop(ut_txv_ctx* ctx, uint64_t epochs);
int64_t ut_txv_lead_ns(ut_txv_ctx* ctx);
long double ut_txv_pacing_frame_time(const ut_txv_ctx* ctx);
int ut_txv_total_pkts(const ut_txv_ctx* ctx);
unsigned int ut_txv_bulk(const ut_txv_ctx* ctx);
uint64_t ut_txv_stat_snapshot_port_frames(const ut_txv_ctx* ctx);

/* tv_pkts_capable_chain() of a one-port frame-level session, with RTCP or not: whether
 * zero copy keeps a frame buffer free with nb_tx_desc descriptors per TX queue, deep at
 * MT_DEV_TX_DESC_DEEP */
bool ut_txv_pkts_capable_chain(ut_txv_ctx* ctx, uint16_t nb_tx_desc, int total_pkts,
                               uint16_t frames_cnt, bool rtcp);

/* tv_mempool_init() of a one-port frame-level RTCP session, deep at MT_DEV_TX_DESC_DEEP:
 * the mbufs of its header and payload pools, which then are freed again */
int ut_txv_rtcp_mempool_sizes(ut_txv_ctx* ctx, uint16_t nb_tx_desc,
                              uint16_t rtcp_buffer_size, unsigned int* hdr_size,
                              unsigned int* chain_size);
/* the same session's header pool, then the ring tv_init_rtcp() asks mt_rtcp for, and the
 * header pool a TX recovery's tv_mempool_init() then makes */
int ut_txv_rtcp_recovery_mempool_sizes(ut_txv_ctx* ctx, uint16_t nb_tx_desc,
                                       uint16_t rtcp_buffer_size, unsigned int* hdr_size,
                                       uint16_t* rtcp_ring,
                                       unsigned int* recovery_hdr_size);

/* tv_queue_fatal_error() of a session on num_port legs, leg i on physical port i,
 * each on a queue entry of its own; mt_txq_get() swaps it for the leg's other one. The
 * session pools are the port's tx mono pool, so recovery replaces them without DPDK. Its
 * one frame is still referenced by pkts on their way. */
int ut_txv_recovery_setup(ut_txv_ctx* ctx, int num_port);
int ut_txv_recovery_frame_refcnt(const ut_txv_ctx* ctx);
/* the session ended unrecoverable */
bool ut_txv_recovery_session_dead(const ut_txv_ctx* ctx);
/* the ST_EVENT_FATAL_ERROR and ST_EVENT_RECOVERY_ERROR notify_event got */
int ut_txv_recovery_fatal_events(const ut_txv_ctx* ctx);
int ut_txv_recovery_recovered_events(const ut_txv_ctx* ctx);
/* the bytes/s programmed on leg's first queue, 0 for none */
void ut_txv_recovery_set_queue_bps(ut_txv_ctx* ctx, int leg, uint64_t bps);
/* the bytes/s a previous user left on leg's other queue, which mt_txq_get() keeps when
 * asked for none */
void ut_txv_recovery_set_left_bps(ut_txv_ctx* ctx, int leg, uint64_t bps);
/* leg runs TSC on an RL port: after a training fallback, an ST22 frame leg, or the 2022-7
 * partner of either */
void ut_txv_recovery_set_tsc_on_rl_port(ut_txv_ctx* ctx, int leg);
/* the bytes/s on leg's queue now, 0 for none */
uint64_t ut_txv_recovery_queue_bps(const ut_txv_ctx* ctx, int leg);
/* the bytes/s of the last mt_txq_get() */
uint64_t ut_txv_txq_get_bps(const ut_txv_ctx* ctx);
/* what mt_txq_recovery_flush() of a queue of leg returns, 0 unless set */
void ut_txv_recovery_set_flush_ret(ut_txv_ctx* ctx, int leg, int ret);
/* tv_queue_fatal_error() of leg */
int ut_txv_recover(ut_txv_ctx* ctx, int leg);
/* the pre-arm's kept-back last burst of leg, and the drain end of its pads */
void ut_txv_set_rl_tail(ut_txv_ctx* ctx, int leg, bool tail, long double drained);
bool ut_txv_rl_tail(const ut_txv_ctx* ctx, int leg, long double* drained);
/* warnings the recoveries logged */
int ut_txv_recovery_warns(const ut_txv_ctx* ctx);
/* mt_txq_recovery_flush() calls on the queues of leg */
int ut_txv_recovery_flushes(const ut_txv_ctx* ctx, int leg);
/* mt_txq_flush() calls on the leg, which may fall back to the per-pad loop */
int ut_txv_recovery_fallback_flushes(const ut_txv_ctx* ctx, int leg);
int ut_txv_recovery_done_cleanups(const ut_txv_ctx* ctx, int leg);
/* After ut_txv_recovery_setup(): the session owns its header pools, as tv_mempool_init()
 * makes them on ports of 256 TX descriptors, and the recovery has to replace them. */
int ut_txv_recovery_own_pools(ut_txv_ctx* ctx);
/* one mbuf of each header pool the session has now, as the dead queue keeps it */
int ut_txv_recovery_hold_mbufs(ut_txv_ctx* ctx);
void ut_txv_recovery_release_mbufs(ut_txv_ctx* ctx);
/* the header pool of leg P that ut_txv_recovery_own_pools() made still exists */
bool ut_txv_recovery_first_pool_alive(const ut_txv_ctx* ctx);
/* the session has a header pool on leg P, and it is not the first one */
bool ut_txv_recovery_pool_replaced(const ut_txv_ctx* ctx);
/* each leg has a header pool */
bool ut_txv_recovery_pools_set(const ut_txv_ctx* ctx);
/* the header pools a pool create of the recoveries saw NULL, as the app thread can */
int ut_txv_recovery_null_pools(const ut_txv_ctx* ctx);
/* pools freed while still published in the session's live mempool pointers */
int ut_txv_recovery_live_pool_frees(const ut_txv_ctx* ctx);
/* the chain mbufs of dead queues that sh_cur of the frame counts, and the other sh_info
 * the dead queues of earlier recoveries hold, with chain mbufs */
void ut_txv_recovery_set_sh_info(ut_txv_ctx* ctx, uint16_t cur, int others);
/* only the last pkt of the frame counts on it (tv_tx_direct_chain()) */
void ut_txv_recovery_set_direct_chain(ut_txv_ctx* ctx);
/* the count of sh_cur of the frame */
uint16_t ut_txv_recovery_sh_cur_count(const ut_txv_ctx* ctx);
/* the frame counts its chain mbufs on another sh_info now */
bool ut_txv_recovery_frame_retired(const ut_txv_ctx* ctx);
/* the sh_info of a frame */
int ut_txv_frame_sh_info_max(void);
/* mt_txq_get() calls of the session */
int ut_txv_recovery_txq_gets(const ut_txv_ctx* ctx);
/* the nth pool create from now fails */
void ut_txv_recovery_fail_create(ut_txv_ctx* ctx, int nth);
/* The recovery gets no new TX queue, as when the NIC refuses its rl rate. */
void ut_txv_recovery_fail_txq_get(ut_txv_ctx* ctx);
/* marks the recovery frame ST_FT_FLAG_EXT and link_held; notify_frame_done records its
 * refcnt, addr, done_addr, link_held and re-arms it via st20_tx_set_ext_frame() */
void ut_txv_recovery_set_ext_frame(ut_txv_ctx* ctx, void* buf, void* rearm_buf);
void ut_txv_recovery_set_link_held(ut_txv_ctx* ctx, uint8_t link_pins);
void ut_txv_link_release_held(ut_txv_ctx* ctx);
uint8_t ut_txv_recovery_link_pins(const ut_txv_ctx* ctx);
bool ut_txv_recovery_link_held(const ut_txv_ctx* ctx);
int ut_txv_recovery_done_refcnt(const ut_txv_ctx* ctx);
void* ut_txv_recovery_done_addr(const ut_txv_ctx* ctx);
void* ut_txv_recovery_done_saved_addr(const ut_txv_ctx* ctx);
bool ut_txv_recovery_done_link_held(const ut_txv_ctx* ctx);
/* runs video_trs_tasklet_handler() twice on the recovery session with the given pending
 * flags and a counting pacing callback; returns pacing callback calls */
int ut_txv_recovery_run_transmitter(ut_txv_ctx* ctx, bool pending_p, bool pending_r);

/* ── builder and transmitter over modeled NIC rings ───────────────────── */
enum {
  UT_TXV_PIPE_HOLD_MAX = 1024,
  UT_TXV_PIPE_CHAIN = MTL_SESSION_PORT_MAX,
  UT_TXV_PIPE_COPY, /* the chain copies of the line-crossing pkts of a padded frame */
  UT_TXV_PIPE_RS_THRESH = 32,
};
/* A frame-level BPM 4:2:2 10-bit 59.94p session on num_port legs, leg i on port i whose
 * TX queue is a common/ut_tx_ring.h ring of nb_tx_desc[i] (UT_TXV_PIPE_RS_THRESH, the
 * PMD's free_thresh), hung or draining a descriptor each wire_ns. The production builder
 * (tvs_tasklet_handler()) and TSC or PTP transmitter run on the mock clock; the app hands
 * the frames over in turn. */
struct ut_txv_pipe_case {
  uint32_t width;
  uint32_t height;
  uint16_t frames_cnt;
  int num_port;
  bool copy;
  /* bytes after each line of the frame buffer, which the line-crossing pkts copy around
   */
  uint32_t linesize_pad;
  uint16_t nb_tx_desc[MTL_SESSION_PORT_MAX];
  int ring_mode; /* enum ut_txr_mode */
  uint16_t free_thresh;
  bool hung[MTL_SESSION_PORT_MAX];
  /* exact header pool of each leg, chain and copy pool; tv_mempool_init()'s when 0 */
  unsigned int hdr_pool[MTL_SESSION_PORT_MAX];
  unsigned int chain_pool;
  unsigned int copy_pool;
  /* mbufs taken out of each exact pool first, as other lcores' caches keep them */
  unsigned int hold;
  /* the app set nb_tx_desc: no port is deep; else MT_DEV_TX_DESC_DEEP is */
  bool user_nb_tx_desc;
  bool iavf; /* the ports are iavf VFs, else of the default driver */
  bool igc;  /* the ports are igc (direct chain, non-unsafe cleanup) */
  bool ext;  /* ST20_TX_FLAG_EXT_FRAME: the app gives a buffer of its own a frame */
  /* the time a ring takes for a descriptor, 1 ns when 0 */
  uint64_t wire_ns;
  /* the app fills its frames in turn and waits for the next one, as RxTxApp; else it
   * takes any free frame */
  bool in_order;
  bool reclaim; /* the session reclaims its zero-copy frames (tv_frames_out()) */
  /* the done cleanup of each ring returns -ENOTSUP, as a vector TX path */
  bool cleanup_enotsup;
  bool ptp;            /* the PTP transmitter, else the TSC one */
  bool tsn;            /* the TSN launch-time transmitter */
  bool shared_txq;     /* MTL_FLAG_SHARED_TX_QUEUE enabled on the instance */
  bool zero_rs_thresh; /* dev_info.default_txconf.tx_rs_thresh left at 0 */
};
int ut_txv_pipe_setup(ut_txv_ctx* ctx, const struct ut_txv_pipe_case* c);
/* the leg's ring completes no descriptor posted from now on */
void ut_txv_pipe_hang(ut_txv_ctx* ctx, int leg);
/* Stops at the first frame still referenced, failed pkt alloc or refused burst. The
 * transmitter runs each pending TX queue recovery: the leg gets a new ring, and the old
 * one keeps what it holds. */
void ut_txv_pipe_run(ut_txv_ctx* ctx, uint64_t duration_ns, uint64_t step_ns);
/* -EBUSY if a pool still had mbufs out once the rings and inflights were freed */
int ut_txv_pipe_teardown(ut_txv_ctx* ctx);
/* The link of leg goes down: its ring completes nothing posted from now on, and the run
 * goes on past refused bursts. Up: the ring sends what it holds from the mock time at
 * the wire rate. The link flag follows ut_txv_pipe_set_flag_delay() later. */
void ut_txv_pipe_set_link(ut_txv_ctx* ctx, int leg, bool up);
/* the link of leg is up, but its ring never completes a descriptor again, as an E610
 * ring that held pkts when it lost the link */
void ut_txv_pipe_set_link_up_dead(ut_txv_ctx* ctx, int leg);
/* from the link change to the flag; 0, the default, for MT_ADMIN_LINK_POLL_US */
void ut_txv_pipe_set_flag_delay(ut_txv_ctx* ctx, uint64_t ns);
/* what each leg's ring took from now: the pkts, and the most a pkt left the wire after
 * its place on the frame grid, its ptp stamp; a pkt of a hung ring is not judged */
void ut_txv_pipe_mark(ut_txv_ctx* ctx);
uint64_t ut_txv_pipe_accepted(const ut_txv_ctx* ctx, int leg);
int64_t ut_txv_pipe_max_late_ns(const ut_txv_ctx* ctx, int leg);
/* the destination MAC of the last pkt the leg's ring took */
void ut_txv_pipe_last_dmac(const ut_txv_ctx* ctx, int leg, uint8_t mac[6]);
/* from now and each mark on, the pkts the leg's ring took to another destination IP */
void ut_txv_pipe_expect_dip(ut_txv_ctx* ctx, int leg, uint32_t dip);
uint64_t ut_txv_pipe_to_other_dip(const ut_txv_ctx* ctx, int leg);
/* the index in its frame of the first pkt the leg's ring took since the mark */
uint32_t ut_txv_pipe_first_idx(const ut_txv_ctx* ctx, int leg);
/* the destination IP of the last pkt the leg's ring took, host order */
uint32_t ut_txv_pipe_last_dip(const ut_txv_ctx* ctx, int leg);
/* the RTP sequence breaks of the pkts the leg's ring took since the mark */
int ut_txv_pipe_seq_breaks(const ut_txv_ctx* ctx, int leg);
/* runs until the session ring of leg holds a packet 0 still to leave, at most max_ns:
 * false if it never did */
bool ut_txv_pipe_run_to_queued_frame_start(ut_txv_ctx* ctx, int leg, uint64_t max_ns,
                                           uint64_t step_ns);
/* the mt_txq_flush() calls on the leg's live ring, and those with a NULL queue or pad,
 * which mt_txq_flush() reads */
int ut_txv_pipe_flushes(const ut_txv_ctx* ctx, int leg);
int ut_txv_pipe_null_flushes(const ut_txv_ctx* ctx);
/* the session has no queue on leg, as after a failed recovery, or no NORMAL pad */
void ut_txv_pipe_hide(ut_txv_ctx* ctx, int leg, bool queue, bool pad);
/* the slots of the leg's ring whose data is in a frame of the session, and the sh_info
 * of the frames a link pin holds */
int ut_txv_pipe_ring_holds_frames(const ut_txv_ctx* ctx, int leg);
int ut_txv_pipe_pinned_frames(const ut_txv_ctx* ctx);
/* stat_pkts_link_down_drop of the session */
uint64_t ut_txv_pipe_link_down_drops(const ut_txv_ctx* ctx);
/* the handles of the pipe session; each port is at 192.168.0.1/24 without a gateway,
 * so a group resolves and a WAN address fails */
st20_tx_handle ut_txv_pipe_handle(ut_txv_ctx* ctx);
st22_tx_handle ut_txv_pipe_handle22(ut_txv_ctx* ctx);
enum ut_txv_dest_api {
  UT_TXV_DEST_ST20,
  UT_TXV_DEST_ST22,
  UT_TXV_DEST_ST20P, /* handle: an st20p_tx_handle on ut_txv_pipe_handle() */
  UT_TXV_DEST_ST22P, /* handle: an st22p_tx_handle on ut_txv_pipe_handle22() */
};
/* *_tx_update_destination() on the pipe session, between two runs; its flush frees
 * what the leg's ring holds */
int ut_txv_pipe_update_dest_via(ut_txv_ctx* ctx, enum ut_txv_dest_api api, void* handle,
                                struct st_tx_dest_info* dst);
int ut_txv_pipe_update_dest(ut_txv_ctx* ctx, struct st_tx_dest_info* dst);
/* In the update calls from now, the ARP lookup of dip takes wait_ns, through which the
 * pipe runs on in steps of step_ns, then gives a unicast MAC (reply) or fails as at its
 * timeout. */
void ut_txv_pipe_arp_wait(ut_txv_ctx* ctx, const uint8_t dip[MTL_IP_ADDR_LEN],
                          uint64_t wait_ns, uint64_t step_ns, bool reply);
/* then: a ut_txv_pipe_update_dest() made once at the end of the next such wait, if the
 * session lock is free */
void ut_txv_pipe_arp_wait_then(ut_txv_ctx* ctx, const struct st_tx_dest_info* then);
/* In the update calls from now, each flush of a leg takes wait_ns, through which the
 * pipe runs on in steps of step_ns; as it starts, the link flag of each leg in link_down
 * goes down after the flag delay, its ring still sending, and each leg in recovery asks
 * for a queue recovery (bit masks). */
void ut_txv_pipe_flush_wait(ut_txv_ctx* ctx, uint64_t wait_ns, uint64_t step_ns,
                            uint8_t link_down, uint8_t recovery);
/* the flushes that ran with the session lock held, and without dst_mutex held */
int ut_txv_pipe_locked_flushes(const ut_txv_ctx* ctx);
int ut_txv_pipe_unserialized_flushes(const ut_txv_ctx* ctx);
/* the NIC calls but the flush on the queue of leg while its flush ran */
int ut_txv_pipe_flush_touches(const ut_txv_ctx* ctx, int leg);
/* ut_txv_pipe_run() visits the session as the transmitter tasklet does
 * (video_trs_session_visit()), with its queue recovery, instead of the harness loop */
void ut_txv_pipe_set_real_visit(ut_txv_ctx* ctx, bool real);
/* the TX queue recovery of leg on the pipe session now, before the next builder visit */
int ut_txv_pipe_recover(ut_txv_ctx* ctx, int leg);
/* the mt_txq_fatal_error() calls on the queue of leg, one a recovery */
int ut_txv_pipe_queue_fatals(const ut_txv_ctx* ctx, int leg);
/* the next flush of a leg leaves the session out of its scheduler slot, as a migration
 * that moves it, until the next mt_sleep_us(); the sleeps that ended one */
void ut_txv_pipe_flush_migrates(ut_txv_ctx* ctx);
int ut_txv_pipe_migration_sleeps(const ut_txv_ctx* ctx);
/* the next burst on the queue of leg takes no pkt, as a TX queue that other sessions
 * share and filled; the run goes on past it. The bursts it refused so. */
void ut_txv_pipe_refuse_burst(ut_txv_ctx* ctx, int leg);
int ut_txv_pipe_refused_bursts(const ut_txv_ctx* ctx, int leg);
/* frames are held over a link resync, see tv_link_drain() */
bool ut_txv_pipe_link_drain(const ut_txv_ctx* ctx);
/* the legs that took a link down the builder has not resynced yet */
uint8_t ut_txv_pipe_link_resync(const ut_txv_ctx* ctx);
/* the packet 0 time from which leg sends again after its link up, 0 for none */
uint64_t ut_txv_pipe_link_resume_tsc(const ut_txv_ctx* ctx, int leg);
/* tv_frames_free(), as a session free does with its rings still there: true when it
 * freed the frames array */
bool ut_txv_pipe_free_frames(ut_txv_ctx* ctx);
/* the frame and hw steps of tv_uinit() on a ring that fails flush with -EBUSY: returns
 * the live ring slots pointing into frame buffers that were freed; *kept: st20_frames
 * array stayed; *fatal_marked: mt_txq_fatal_error() was called on leg */
int ut_txv_pipe_uinit_ring_holds_freed(ut_txv_ctx* ctx, int leg, bool* kept,
                                       bool* fatal_marked);
/* the TX queue recoveries the transmitter ran, and the ST_EVENT_FATAL_ERROR events */
int ut_txv_pipe_recoveries(const ut_txv_ctx* ctx);
int ut_txv_pipe_fatal_events(const ut_txv_ctx* ctx);
/* mt_txq_done_cleanup() calls on leg during the pipe run */
int ut_txv_pipe_done_cleanups(const ut_txv_ctx* ctx, int leg);
/* tx_link_release_tsc and mock time of the pipe session */
uint64_t ut_txv_pipe_link_release_tsc(const ut_txv_ctx* ctx);
uint64_t ut_txv_pipe_now_ns(const ut_txv_ctx* ctx);
/* only the last pkt of a frame holds it (tv_tx_direct_chain()) */
bool ut_txv_pipe_direct_chain(const ut_txv_ctx* ctx);
/* the frame dones while a ring still held a pkt whose data is in that frame */
int ut_txv_pipe_done_while_held(const ut_txv_ctx* ctx);
/* the frame dones inside ut_txv_pipe_update_dest_via(), on the thread of the app: not
 * those of the pipe a flush runs through */
int ut_txv_pipe_done_in_update(const ut_txv_ctx* ctx);
/* the ones of them while that pkt was still to leave the wire */
int ut_txv_pipe_done_while_unsent(const ut_txv_ctx* ctx);
/* the ones of them on a leg whose link is up */
int ut_txv_pipe_done_while_up_unsent(const ut_txv_ctx* ctx);
/* the dones of the frame the builder still builds, and of a frame the app had back */
int ut_txv_pipe_done_while_built(const ut_txv_ctx* ctx);
int ut_txv_pipe_done_twice(const ut_txv_ctx* ctx);
/* frame starts on an epoch not after the one of the frame before, and frame starts whose
 * packet 0 time was past */
int ut_txv_pipe_epoch_repeats(const ut_txv_ctx* ctx);
int ut_txv_pipe_late_starts(const ut_txv_ctx* ctx);
/* pkts 0 the leg's ring took whose RTP timestamp is not after the one before */
int ut_txv_pipe_rtp_repeats(const ut_txv_ctx* ctx, int leg);
/* the app has no frame to give */
void ut_txv_pipe_set_app_busy(ut_txv_ctx* ctx, bool busy);
/* ST20_TX_FLAG_USER_PACING: each next frame starts ago_ns before the app gives it; 0 for
 * no user pacing */
void ut_txv_pipe_set_app_start_ago(ut_txv_ctx* ctx, uint64_t ago_ns);
/* the ring of leg frees each pkt it holds, as an E610 ring a while after the link loss;
 * the link flag stays */
void ut_txv_pipe_free_ring(ut_txv_ctx* ctx, int leg);
/* dead queues of earlier recoveries hold each sh_info of each frame but sh_cur, until
 * the teardown */
void ut_txv_pipe_hold_sh_info(ut_txv_ctx* ctx);
/* runs the pipe step by step until the builder takes its next frame: the mock time
 * then, and pacing.tsc_time_frame_start, its packet 0 target */
uint64_t ut_txv_pipe_run_to_next_frame(ut_txv_ctx* ctx, uint64_t step_ns,
                                       uint64_t* pkt0_tsc);
/* the descriptors the leg's ring still held when its link came up */
uint16_t ut_txv_pipe_stale_at_up(const ut_txv_ctx* ctx, int leg);
/* the run step the app handed over a frame still referenced, a pkt alloc first failed,
 * and a NIC ring first refused a pkt; 0 for none */
uint64_t ut_txv_pipe_first_frame_busy(const ut_txv_ctx* ctx);
uint64_t ut_txv_pipe_first_alloc_fail(const ut_txv_ctx* ctx);
uint64_t ut_txv_pipe_first_burst_fail(const ut_txv_ctx* ctx);
/* the mbufs of a leg's header pool, UT_TXV_PIPE_CHAIN or UT_TXV_PIPE_COPY */
unsigned int ut_txv_pipe_pool_size(const ut_txv_ctx* ctx, int pool);
/* tv_mempool_n(): the mbufs tv_mempool_init() asks for the leg's header pool */
unsigned int ut_txv_pipe_mempool_n(ut_txv_ctx* ctx, int leg);
/* the same, were the leg paced by RL */
unsigned int ut_txv_pipe_rl_mempool_n(ut_txv_ctx* ctx, int leg);
/* MTL_FLAG_TX_VIDEO_MIGRATE in the instance's init flags */
void ut_txv_set_tx_video_migrate(ut_txv_ctx* ctx, bool enable);
/* tv_copy_mempool_n(): the copies a padded frame asks for beside a chain pool of chain_n
 */
unsigned int ut_txv_pipe_copy_mempool_n(ut_txv_ctx* ctx, unsigned int chain_n);
/* the pkt payload, the bytes of a line, the frame bytes and pkts of the session */
void ut_txv_pipe_geometry(const ut_txv_ctx* ctx, uint32_t* pkt_len, uint32_t* line_bytes,
                          uint32_t* frame_size, int* total_pkts);
uint64_t ut_txv_pipe_frames_asked(const ut_txv_ctx* ctx);
int ut_txv_pipe_total_pkts(const ut_txv_ctx* ctx);

/* tv_ops_check() / tv_st22_ops_check() on a one-port RTP-level ops that is valid but
 * for rtp_pkt_size. */
int ut_txv_rtp_ops_check(bool st22, uint16_t rtp_pkt_size);
/* tv_ops_check() / tv_st22_ops_check() on valid two-port RTP-level ops with the IPs of
 * `dst`. */
int ut_txv_ops_check_dest(bool st22, const struct st_tx_dest_info* dst);
/* tv_init_ports() of a two-port session whose legs use the MTL ports named port_p and
 * port_r, of an instance with the ports "ut_txv_p0" and "ut_txv_p1". */
int ut_txv_init_ports(ut_txv_ctx* ctx, const char* port_p, const char* port_r);
/* st20_tx_put_mbuf() / st22_tx_put_mbuf() of a len-byte packet on a no-chain RTP-level
 * session created with rtp_pkt_size. *freed: the call gave the mbuf back to its pool.
 * *queued_len: data_len of the mbuf it queued for the builder, 0 if none. */
int ut_txv_put_mbuf(ut_txv_ctx* ctx, bool st22, uint16_t rtp_pkt_size, uint16_t len,
                    bool* freed, uint16_t* queued_len);

/* ── direct chain: payloads point into the frame, its last pkt holds it ─── */
enum ut_txv_drv {
  UT_TXV_DRV_IAVF, /* the default */
  UT_TXV_DRV_ICE,
  UT_TXV_DRV_IGC,
  UT_TXV_DRV_I40E,
  UT_TXV_DRV_MLX5,
  UT_TXV_DRV_DEFAULT, /* the entry of a driver MTL does not know */
};
/* what tv_tx_direct_chain() rules on; all zero is a direct frame-level session */
struct ut_txv_direct_chain_case {
  bool no_chain;
  bool slice_level;
  bool rtp_level;
  bool rtcp;
  bool mono_pool;
  bool iova_pa;
  bool shared_txq;
  enum ut_txv_drv drv[2]; /* of port P and R */
};
/* tv_tx_direct_chain() of a session on two ports */
bool ut_txv_tx_direct_chain(ut_txv_ctx* ctx, const struct ut_txv_direct_chain_case* c);
/* tv_attach() of a 1080p BPM frame session on an iavf VF, with MTL_FLAG_TX_MONO_POOL or
 * not, up to its TX queue request, which fails. Outputs the s->tx_direct_chain it set */
int ut_txv_attach_direct_chain(ut_txv_ctx* ctx, bool mono_pool, bool* direct);
/* tv_attach() of the same session with ops->tx_hang_detect_ms, up to its TX queue
 * request, which fails. Returns the s->tx_hang_detect_time_thresh it set */
uint64_t ut_txv_attach_hang_thresh(ut_txv_ctx* ctx, uint32_t tx_hang_detect_ms);
/* The sessions st20_tx_create() and st22_tx_create() attach, by format and level. */
enum ut_txv_attach_kind {
  UT_TXV_ATTACH_ST20_FRAME,
  UT_TXV_ATTACH_ST20_SLICE,
  UT_TXV_ATTACH_ST20_RTP,
  UT_TXV_ATTACH_ST22_FRAME,
  UT_TXV_ATTACH_ST22_RTP,
};
/* The burst variant a session runs, s->build_burst. */
enum ut_txv_burst_kind {
  UT_TXV_BURST_NONE,
  UT_TXV_BURST_ST20,
  UT_TXV_BURST_ST22,
  UT_TXV_BURST_RTP,
  UT_TXV_BURST_OTHER,
};
struct ut_txv_attach_out {
  int ret;                      /* tv_attach()'s */
  bool txq_requested;           /* it got as far as its TX queue request */
  enum ut_txv_burst_kind burst; /* the variant it selected */
};
/* tv_attach() of a one-port 1080p session of kind on an iavf port, which stops at the TX
 * queue request the harness refuses. Returns < 0 on setup failure. */
int ut_txv_attach_select(ut_txv_ctx* ctx, enum ut_txv_attach_kind kind,
                         struct ut_txv_attach_out* out);
/* For ut_txv_attach_select(): the user's pacing, port P's tx_queues_cnt and the
 * deprecated tx_sessions_cnt_max, as mtl_init() takes them, and the pacing
 * mt_dev_if_init() gave P. */
void ut_txv_set_attach_pacing(ut_txv_ctx* ctx, enum ut_txv_pacing_way user,
                              uint16_t tx_queues_cnt, uint16_t tx_sessions_cnt_max,
                              enum ut_txv_pacing_way port);
/* Sets user_para.pacing for ut_txv_init_rl_pacing() (AUTO by default). */
void ut_txv_set_user_pacing_way(ut_txv_ctx* ctx, enum ut_txv_pacing_way user);
/* Returns s->pacing_way[leg] after pacing init. */
enum ut_txv_pacing_way ut_txv_session_pacing_way(const ut_txv_ctx* ctx, int leg);
/* Runs tv_attach() for a 2-port (2022-7) ST20 frame session with port_p and port_r
 * pacing ways and 1 TX queue requested on each port. */
int ut_txv_attach_select_redundant(ut_txv_ctx* ctx, enum ut_txv_pacing_way port_p,
                                   enum ut_txv_pacing_way port_r,
                                   struct ut_txv_attach_out* out);
struct ut_txv_fault_case {
  enum ut_txv_attach_kind kind; /* ST20_FRAME, ST20_RTP or ST22_FRAME */
  int num_port;
  bool rtcp;
  bool rl;          /* RL pacing, which takes the trim pads */
  bool line_pad;    /* a padded line, which takes the copy pool */
  bool train_fails; /* with rl: trains, and the training times out */
};
struct ut_res_count;
/* tv_attach() of a new 1080p session of c on iavf ports, with its fail_at-th fallible
 * call failing (0: none), then tv_detach() if it attached. Returns tv_attach()'s; count
 * has what the seams saw */
int ut_txv_attach_fault(ut_txv_ctx* ctx, const struct ut_txv_fault_case* c, int fail_at,
                        struct ut_res_count* count);
/* tv_attach() of a 1920-wide 59.94 BPM session on iavf ports, its pacing way the port's,
 * up to its TX queue request, which fails. Returns the bulk it chose */
struct ut_txv_bulk_case {
  bool spr_tuning; /* impl->spr_tuning */
  bool slice_level;
  bool rtp_level;
  bool st22;
  int num_port;
  enum ut_txv_pacing_way way[2]; /* of port P and R */
  bool disable_bulk;
  bool deep;       /* MT_DEV_TX_DESC_DEEP ports */
  uint32_t height; /* 1080 when 0 */
};
unsigned int ut_txv_attach_bulk(ut_txv_ctx* ctx, const struct ut_txv_bulk_case* c);
/* the n of the first pool tv_mempool_init() asked for: port P's header pool */
unsigned int ut_txv_first_pool_n(const ut_txv_ctx* ctx);
/* ut_txv_init_rl_pacing() of a one-port 1080p59.94 frame-level session, pre-trained, or
 * with its training failing when train_fails */
int ut_txv_init_rl_pacing_bulk(ut_txv_ctx* ctx, bool spr_tuning, bool train_fails);
/* the TX video slots taken, quota (Mb/s) and refs of a scheduler */
struct ut_txv_sch_load {
  int sessions;
  int quota_mbs;
  int refs;
};
/* the load of schedulers 0..3 after the creates and after the puts */
struct ut_txv_sch_pack {
  int limit_mbs; /* of a scheduler */
  int session_quota_mbs;
  struct ut_txv_sch_load created[4];
  struct ut_txv_sch_load put[4];
};
/* sessions creates of 640x480p59.94 frame sessions on one socket at the default quota,
 * each on the scheduler tv_sch_get() picks and a TX video slot of it, then all put back;
 * returns the creates that found none, < 0 on an error */
int ut_txv_sch_pack_480p59(int sessions, struct ut_txv_sch_pack* r);
/* st20_tx_create() / st22_tx_create() of a 1080p59.94 frame-level session once ST20
 * sessions hold every TX video slot of scheduler 0, its attach failing at the TX queue
 * request: the scheduler the attach ran on, -1 for none; fills load[0..nb) after it */
int ut_txv_st20_create_sch(struct ut_txv_sch_load* load, int nb);
int ut_txv_st22_create_sch(struct ut_txv_sch_load* load, int nb);
/* the payload segment of a pkt the pipe session built, against frame 0 */
struct ut_txv_payload {
  bool extbuf; /* attached to the frame's sh_cur */
  bool copy;   /* from the copy pool of a padded frame */
  uint64_t addr_off;
  uint64_t iova_off;
  uint32_t len;
};
enum { UT_TXV_PIPE_BUILT_MAX = 64 };
/* the builder alone builds frame 0 until leg P kept pkts of it or it is built; every leg
 * keeps its pkts in build order, dummies freed. Returns the pkts leg P kept, < 0 past
 * UT_TXV_PIPE_BUILT_MAX */
int ut_txv_pipe_build(ut_txv_ctx* ctx, int pkts);
void ut_txv_pipe_payload(const ut_txv_ctx* ctx, int idx, struct ut_txv_payload* payload);
/* frees the next n pkts the leg kept, in build order */
void ut_txv_pipe_free_built(ut_txv_ctx* ctx, int leg, int n);
/* frees the last pkt the leg kept, ahead of the others */
void ut_txv_pipe_free_last_built(ut_txv_ctx* ctx, int leg);
/* what mt_txq_flush() of the leg returns; below 0 its queue keeps what it holds */
void ut_txv_pipe_set_flush_ret(ut_txv_ctx* ctx, int leg, int ret);
/* tv_uinit() with the kept pkts in their leg's TX queue, but each leg's last back in its
 * builder ring unsent; mt_txq_flush() frees what a queue holds */
int ut_txv_pipe_stop_last_pkt_unsent(ut_txv_ctx* ctx);
/* the recovery session as a direct chain on iavf legs with pools of its own, whose
 * frame's last pkt failed to burst on every leg, its payload the frame's only extbuf ref;
 * the earlier pkts are in the queues */
int ut_txv_recovery_set_last_pkt_unsent(ut_txv_ctx* ctx);
/* notify_frame_done calls when the leg's first mt_txq_flush() or mt_txq_recovery_flush()
 * started, -1 for none */
int ut_txv_done_at_flush(const ut_txv_ctx* ctx, int leg);
/* st_tx_video_pacing_sync() on trs and warm_pkts: the cached warm-up, near-lead and
 * tx * trs (tx 0..ST_TX_VIDEO_MAX_BULK) ns */
void ut_txv_check_cached_pacing(long double trs, uint32_t warm_pkts, uint64_t* out_warm,
                                uint64_t* out_near, uint64_t out_tx[17]);

/* ── admin thread ─────────────────────────────────────────────────────── */
/* the handle a video session's create stores, last */
enum ut_admin_handle {
  UT_ADMIN_NO_HANDLE,
  UT_ADMIN_ST20_HANDLE,
  UT_ADMIN_ST22_HANDLE,
};
/* admin_tx_video_migrate(), or admin_rx_video_migrate() when rx, over a started
 * scheduler 0 holding one CPU-busy video session with that handle. Sets *picked to
 * whether it took the session as the one to move; returns its result, -EEXIST if it
 * moved it. */
int ut_admin_video_migrate_busy(bool rx, enum ut_admin_handle handle, bool* picked);
/* The same of a session holding 1 of a scheduler 0 total of 2, which a free and a create
 * replace in its slot while the admin picks scheduler 1 to move it to: by another
 * session, or by one at the same address without its handle yet, of another quota, or,
 * RX only, with ST20_RX_FLAG_DISABLE_MIGRATE. */
enum ut_admin_replace {
  UT_ADMIN_REPLACE_OTHER,
  UT_ADMIN_REPLACE_NO_HANDLE,
  UT_ADMIN_REPLACE_OTHER_QUOTA,
  UT_ADMIN_REPLACE_NO_MIGRATE,
};
struct ut_admin_replaced {
  int ret;
  bool migrated;
  bool slot_kept; /* scheduler 0's slot still holds the new session */
  bool moved;     /* scheduler 1 got a session */
  int to_quota_mbs;
};
int ut_admin_video_migrate_replaced(bool rx, enum ut_admin_replace how,
                                    struct ut_admin_replaced* r);
/* The admin thread of a new instance, started after its wake signal came: the link polls
 * it ran by timeout_ms. */
int ut_admin_polls_after_early_wake(int timeout_ms);
/* Calls mt_admin_uinit() while rte_eal_alarm_cancel() returns -EINPROGRESS for the first
 * einprogress_count calls; returns the total cancel calls made. */
int ut_admin_uinit_alarm_cancel_calls(int einprogress_count);
/* admin_tx_video_migrate() of a busy 1080p59 session off scheduler 0, which holds the
 * quota of one more; scheduler 1 has the quota but no free TX video slot, the others are
 * free unless no_free_sch */
struct ut_admin_migrate {
  int ret;
  bool migrated;
  int sch; /* the session's after */
  int session_quota_mbs;
  struct ut_txv_sch_load load[3]; /* of schedulers 0..2 after */
};
int ut_admin_tx_video_migrate(bool no_free_sch, struct ut_admin_migrate* r);

/* ── build oracle ──────────────────────────────────────────────────────── */
/* Runs one frame of the production builder tasklet, tvs_tasklet_handler(), with the
 * pkts it builds collected from the leg rings instead of sent. */
enum ut_txv_oracle_kind {
  UT_TXV_ORACLE_FRAME, /* tv_build_st20_burst(): st20 frame level */
  UT_TXV_ORACLE_RTP,   /* tv_build_rtp_burst(): app pkts of an RTP-level frame */
  UT_TXV_ORACLE_ST22,  /* tv_build_st22_burst(): a codestream of st22 frame level */
};

struct ut_txv_oracle_cfg {
  enum ut_txv_oracle_kind kind;
  enum st20_packing packing; /* frame */
  enum st20_fmt fmt;         /* frame */
  uint32_t width, height;    /* frame */
  uint32_t line_pad;         /* frame: st20_linesize - st20_bytes_in_line */
  uint32_t rtp_pkts;         /* rtp: app pkts of the frame */
  uint32_t codestream;       /* st22: bytes */
  int num_port;
  bool no_chain, direct_chain, interlaced, second_field, multi_src_port, sw_cksum,
      page_table;
};

#define UT_TXV_ORACLE_PKT_MAX (1600)
#define UT_TXV_ORACLE_HDR_LEN (42) /* eth + ipv4 + udp */

struct ut_txv_oracle_pkt {
  uint16_t len;  /* all segments linearised */
  uint64_t meta; /* FNV-1a of the mbuf fields the transmitter reads */
  uint8_t data[UT_TXV_ORACLE_PKT_MAX];
};

struct ut_txv_oracle_out {
  uint32_t n[2];
  struct ut_txv_oracle_pkt* pkt[2];
  uint8_t hdr[2][UT_TXV_ORACLE_HDR_LEN]; /* s_hdr of the legs */
  uint64_t state; /* FNV-1a of the builder stats, next seq and pkt idx, frame refcounts */
};

enum { UT_TXV_REFUSE_PKTS_MAX = 64 };
/* What both legs of ut_txv_run_enqueue_refusals() carried. */
struct ut_txv_refuse_out {
  int pkts[2];      /* the frame's pkts each leg's ring got, dummies not counted */
  bool in_order[2]; /* each in pkt order, once */
  int done_calls;   /* notify_frame_done() calls */
  int frame_refcnt; /* of the frame after the run */
  int held[2];      /* bulks each leg kept in inflight[], s->inflight_cnt */
  int visits;
  bool pools_full; /* every header mbuf back in its pool */
};
/* A copy-mode st20 frame of total_pkts pkts on two legs, bulk pkts a visit. Before visit
 * v < nb_refuse the legs set in refuse[v] (bit 0 P, bit 1 R) have no room for a bulk; the
 * rings are drained after each visit, until the frame ended and no bulk is held. Returns
 * < 0 on setup failure. */
int ut_txv_run_enqueue_refusals(ut_txv_ctx* ctx, int total_pkts, unsigned int bulk,
                                const uint8_t* refuse, int nb_refuse,
                                struct ut_txv_refuse_out* out);
int ut_txv_oracle_run(ut_txv_ctx* ctx, const struct ut_txv_oracle_cfg* cfg,
                      struct ut_txv_oracle_out* out);
void ut_txv_oracle_release(struct ut_txv_oracle_out* out);

#ifdef __cplusplus
}
#endif

#endif /* _ST20_TX_SESSION_HARNESS_H_ */
