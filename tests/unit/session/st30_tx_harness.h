/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the ST 2110-30 (audio) TX pacing/timestamp unit tests.
 *
 * Wraps a single `st_tx_audio_session_impl` and drives the production frame
 * tasklet (`tx_audio_session_tasklet_frame()`) so tests observe exactly what
 * the app would see via `notify_frame_done()` and what actually went out on
 * the wire. Both mocked time sources (PTP and TSC) are fully controllable so
 * tests can hit exact boundary values deterministically. All MTL internal
 * types are kept opaque so the C++ test layer never includes libmtl headers.
 */

#ifndef _ST30_TX_SESSION_HARNESS_H_
#define _ST30_TX_SESSION_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#include "common/ut_tx_ring.h"
#include "st30_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut_txa30_ctx ut_txa30_ctx;

/* Initialise the shared DPDK EAL. Idempotent -- safe to call once per gtest
 * fixture SetUp(). Returns 0 on success, < 0 on failure. */
int ut_txa30_init(void);

/* Create a context with default pacing (1ms ptime @ 48kHz sampling, 48
 * samples/packet, max_onward_epochs=3). Caller owns the returned pointer and
 * must free it with ut_txa30_destroy(). Returns NULL on allocation failure. */
ut_txa30_ctx* ut_txa30_create(void);
void ut_txa30_destroy(ut_txa30_ctx* ctx);

/* ── pacing setup ──────────────────────────────────────────────────────── */
/* ptime, sampling and their samples per packet, then tx_audio_session_init_pacing() */
int ut_txa30_set_ptime(ut_txa30_ctx* ctx, enum st30_ptime ptime,
                       enum st30_sampling sampling);
void ut_txa30_set_cur_epochs(ut_txa30_ctx* ctx, uint64_t cur_epochs);
/* Toggle ST30_TX_FLAG_USER_PACING on the session's ops.flags. */
void ut_txa30_set_user_pacing(ut_txa30_ctx* ctx, bool enable);
/* Toggle ST30_TX_FLAG_USER_TIMESTAMP on the session's ops.flags: the RTP
 * timestamp is taken from the app-supplied timestamp instead of the
 * pacing-scheduled instant. Selects the branch of
 * tx_audio_pacing_update_rtp_time_stamp() whose returned "reporting" TAI
 * instant must match the RTP timestamp it derived. */
void ut_txa30_set_user_timestamp(ut_txa30_ctx* ctx, bool enable);
/* Set ops.rtp_timestamp_delta_us, added to the RTP-timestamp source instant. */
void ut_txa30_set_rtp_timestamp_delta_us(ut_txa30_ctx* ctx, int32_t delta_us);

/* Mocked time sources consumed by tx_audio_session_sync_pacing() via
 * mt_get_ptp_time()/mt_get_tsc(). Take effect immediately. */
void ut_txa30_set_mock_ptp_time(ut_txa30_ctx* ctx, uint64_t ptp_ns);
void ut_txa30_set_mock_tsc_time(ut_txa30_ctx* ctx, uint64_t tsc_ns);

/* ── code under test ───────────────────────────────────────────────────── */
/* Drives the production frame tasklet (tx_audio_session_tasklet_frame())
 * once per packet of a `total_pkts`-packet frame. Packet 0's app-supplied
 * basis is (tfmt, timestamp); the harness's get_next_frame stub is only
 * consulted for that first packet, matching production (only pkt_idx==0
 * fetches a new frame). Captures notify_frame_done()'s reported meta and the
 * RTP header timestamp actually written into each packet's wire bytes.
 * Returns 0 on success. */
int ut_txa30_run_frame_tasklet(ut_txa30_ctx* ctx, enum st10_timestamp_fmt tfmt,
                               uint64_t timestamp, int total_pkts);

/* tx_audio_session_sync_pacing() without the TSC delay to the epoch */
int ut_txa30_sync_pacing(ut_txa30_ctx* ctx, uint64_t required_tai);

/* One frame-tasklet build of a chained two-port session whose R header alloc fails,
 * reporting the mbufs its pool still has in use. Returns 0 on success. */
int ut_txa30_build_chain_r_dry(ut_txa30_ctx* ctx, unsigned int* pool_in_use);

