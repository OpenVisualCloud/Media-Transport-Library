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

#include "st30_api.h"
#include "st30_pipeline_api.h"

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
enum { UT_TXA30_PIPE_HOLD_MAX = 1024, UT_TXA30_PIPE_CHAIN = 2 };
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
  uint16_t nb_tx_desc[2];
  int ring_mode; /* enum ut_txr_mode */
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
/* st_audio_trs_burst_fail() of port at the mock tsc. The manager has no queue, so a
 * recovery stops at its start; 1 when it took the recovery. */
uint16_t ut_txa30_trs_burst_fail(ut_txa30_ctx* ctx, int port, uint64_t thresh_ns);
/* Runs st_audio_trs_session_tasklet() with one packet while port 0 link is down,
 * reporting mgr->stat_pkts_burst and mgr->stat_pkts_link_down_drop. */
int ut_txa30_trs_link_down_drop_stats(ut_txa30_ctx* ctx, int* bursts, int* drops);
uint64_t ut_txa30_last_burst_succ_tsc(const ut_txa30_ctx* ctx, int port);
/* tx_hang_detect_time_thresh of the manager, UINT64_MAX in a pipe */
void ut_txa30_set_hang_ns(ut_txa30_ctx* ctx, uint64_t hang_ns);
/* The link of leg goes down: its ring completes nothing posted from now on, and the run
 * goes on past refused bursts. Up: the ring sends what it holds from the mock time, a
 * descriptor a ns. The link flag follows a poll period, MT_ADMIN_LINK_POLL_US, later. */
void ut_txa30_pipe_set_link(ut_txa30_ctx* ctx, int leg, bool up);
/* what each leg's ring took from now: the pkts, and the most a pkt came after its tsc */
void ut_txa30_pipe_mark(ut_txa30_ctx* ctx);
uint64_t ut_txa30_pipe_accepted(const ut_txa30_ctx* ctx, int leg);
int64_t ut_txa30_pipe_max_late_ns(const ut_txa30_ctx* ctx, int leg);
/* the least time between two pkts the leg's ring took, a burst shows as a small one */
uint64_t ut_txa30_pipe_min_gap_ns(const ut_txa30_ctx* ctx, int leg);
/* the descriptors the leg's ring still held when its link came up */
uint16_t ut_txa30_pipe_stale_at_up(const ut_txa30_ctx* ctx, int leg);
/* the destination MAC of the last pkt a leg sent */
void ut_txa30_pipe_last_dmac(const ut_txa30_ctx* ctx, int leg, uint8_t mac[6]);
/* the session pkts to another destination IP than dip, host order, each leg's ring took
 * from ut_txa30_pipe_mark() */
void ut_txa30_pipe_expect_dip(ut_txa30_ctx* ctx, uint32_t dip);
uint64_t ut_txa30_pipe_to_other_dip(const ut_txa30_ctx* ctx, int leg);
/* the destination IP of the last session pkt the leg's ring took, host order */
uint32_t ut_txa30_pipe_last_dip(const ut_txa30_ctx* ctx, int leg);
/* the pkts the leg's ring took whose RTP sequence did not follow the one before */
int ut_txa30_pipe_seq_breaks(const ut_txa30_ctx* ctx, int leg);
/* the RTP timestamp tx_audio_session_rtp_update_packet() gives an app RTP pkt of the pipe
 * session whose timestamp is app_tmstamp, as the RTP level path without a chain does */
uint32_t ut_txa30_pipe_rtp_timestamp(ut_txa30_ctx* ctx, uint32_t app_tmstamp);
/* The handle of the pipe session on scheduler 0, as a pipeline's transport. Each port
 * is at 192.168.0.1/24 without a gateway, so a group resolves and a WAN address fails. */
st30_tx_handle ut_txa30_pipe_handle(ut_txa30_ctx* ctx);
/* st30_tx_update_destination() on the pipe session between two runs */
int ut_txa30_pipe_update_dest(ut_txa30_ctx* ctx, struct st_tx_dest_info* dst);
/* port_user_stats.common.port[port].packets of the session */
uint64_t ut_txa30_port_pkts(const ut_txa30_ctx* ctx, int port);
/* In the update calls from now, the ARP lookup of dip takes wait_ns, through which the
 * pipe runs on in steps of step_ns, then gives a unicast MAC (reply) or fails as at its
 * timeout. */
void ut_txa30_pipe_arp_wait(ut_txa30_ctx* ctx, const uint8_t dip[MTL_IP_ADDR_LEN],
                            uint64_t wait_ns, uint64_t step_ns, bool reply);
/* a ut_txa30_pipe_update_dest() of then, made once at the end of the next ARP wait if
 * the session lock of the update is free */
void ut_txa30_pipe_arp_wait_then(ut_txa30_ctx* ctx, const struct st_tx_dest_info* then);
/* the ARP waits so far, or those with the session lock of the update held */
int ut_txa30_pipe_arp_waits(const ut_txa30_ctx* ctx, bool locked);
/* st30p_tx_update_destination() on a pipeline whose transport is the pipe session */
int ut_txa30_pipe_update_dest_st30p(ut_txa30_ctx* ctx, st30p_tx_handle pipe,
                                    struct st_tx_dest_info* dst);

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

/* tx_audio_ops_check() on valid two-port frame-level ops with the IPs of `dst`. */
int ut_txa30_ops_check_dest(const struct st_tx_dest_info* dst);

/* Toggle MTL_FLAG_RANDOM_SRC_PORT in the instance's init flags. */
void ut_txa30_set_random_src_port(ut_txa30_ctx* ctx, bool enable);
/* Drives tx_audio_session_dst_eth() and tx_audio_session_update_dst() on a one-port
 * session with the given ops.udp_src_port and the source port st30_tx_create() chose
 * (created_src_port). A user-supplied destination MAC keeps ARP out of it. Outputs the
 * UDP ports now in the session's packet header template, host order. Returns 0 on
 * success. */
int ut_txa30_update_dst(ut_txa30_ctx* ctx, uint16_t udp_src_port,
                        uint16_t created_src_port, uint16_t new_udp_port,
                        uint16_t* hdr_src_port, uint16_t* hdr_dst_port);

#ifdef __cplusplus
}
#endif

#endif /* _ST30_TX_SESSION_HARNESS_H_ */