/* which of its two ports a session puts on the manager's queue */
int ut_txa30_attach_shares(ut_txa30_ctx* ctx, const enum mtl_pmd_type pmd[2],
                           bool shares[2]);
/* The UDP ports tx_audio_session_attach() gives a session whose ops set none, then the
 * ones of a tx_audio_session_update_dst() to a destination without a port. */
int ut_txa30_attach_ports(ut_txa30_ctx* ctx, bool random_src_port);
int ut_txa30_update_dst_no_port(ut_txa30_ctx* ctx);
const char* ut_txa30_ops_name(const ut_txa30_ctx* ctx);
/* the attach of a PCM24 stereo 48 kHz 1 ms session, 288 bytes a pkt, whose frame holds
 * no whole pkts */
int ut_txa30_attach_frame_size(ut_txa30_ctx* ctx, uint32_t framebuff_size);
uint16_t ut_txa30_dst_port(const ut_txa30_ctx* ctx);
uint16_t ut_txa30_src_port(const ut_txa30_ctx* ctx);

/* An RTP level session without chain on num_port legs whose R pool holds one mbuf */
int ut_txa30_rtp_setup(ut_txa30_ctx* ctx, int num_port);
void ut_txa30_rtp_teardown(ut_txa30_ctx* ctx);
/* the app puts one pkt, then one visit of tx_audio_session_tasklet_rtp() */
int ut_txa30_rtp_put_and_visit(ut_txa30_ctx* ctx);
/* the builder stops at pkts pkts in the trans ring */
void ut_txa30_set_trans_ring_thresh(ut_txa30_ctx* ctx, uint16_t pkts);
int ut_txa30_stat_build_ret_code(const ut_txa30_ctx* ctx);
int ut_txa30_err_rtp_ring_full(void);
uint64_t ut_txa30_stat_build(const ut_txa30_ctx* ctx, int leg);
uint64_t ut_txa30_stat_packets(const ut_txa30_ctx* ctx, int leg);
uint64_t ut_txa30_stat_bytes(const ut_txa30_ctx* ctx, int leg);
/* the pads and warm-up pkts of the leg's RL queues */
uint64_t ut_txa30_rl_pads(const ut_txa30_ctx* ctx, int leg);

/* ── accessors ─────────────────────────────────────────────────────────── */
uint64_t ut_txa30_cur_epochs(const ut_txa30_ctx* ctx);
uint64_t ut_txa30_ptp_time_cursor(const ut_txa30_ctx* ctx);
uint64_t ut_txa30_stat_error_user_timestamp(const ut_txa30_ctx* ctx);
int ut_txa30_notify_frame_done_calls(const ut_txa30_ctx* ctx);
uint64_t ut_txa30_notify_frame_done_timestamp(const ut_txa30_ctx* ctx);
uint32_t ut_txa30_notify_frame_done_rtp_timestamp(const ut_txa30_ctx* ctx);
/* RTP header timestamps (host order), one per packet built by
 * ut_txa30_run_frame_tasklet(), in build order -- what actually went out on
 * the wire, independent of what notify_frame_done() was told. */
int ut_txa30_wire_rtp_timestamp_count(const ut_txa30_ctx* ctx);
uint32_t ut_txa30_wire_rtp_timestamp(const ut_txa30_ctx* ctx, int i);

/* RL profiling against a modeled queue of nb_tx_desc descriptors that drains one
 * descriptor per trs / (1 + ST30_TX_RL_PADS_PER_PKT), the trained rate; the mock clock
 * moves only while a full queue holds a busy burst, or in mt_sleep_us() */
int ut_txa30_setup_rl(ut_txa30_ctx* ctx, long double trs_ns, uint16_t nb_tx_desc);
void ut_txa30_teardown_rl(ut_txa30_ctx* ctx);
/* tx_audio_session_profiling_rl_bps() of the first RL queue; 0 on failure */
uint64_t ut_txa30_profile_rl(ut_txa30_ctx* ctx, uint64_t initial_bytes_per_sec);
/* how long the modeled queue still drains what is queued, from the mock clock */
uint64_t ut_txa30_rl_queued_ns(const ut_txa30_ctx* ctx);
uint64_t ut_txa30_slept_ns(const ut_txa30_ctx* ctx);

/* ── session and transmitter over modeled NIC rings ───────────────────── */
enum {
  UT_TXA30_PIPE_HOLD_MAX = 1024,
  UT_TXA30_PIPE_CHAIN = 2,
  UT_TXA30_PIPE_DEAD_MAX = 8
};
enum ut_txa30_pipe_pacing {
  UT_TXA30_PIPE_TSC_SHARED, /* the manager ring and audio transmitter, the default */
  UT_TXA30_PIPE_TSC_DEDICATED,
  UT_TXA30_PIPE_RL, /* ST30_TX_RL_QUEUES_USED queues a leg, 3 pads a pkt */
};
/* A frame-level PCM24 stereo 48 kHz session of 10-pkt frames on num_port legs, leg i on
 * port i whose TX queues are common/ut_tx_ring.h rings of nb_tx_desc[i] (rs 32, the
 * PMD's free_thresh), hung or draining a descriptor a ns. The production session tasklet
 * and, when shared, the audio transmitter run on the mock clocks. */
struct ut_txa30_pipe_case {
  enum st30_ptime ptime;
  enum ut_txa30_pipe_pacing pacing;
  int num_port;
  bool copy;
  bool own_queue[2]; /* not the manager's, as a kernel socket port beside a NIC's */
  uint16_t nb_tx_desc[2];
  int ring_mode;  /* enum ut_txr_mode */
  int frame_pkts; /* 10 when 0 */
  uint16_t free_thresh;
  bool hung[2];
  /* exact header pool of each leg and chain pool; tx_audio_session_mempool_init()'s
   * when 0 */
  unsigned int hdr_pool[2];
  unsigned int chain_pool;
  /* mbufs taken out of each exact pool first, as other lcores' caches keep them */
  unsigned int hold;
  /* the manager ring of each port, ST_TX_AUDIO_SESSIONS_RING_SIZE when 0; a small one
   * stands for a ring that many sessions share */
  unsigned int mgr_ring;
};
int ut_txa30_pipe_setup(ut_txa30_ctx* ctx, const struct ut_txa30_pipe_case* c);
/* the leg's rings complete no descriptor posted from now on */
void ut_txa30_pipe_hang(ut_txa30_ctx* ctx, int leg);
/* stops at the first failed pkt alloc or refused burst */
void ut_txa30_pipe_run(ut_txa30_ctx* ctx, uint64_t duration_ns, uint64_t step_ns);
/* -EBUSY if a pool still had mbufs out once the rings and inflights were freed */
int ut_txa30_pipe_teardown(ut_txa30_ctx* ctx);
/* the run step a pkt alloc first failed and a NIC ring first refused a pkt; 0 for none */
uint64_t ut_txa30_pipe_first_alloc_fail(const ut_txa30_ctx* ctx);
uint64_t ut_txa30_pipe_first_burst_fail(const ut_txa30_ctx* ctx);
/* the mbufs of a leg's header pool, or UT_TXA30_PIPE_CHAIN */
unsigned int ut_txa30_pipe_pool_size(const ut_txa30_ctx* ctx, int pool);
/* tx_audio_session_mempool_n(): the mbufs the production pool init asks for the leg's
 * header pool */
unsigned int ut_txa30_pipe_mempool_n(ut_txa30_ctx* ctx, int leg);

/* the link flag of every port, as mt_dev_link_poll() sets it */
void ut_txa30_set_link_down(ut_txa30_ctx* ctx, bool down);
/* st_audio_trs_burst() on port at the mock tsc, with a queue that refuses each burst and
 * no new one: 0 when the pkt is kept for the next try, 1 when it is dropped */
int ut_txa30_trs_refuse(ut_txa30_ctx* ctx, int port, uint64_t thresh_ns);
/* Runs st_audio_trs_session_tasklet() with one packet while port 0 link is down,
 * reporting mgr->stat_pkts_burst and its tx_link[].stat_drop. */
int ut_txa30_trs_link_down_drop_stats(ut_txa30_ctx* ctx, int* bursts, int* drops);
/* the manager holds its queue of port for hung */
bool ut_txa30_hung(const ut_txa30_ctx* ctx, int port);
/* tx_hang_detect_time_thresh of the manager, UINT64_MAX in a pipe */
void ut_txa30_set_hang_ns(ut_txa30_ctx* ctx, uint64_t hang_ns);
/* The link of leg goes down: its ring completes nothing posted from now on, and the run
 * goes on past refused bursts. Up: the ring sends what it holds from the mock time, a
 * descriptor a ns. The link flag follows a poll period, MT_ADMIN_LINK_POLL_US, later. */
void ut_txa30_pipe_set_link(ut_txa30_ctx* ctx, int leg, bool up);
/* the link flag alone, at once */
void ut_txa30_pipe_set_flag(ut_txa30_ctx* ctx, int leg, bool up);
/* the leg's queues hang for good, and mt_txq_get() then gives a new one or none */
void ut_txa30_pipe_lose_queue(ut_txa30_ctx* ctx, int leg, bool new_queue);
/* mt_txq_get() gives nb queues from now on, which hang from the start or not */
void ut_txa30_pipe_set_free_queues(ut_txa30_ctx* ctx, int nb, bool hung);
/* the leg's queues complete what they hold and go on, as after a pause of the switch */
void ut_txa30_pipe_end_stall(ut_txa30_ctx* ctx, int leg);
/* the next bursts are refused, whatever the ring has free */
void ut_txa30_pipe_refuse(ut_txa30_ctx* ctx, int bursts);
/* the ports are kernel sockets */
void ut_txa30_pipe_set_kernel(ut_txa30_ctx* ctx);
/* the kernel sends no pkt of leg from now on and tells err, 0: it sends again */
void ut_txa30_pipe_refuse_leg(ut_txa30_ctx* ctx, int leg, int err);
/* one port with its own queue: the kernel refuses each every-th pkt */
void ut_txa30_pipe_refuse_every(ut_txa30_ctx* ctx, int every);
/* the frames told as dropped of which each pkt was sent; lost: those that miss one */
int ut_txa30_pipe_wrong_drops(const ut_txa30_ctx* ctx, int* lost);
/* the app has no frame */
void ut_txa30_pipe_stop_frames(ut_txa30_ctx* ctx, bool stop);
/* as an app built before notify_event: what is found there is no callback */
void ut_txa30_pipe_clear_event_flag(ut_txa30_ctx* ctx);
struct ut_txa30_free_case {
  bool mgr; /* the queue of the manager, else the session's own */
  bool rl;  /* two queues, 0 and 1 */
  bool hung;
  bool stuck; /* the flush does not drain it */
  bool shared_txq;
  int free_queues; /* besides those in use */
};
/* frees the queue 0 of a real port and gives the id of the queue the next session gets */
int ut_txa30_free_then_get(ut_txa30_ctx* ctx, const struct ut_txa30_free_case* c);
/* the queues given up so far */
int ut_txa30_pipe_queues_lost(const ut_txa30_ctx* ctx);
/* the session is as one that attached after the hang */
void ut_txa30_pipe_forget_hang(ut_txa30_ctx* ctx);
/* another session attaches to the manager on the port of leg */
int ut_txa30_pipe_attach(ut_txa30_ctx* ctx, int leg);
/* pkts of an RTP level app wait in the packet ring */
int ut_txa30_pipe_put_rtp(ut_txa30_ctx* ctx, int pkts);
/* the notify_rtp_done calls since the last call */
int ut_txa30_take_rtp_done(ut_txa30_ctx* ctx);
/* st30_tx_get_mbuf() of a session whose pools are gone gives NULL */
bool ut_txa30_get_mbuf_without_pool(void);
/* takes the name of the header pool the next recovery creates, so that it fails */
struct rte_mempool* ut_txa30_pipe_block_pool(ut_txa30_ctx* ctx);
/* the ST_EVENT_RECOVERY_ERROR and ST_EVENT_FATAL_ERROR events since the last call */
void ut_txa30_take_events(ut_txa30_ctx* ctx, int* recovery, int* fatal);
/* the manager recovers its queue of a port the session does not use: how often the
 * session was recovered */
int ut_txa30_pipe_other_port_hang(ut_txa30_ctx* ctx);
/* the frame dones by status since the last call, and the frames counted as sent on leg */
void ut_txa30_pipe_get_told(ut_txa30_ctx* ctx, int* complete, int* dropped);
uint64_t ut_txa30_stat_frames(const ut_txa30_ctx* ctx, int leg);
/* what each leg's ring took from now: the pkts, and the most a pkt came after its tsc */
void ut_txa30_pipe_mark(ut_txa30_ctx* ctx);
/* RL: the pads before the first other pkt of them, 4 in a warm-up */
int ut_txa30_pipe_lead_pads(const ut_txa30_ctx* ctx, int leg);
uint64_t ut_txa30_pipe_accepted(const ut_txa30_ctx* ctx, int leg);
int64_t ut_txa30_pipe_max_late_ns(const ut_txa30_ctx* ctx, int leg);
/* the leg's ring takes ns for each descriptor posted from now on */
void ut_txa30_pipe_set_wire_ns(ut_txa30_ctx* ctx, int leg, uint64_t ns);
/* From now, before the first frame, the app has frames frames, and the run asks
 * tx_audio_session_drained() after each visit and goes on past refused bursts. */
void ut_txa30_pipe_watch_drained(ut_txa30_ctx* ctx, int frames);
struct ut_tx_drain_watch ut_txa30_pipe_drain_watch(const ut_txa30_ctx* ctx);
/* the least time between two pkts the leg's ring took, a burst shows as a small one */
uint64_t ut_txa30_pipe_min_gap_ns(const ut_txa30_ctx* ctx, int leg);
/* the descriptors the leg's ring still held when its link came up */
uint16_t ut_txa30_pipe_stale_at_up(const ut_txa30_ctx* ctx, int leg);

/* ── hang recovery of the manager's shared queue ──────────────────────── */
/* who holds a pkt of the session's pool when the queue hangs */
enum ut_txa30_holder {
  UT_TXA30_HELD_BY_TRS, /* the transmitter, whose refused burst takes the recovery */
  UT_TXA30_HELD_BY_BUILDER,
  UT_TXA30_HELD_BY_PACING,
};
/* the manager's ring and a queue that refuses each burst, and one session's own pool */
int ut_txa30_shared_setup(ut_txa30_ctx* ctx);
void ut_txa30_shared_teardown(ut_txa30_ctx* ctx);
/* The transmitter finds the queue hung and recovers it; mt_txq_get() then gives a new
 * queue or fails. Reports whether the old pool is gone. */
int ut_txa30_shared_hang(ut_txa30_ctx* ctx, enum ut_txa30_holder holder, bool new_queue,
                         bool* pool_freed);
/* tx_audio_sessions_mgr_init_hw(), as the attach of another session calls it; kept is
 * true if the ring the running sessions put to is still the manager's, and is sent */
int ut_txa30_shared_attach(ut_txa30_ctx* ctx, bool* kept);

/* Runs tx_audio_session_init_rl() without a port, so it sets only the per-session RL
 * values, then sends one packet through tx_audio_session_rl_tx_pkt() on a queue that
 * takes everything. Returns the pads sent after the packet, or a negative errno, and
 * sets *budget_pads to the pads per packet that tx_audio_session_initial_rl_bps()
 * budgets in the queue rate. */
int ut_txa30_rl_pads_after_pkt(ut_txa30_ctx* ctx, int* budget_pads);

/* Runs tx_audio_session_attach() with ops_pacing and ptime on one port (RL when port_rl
 * is true, TSC otherwise), intercepting mt_txq_get() so attach stops if pacing selection
 * passes. Reports whether a queue was requested and the chosen pacing way. A TSC pick
 * requests the shared queue; an RL pick fails first at the header's MAC read, as the
 * harness has no ethdev port. */
int ut_txa30_attach_pacing(ut_txa30_ctx* ctx, enum st30_tx_pacing_way ops_pacing,
                           enum st30_ptime ptime, bool port_rl, bool* txq_requested,
                           enum st30_tx_pacing_way* chosen);
/* The same with ops->rtp_timestamp_delta_us. Returns the ns that the session adds. */
int64_t ut_txa30_attach_rtp_delta(ut_txa30_ctx* ctx, int32_t delta_us);

#ifdef __cplusplus
}
#endif

#endif /* _ST30_TX_SESSION_HARNESS_H_ */
