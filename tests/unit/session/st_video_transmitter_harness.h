/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _ST_VIDEO_TRANSMITTER_HARNESS_H_
#define _ST_VIDEO_TRANSMITTER_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut_trs_ctx ut_trs_ctx;

int ut_trs_init(void);

ut_trs_ctx* ut_trs_create(void);
void ut_trs_destroy(ut_trs_ctx* ctx);

void ut_trs_set_trs(ut_trs_ctx* ctx, long double trs_ns);
/* the TX descriptors of each port */
void ut_trs_set_nb_tx_desc(ut_trs_ctx* ctx, uint16_t nb_tx_desc);
/* an in-frame pad each pad_interval pkts */
void ut_trs_set_pad_interval(ut_trs_ctx* ctx, float pad_interval);
/* video_trs_rl_pad_due(): whether the pkt at pkt_idx of a bulk of bulk takes a pad */
bool ut_trs_pad_due(int pkt_idx, float pad_interval, int bulk);
/* video_trs_rl_due_slices(): bit j, slice j of the n pkts from pkt_idx takes a pad */
unsigned int ut_trs_due_slices(int pkt_idx, float pad_interval, unsigned int n);
void ut_trs_set_warm_pkts_cap(ut_trs_ctx* ctx, uint32_t warm_pkts_cap);
void ut_trs_set_target_tsc(ut_trs_ctx* ctx, uint64_t target_tsc);
void ut_trs_set_target_tsc_port(ut_trs_ctx* ctx, int port, uint64_t target_tsc);
/* the rl_plan[] pad_ns / bucket_ns of a session port, in ns; a drain arms the plan */
void ut_trs_set_drain(ut_trs_ctx* ctx, int port, long double drain_ns);
void ut_trs_set_credit(ut_trs_ctx* ctx, int port, long double credit_ns);
/* the plan's absorb_ns, 0 by default: every counted stall then holds */
void ut_trs_set_absorb(ut_trs_ctx* ctx, int port, long double absorb_ns);
/* the plan's VRX budget and real bucket, as tv_rl_plan_init() derives them; budget 0
 * judges no pkt */
void ut_trs_set_vrx_detect(ut_trs_ctx* ctx, int port, int64_t budget_ns,
                           long double refill_ns);
/* the VRX room of the frame on the wire, as packet 0's burst saved it */
void ut_trs_set_vrx_room(ut_trs_ctx* ctx, int port, int32_t room_ns);
/* the bucket of the modeled shaper, in ns, when it differs from the plan's credit */
void ut_trs_set_shaper_bucket(ut_trs_ctx* ctx, int port, long double bucket_ns);
/* A modeled shaper starting idle on a pad of at most len bytes sends that many pads'
 * worth more at once than its bucket, as E830/E835 did about 2 behind some of 1214 to
 * 1274 B. */
void ut_trs_set_shaper_small_pads(ut_trs_ctx* ctx, int port, uint16_t len,
                                  long double pads);
/* A modeled shaper that drains a frame of L bytes in normal_ns * (L + charge) /
 * (N + charge), N the NORMAL pkt and normal_ns its drain, instead of by the plan's
 * pad_ns: a shaper whose charge the plan may count wrong. */
void ut_trs_set_shaper_charge(ut_trs_ctx* ctx, int port, long double normal_ns,
                              uint16_t charge);
/* Port P's NORMAL pkt and pad of normal bytes, and the plan's pre-arm pad of pre_arm
 * bytes with the trim pads cut from it, as tv_init_hw() builds them; after
 * ut_trs_set_drain(), whose drain is then that pre-arm pad's. */
int ut_trs_set_pad_sizes(ut_trs_ctx* ctx, uint16_t normal, uint16_t pre_arm);
/* The modeled shaper adds its tokens every slot_ns, the last time phase_ns (< slot_ns)
 * before it started the pads from a full bucket: packet 0 then leaves up to a slot before
 * or after the fluid drain end. */
void ut_trs_set_shaper_timeslot(ut_trs_ctx* ctx, int port, long double slot_ns,
                                long double phase_ns);

void ut_trs_set_mock_tsc_script(ut_trs_ctx* ctx, const uint64_t* values, int count);

/* the trs-counted warm-up of a port without a plan */
void ut_trs_warm_up(ut_trs_ctx* ctx);
/* the pad plan of a port with a drain and credit set; false: hold packet 0 */
bool ut_trs_pre_arm(ut_trs_ctx* ctx);
bool ut_trs_pre_arm_port(ut_trs_ctx* ctx, int port);

/* When the shaper starts the first real packet of the port: the later of when it was
 * queued (without one yet, the last tsc read) and the drain end of the pads accepted
 * ahead of it, drained = max(drained, tsc - bucket_ns) + each pad by its bytes, a token
 * bucket bucket_ns deep. It reads the same pad_ns / bucket_ns the plan uses, unless
 * ut_trs_set_shaper_bucket() gave it another bucket, so it checks the plan arithmetic,
 * not those values. */
long double ut_trs_modeled_launch_tsc(const ut_trs_ctx* ctx, int port);
/* the shaper time of ST_TX_VIDEO_RL_TRIM_FINE bytes of a pre-arm pad, the trim's step */
long double ut_trs_fine_trim_ns(const ut_trs_ctx* ctx, int port);
/* refcnt of the port P pad ST_TX_VIDEO_RL_TRIM_COARSE (j 0) or _FINE (j 1) bytes short */
uint16_t ut_trs_trim_pad_refcnt(const ut_trs_ctx* ctx, int j);
/* refcnt of the port P uncut pre-arm pad, the NORMAL pad's without one */
uint16_t ut_trs_pre_arm_pad_refcnt(const ut_trs_ctx* ctx);
uint32_t ut_trs_train_pads(const ut_trs_ctx* ctx, int port);
void ut_trs_clear_train(ut_trs_ctx* ctx);

uint32_t ut_trs_pad_send_count(const ut_trs_ctx* ctx);
uint64_t ut_trs_last_tsc(const ut_trs_ctx* ctx);
uint64_t ut_trs_get_mock_tsc(ut_trs_ctx* ctx);
uint64_t ut_trs_stat_troffset_mismatch(const ut_trs_ctx* ctx);
uint64_t ut_trs_stat_recalculate_warmup(const ut_trs_ctx* ctx);

struct ut_trs_rl_stat {
  uint64_t vrx_frames, vrx_pkt0, vrx_late_max_ns;
  uint64_t pre_arm_behind, pads_left_out;
};
struct ut_trs_rl_stat ut_trs_get_rl_stat(const ut_trs_ctx* ctx);

void ut_trs_set_burst_force_fail(ut_trs_ctx* ctx, bool fail);
/* burst calls number call (from 1) to call + calls - 1 accept nothing, as from a full
 * NIC ring */
void ut_trs_set_burst_refuse(ut_trs_ctx* ctx, uint32_t call, uint32_t calls);
/* burst calls with the mock clock in [from, to) accept nothing, as from a NIC ring full
 * for a while */
void ut_trs_set_burst_refuse_window(ut_trs_ctx* ctx, uint64_t from, uint64_t to);
/* the burst mock accepts at most limit pkts per call, 0 = all */
void ut_trs_set_burst_accept_limit(ut_trs_ctx* ctx, uint16_t limit);
/* burst call number call (from 1) stalls stall_ns, as on an interrupt or a preemption:
 * before its doorbell, so the NIC gets the pkts late, or after it, so only the return is
 * late; the mock clock stays stall_ns ahead from then */
void ut_trs_set_burst_stall(ut_trs_ctx* ctx, uint32_t call, uint64_t stall_ns,
                            bool after_doorbell);
/* as ut_trs_set_burst_stall(), in the nth (from 1) call that carries port P pads ahead
 * of its first real pkt, or with nth 0 in the call that carries that pkt */
void ut_trs_set_frame_burst_stall(ut_trs_ctx* ctx, uint32_t nth, uint64_t stall_ns,
                                  bool after_doorbell);
/* the mock time the stall of a burst call ended, 0 before it */
uint64_t ut_trs_burst_stall_end_tsc(const ut_trs_ctx* ctx);
uint32_t ut_trs_burst_call_count(const ut_trs_ctx* ctx);
/* The PMD holds batches done rs batches it has not freed, and frees the oldest in each
 * burst, empty ones too, taking its free_ns before the doorbell, while more than
 * ut_trs_rl_kept_batches() are in use (done, or pads the shaper has yet to drain);
 * rs_thresh is the port's mt_if_tx_reclaim_rs_thresh(), 0 for a port that does not
 * reclaim. _add_ puts more behind those. */
void ut_trs_set_pmd_done_batches(ut_trs_ctx* ctx, uint16_t rs_thresh, uint32_t batches,
                                 uint64_t free_ns);
void ut_trs_add_pmd_done_batches(ut_trs_ctx* ctx, uint32_t batches, uint64_t free_ns);
/* the done batches freed, in any call */
uint32_t ut_trs_pmd_frees(const ut_trs_ctx* ctx);
/* the done rs batches dev_start_port()'s tx_free_thresh lets a reclaiming port keep */
uint32_t ut_trs_rl_kept_batches(void);
/* the done batches pad bursts freed */
uint32_t ut_trs_pmd_pad_burst_frees(const ut_trs_ctx* ctx);
/* the mt_txq_reclaim() calls, empty bursts */
uint32_t ut_trs_reclaim_calls(const ut_trs_ctx* ctx);
/* trs_reclaim_tsc of the primary port: when the next done batch is due a call */
uint64_t ut_trs_reclaim_tsc(const ut_trs_ctx* ctx);
/* trs_rl_pads_end of the primary port: when the shaper ends the pads it took */
long double ut_trs_rl_pads_end(const ut_trs_ctx* ctx);
/* ST_TX_VIDEO_RL_STALL_NS */
uint64_t ut_trs_rl_stall_ns(void);
/* the most rte_mbuf_refcnt_update() calls between a tsc read and the burst after it */
uint32_t ut_trs_max_refcnt_updates_before_burst(const ut_trs_ctx* ctx);
uint32_t ut_trs_real_send_count(const ut_trs_ctx* ctx);
uint32_t ut_trs_sent_pkt_idx(const ut_trs_ctx* ctx, uint32_t pos);
uint64_t ut_trs_last_pad_send_tsc(const ut_trs_ctx* ctx);
/* bytes of the last pad the NIC took */
uint32_t ut_trs_last_pad_len(const ut_trs_ctx* ctx);
/* bytes of the pad port P's refused pads retry as (trs_pad_inflight), 0 for none */
uint32_t ut_trs_pad_inflight_len(const ut_trs_ctx* ctx);
uint64_t ut_trs_last_real_send_tsc(const ut_trs_ctx* ctx);
uint16_t ut_trs_pad_refcnt(const ut_trs_ctx* ctx);
unsigned int ut_trs_pad_inflight_num(const ut_trs_ctx* ctx);
unsigned int ut_trs_inflight_num(const ut_trs_ctx* ctx);
uint64_t ut_trs_target_tsc(const ut_trs_ctx* ctx);
int ut_trs_rl_state(const ut_trs_ctx* ctx);
/* port P's packet 0 goes with the last pre-arm pads, in one burst */
bool ut_trs_rl_tail(const ut_trs_ctx* ctx);
/* port P's packet 0 goes with a tail planned from a shaper drained at drained_tsc */
void ut_trs_set_rl_tail(ut_trs_ctx* ctx, long double drained_tsc);
bool ut_trs_recovery_pending(const ut_trs_ctx* ctx);

int ut_trs_rl_state_port(const ut_trs_ctx* ctx, int port);
void ut_trs_set_rl_state_port(ut_trs_ctx* ctx, int port, int state);
bool ut_trs_recovery_pending_port(const ut_trs_ctx* ctx, int port);
void ut_trs_set_recovery_pending_port(ut_trs_ctx* ctx, int port, bool pending);
bool ut_trs_process_recovery_cleanup(ut_trs_ctx* ctx, int port);
void ut_trs_call_recovery_cleanup(ut_trs_ctx* ctx);

void ut_trs_set_pad_inflight_num(ut_trs_ctx* ctx, unsigned int n);
void ut_trs_set_inflight_num(ut_trs_ctx* ctx, unsigned int n);
void ut_trs_set_inflight_num2(ut_trs_ctx* ctx, unsigned int n);
bool ut_trs_prepare_cleanup_state(ut_trs_ctx* ctx);
bool ut_trs_prepare_redundant_cleanup_state(ut_trs_ctx* ctx);
void ut_trs_cleanup_state(ut_trs_ctx* ctx);
unsigned int ut_trs_inflight_num2(const ut_trs_ctx* ctx);
unsigned int ut_trs_inflight_idx(const ut_trs_ctx* ctx);
unsigned int ut_trs_inflight_idx2(const ut_trs_ctx* ctx);
unsigned int ut_trs_priv_pool_avail(void);

void ut_trs_set_last_burst_succ_tsc(ut_trs_ctx* ctx, uint64_t tsc);
uint64_t ut_trs_get_last_burst_succ_tsc(const ut_trs_ctx* ctx);
void ut_trs_set_hang_detect_thresh_ns(ut_trs_ctx* ctx, uint64_t thresh_ns);

/* the link flag of every port, as mt_dev_link_poll() sets it */
void ut_trs_set_link_down(ut_trs_ctx* ctx, bool down);
/* rte_eth_link_get_nowait() calls of the transmitter since the process start */
int ut_trs_link_calls(void);
/* the pkts the transmitter dropped while the link was down */
int ut_trs_link_down_drops(const ut_trs_ctx* ctx);
/* the test takes a ref on the pkt of the ring and inflight helpers: a free by the
 * transmitter then leaves the ctx its own */
void ut_trs_hold_pkt(ut_trs_ctx* ctx);
uint16_t ut_trs_pkt_refcnt(const ut_trs_ctx* ctx);

int ut_trs_get_stat_trs_ret_code(const ut_trs_ctx* ctx);
/* the port P status of its last tasklet call, > 0 when it sent */
void ut_trs_set_stat_trs_ret_code(ut_trs_ctx* ctx, int ret);
/* whether the port has its NIC TX queue */
void ut_trs_set_queue_port(ut_trs_ctx* ctx, int port, bool present);
int ut_trs_get_stat_pkts_burst(const ut_trs_ctx* ctx);

uint16_t ut_trs_call_xmit_pads(ut_trs_ctx* ctx);
/* one pad through video_trs_xmit(), the TSC, TSN and PTP pacing path */
uint16_t ut_trs_call_xmit(ut_trs_ctx* ctx);
/* packet 0 of a frame, stamped tsc, through video_trs_xmit() */
uint16_t ut_trs_call_xmit_pkt0(ut_trs_ctx* ctx, uint64_t tsc);
/* n (<= 32) pkts of len bytes of port from pkt_idx, packet 0 stamped pkt0_tsc, through
 * the RL xmit of video pkts, as a transmitter call of its own; returns the pkts the NIC
 * took */
uint16_t ut_trs_rl_xmit(ut_trs_ctx* ctx, int port, uint32_t pkt_idx, uint16_t n,
                        uint16_t len, uint64_t pkt0_tsc);
/* a transmitter call starts at the mock time, reading its visit time, and the xmit of
 * ut_trs_rl_xmit() within the call started last */
void ut_trs_start_call(ut_trs_ctx* ctx);
uint16_t ut_trs_rl_xmit_in_call(ut_trs_ctx* ctx, int port, uint32_t pkt_idx, uint16_t n,
                                uint16_t len, uint64_t pkt0_tsc);
/* n mid-frame pkts of port P, NORMAL pad sized, from pkt_idx as one RL bulk, with its pad
 * if due, as a transmitter call of its own; returns the pads sent, UINT32_MAX if the NIC
 * refused a pkt */
uint32_t ut_trs_rl_bulk(ut_trs_ctx* ctx, uint32_t pkt_idx, uint16_t n);
/* a frame of normal NORMAL pkts, of the NORMAL pad's size, and tails line tails of
 * tail_size bytes */
void ut_trs_set_line_tails(ut_trs_ctx* ctx, uint32_t normal, uint32_t tails,
                           uint16_t tail_size);
/* the NORMAL pad's bytes */
uint16_t ut_trs_pad_size(void);
/* Burst call i takes d_ns[i % n] of mock time before its doorbell, and the tsc read
 * after its return stamp, or the tasklet's return, g_ns[i % n] more; n 0: none. */
void ut_trs_set_burst_cost(ut_trs_ctx* ctx, const uint64_t* d_ns, const uint64_t* g_ns,
                           int n);
/* the tasklet is off the CPU: the mock clock moves ns */
void ut_trs_advance_mock_tsc(ut_trs_ctx* ctx, uint64_t ns);
/* The lcore thread stops ns[i] at mock time at_tsc[i] (sorted): inside a tasklet call
 * the call takes it, before the doorbell when inside a burst's cost; while the tasklet is
 * off the CPU, ut_trs_advance_mock_tsc() passes it. */
void ut_trs_set_cpu_stalls(ut_trs_ctx* ctx, const uint64_t* at_tsc, const uint64_t* ns,
                           int n);
/* one visit of the RL tasklet, a transmitter call of its own */
int ut_trs_call_rl_burst(ut_trs_ctx* ctx);
/* one visit of the launch time (TSN) tasklet, and of the PTP one */
int ut_trs_call_tsn_burst(ut_trs_ctx* ctx);
int ut_trs_call_ptp_burst(ut_trs_ctx* ctx);
/* the next ut_trs_call_rl_burst() visits the port lag_ns after its call began */
void ut_trs_set_visit_lag_ns(ut_trs_ctx* ctx, uint64_t lag_ns);
/* a call carrying pads then pkts takes n of them, 0 all */
void ut_trs_set_mixed_accept(ut_trs_ctx* ctx, uint16_t n);
/* such a call stalls ns before its doorbell */
void ut_trs_set_mixed_stall(ut_trs_ctx* ctx, uint64_t ns);
/* the session buffers RTCP: the transmitter's mt_rtcp_tx_buffer_rtp_packets() is a mock
 */
void ut_trs_set_rtcp(ut_trs_ctx* ctx, bool on);
/* packet 0's frame (st_tx_mbuf_set_priv()) and bytes */
void ut_trs_set_first_pkt_frame(ut_trs_ctx* ctx, void* frame, uint16_t len);
/* tv_frame_tx_start() calls, and the frame of the last */
uint32_t ut_trs_frame_starts(const ut_trs_ctx* ctx, void** frame);
/* the mbufs buffered for RTCP, and the pads among them */
uint32_t ut_trs_rtcp_buffered(const ut_trs_ctx* ctx, uint32_t* pads);
/* the burst calls that carried pads then pkts */
uint32_t ut_trs_mixed_calls(const ut_trs_ctx* ctx);
/* the port's video stats */
uint64_t ut_trs_port_bytes(const ut_trs_ctx* ctx);
uint64_t ut_trs_port_packets(const ut_trs_ctx* ctx);

void ut_trs_enqueue_ring_pkt(ut_trs_ctx* ctx);
/* a pkt after packet 0 */
void ut_trs_enqueue_mid_pkt(ut_trs_ctx* ctx);
/* the target of the frame's packet 0 on port P, which its later pkts are a trs each after
 */
void ut_trs_set_pkt0_tsc(ut_trs_ctx* ctx, uint64_t tsc);
/* the port paces by RL, as the transmitter tasklet sees it */
void ut_trs_set_rl_port(ut_trs_ctx* ctx, int port);
/* ops.num_port of the session */
void ut_trs_set_num_port(ut_trs_ctx* ctx, int num_port);
/* the session is an st22 one */
void ut_trs_set_st22(ut_trs_ctx* ctx);
/* the session sends RTP-level pkts, ST20_TYPE_RTP_LEVEL */
void ut_trs_set_rtp_level(ut_trs_ctx* ctx);
void ut_trs_enqueue_first_pkt(ut_trs_ctx* ctx, uint64_t target_tsc);
void ut_trs_enqueue_frame_boundary(ut_trs_ctx* ctx, uint64_t target_tsc);
/* s->bulk bulk, and a frame's first bulk of that many pkts in the ring, packet 0 due at
 * target_tsc */
int ut_trs_enqueue_first_bulk(ut_trs_ctx* ctx, uint16_t bulk, uint64_t target_tsc);
/* when the NIC took port P's packet 0, the first real pkt */
uint64_t ut_trs_pkt0_queued_tsc(const ut_trs_ctx* ctx);

/* MT_DEV_TX_DESC_DEEP, the TX ring of a deep port */
uint16_t ut_trs_deep_nb_tx_desc(void);
/* Stream mode: the RL tasklet runs mid-frame against a NIC TX queue of nic_desc
 * descriptors, each pkt taking segs_per_pkt of them (2 for a zero-copy chained pkt)
 * until the shaper finishes it, one pkt per trs. */
int ut_trs_setup_stream(ut_trs_ctx* ctx, long double trs_ns, uint16_t nic_desc,
                        uint16_t segs_per_pkt);
/* stamps stream pkt idx with target_tsc + idx trs, as the builder does */
void ut_trs_set_stream_target(ut_trs_ctx* ctx, uint64_t target_tsc);
/* how far the latest stamped pkt left the wire past its stamp */
long double ut_trs_stream_max_late_vs_target_ns(const ut_trs_ctx* ctx);
/* the builder adds at most pkts to the ring a call, as one bulk a scheduler round; 0
 * keeps it full */
void ut_trs_set_stream_build(ut_trs_ctx* ctx, uint32_t pkts);
/* calls the tasklet every call_ns for duration_ns, the ring kept full */
void ut_trs_stream(ut_trs_ctx* ctx, uint64_t duration_ns, uint64_t call_ns);
/* The builder keeps the ring full of frames of frame_pkts pkts, or adds
 * ut_trs_set_stream_build() a call, packet 0 of frame k stamped first_tsc + k frame_ns
 * and pkt j a trs each after it; the tasklet runs every call_ns for duration_ns. A later
 * call goes on with the same frames. */
void ut_trs_stream_frames(ut_trs_ctx* ctx, uint64_t duration_ns, uint64_t call_ns,
                          uint32_t frame_pkts, uint64_t frame_ns, uint64_t first_tsc);
/* The stream NIC queue shapes as a token bucket of bucket_ns at one pkt a trs: an idle
 * one starts bucket_ns of pkts at once. */
void ut_trs_set_stream_shaper(ut_trs_ctx* ctx, long double bucket_ns);
/* From now, the ST 2110-21 network compatibility bucket (6.6.1) takes each stream pkt as
 * the shaper starts it, and drains one each drain_ns from mock time 0. */
void ut_trs_set_stream_cinst(ut_trs_ctx* ctx, long double drain_ns);
uint32_t ut_trs_stream_cinst_max(const ut_trs_ctx* ctx);
/* the stream pkts the shaper started since ut_trs_set_stream_cinst() */
uint64_t ut_trs_stream_pkts_left(const ut_trs_ctx* ctx);
/* how far after its stamp the shaper started the last packet 0 of the stream frames, and
 * the least any of their pkts started past its stamp; < 0: early */
long double ut_trs_stream_pkt0_late_ns(const ut_trs_ctx* ctx);
long double ut_trs_stream_min_late_ns(const ut_trs_ctx* ctx);
/* the stream NIC queue sends a pkt or a pad each ns, 0: each trs */
void ut_trs_set_stream_nic_pkt_ns(ut_trs_ctx* ctx, long double ns);
/* the next call that queues a stream packet 0 stalls ns after its doorbell */
void ut_trs_set_stream_pkt0_stall(ut_trs_ctx* ctx, uint64_t ns);
/* the link flag, and the wire: down, what the NIC queue holds never leaves */
void ut_trs_stream_link(ut_trs_ctx* ctx, bool up);
/* a bulk of n stream pkts into the ring, pkt i of index idx[i], its TSC and PTP stamps
 * both stamp */
int ut_trs_enqueue_stream_bulk(ut_trs_ctx* ctx, const uint32_t* idx, int n,
                               uint64_t stamp);
/* one visit of port P's pacing burst, as st_video_trs_select_pacing_burst() picks it for
 * the st21_tx_pacing_way way */
int ut_trs_call_way_burst(ut_trs_ctx* ctx, int way);
uint64_t ut_trs_stat_pkts_burst_dummy(const ut_trs_ctx* ctx);
/* Steps of a random stream through port P's pacing burst of way: the builder adds
 * bulks of frames of frame_pkts, the clock steps back or jumps, frames come stamped
 * far ahead or behind, the link flaps, the NIC takes all or a part of a call; then the
 * NIC takes all until the transmitter holds nothing. Returns 0, or the step of the first
 * broken invariant with *what naming it. Needs ut_trs_setup_stream(). */
void ut_trs_set_bulk(ut_trs_ctx* ctx, unsigned int bulk);
int ut_trs_fuzz(ut_trs_ctx* ctx, int way, uint64_t seed, uint32_t steps,
                uint32_t frame_pkts, const char** what);
/* from now, a stream mbuf the transmitter or the NIC frees reads index idx and stamps
 * tsc (TSC and PTP), so a read after the free changes what the transmitter does */
void ut_trs_set_poison(ut_trs_ctx* ctx, bool on, uint32_t idx, uint64_t tsc);
/* the pads the stream NIC took */
uint32_t ut_trs_nic_pads(const ut_trs_ctx* ctx);
/* the mt_get_tsc() and mt_get_ptp_time() calls of the transmitter since the process
 * start */
void ut_trs_clock_reads(uint32_t* tsc, uint32_t* ptp);
/* mt_sch_schedule_ns(), 0 by default */
/* each burst into the modelled NIC queue takes ns of the tasklet's clock */
void ut_trs_set_nic_burst_ns(ut_trs_ctx* ctx, uint32_t ns);
void ut_trs_set_sch_schedule_ns(ut_trs_ctx* ctx, uint32_t ns);
/* One visit of the transmitter tasklet of a scheduler to the n sessions, RL on port P,
 * on ctx[0]'s clock and NIC. */
int ut_trs_call_transmitter(ut_trs_ctx** ctx, int n);
/* the builder fills the ring with mid-frame pkts */
void ut_trs_stream_fill(ut_trs_ctx* ctx);
/* the ring gets pkts more mid-frame pkts, then a bulk that starts the next frame */
void ut_trs_stream_frame_end(ut_trs_ctx* ctx, uint32_t pkts, uint64_t target_tsc);
/* as ut_trs_stream(), through the transmitter tasklet, one visit every round_ns from
 * the current time */
void ut_trs_stream_rounds(ut_trs_ctx* ctx, uint64_t duration_ns, uint64_t round_ns);
/* the scheduler thread loses its CPU: the clock moves, the tasklet does not run */
void ut_trs_stall_stream(ut_trs_ctx* ctx, uint64_t stall_ns);
/* the wire stops stall_ns from now: the queued pkts leave that much later */
void ut_trs_stall_stream_wire(ut_trs_ctx* ctx, uint64_t stall_ns);
/* The wire pauses pause_ns from now, as for a PFC pause, while the shaper's bucket
 * refills: the queued pkts leave that much later, less the bucket, which the shaper
 * sends at once as the wire resumes. Pkts queued already keep the lateness noted when
 * they were queued. */
void ut_trs_pause_stream_wire(ut_trs_ctx* ctx, uint64_t pause_ns);
/* how far the latest pkt left behind its slot in a stream that never pauses */
long double ut_trs_stream_max_late_ns(const ut_trs_ctx* ctx);
/* the wire time the NIC TX queue holds ahead of the tasklet's clock */
long double ut_trs_stream_ahead_ns(const ut_trs_ctx* ctx);
uint32_t ut_trs_stream_nic_desc_used(const ut_trs_ctx* ctx);

/* A scheduler running the video transmitter tasklet over ctxs[0..n), one RL port each,
 * in that order. Its lcore clock is *now: a session's visit starts there and the clock
 * moves to where the visit ended. before(i, arg) runs ahead of each visit of session i
 * and skips it when false; after(i, arg) runs after it. */
typedef struct ut_trs_sch ut_trs_sch;
typedef bool (*ut_trs_visit_fn)(int i, void* arg);
ut_trs_sch* ut_trs_sch_create(ut_trs_ctx** ctxs, int n, uint64_t* now);
void ut_trs_sch_destroy(ut_trs_sch* sch);
void ut_trs_sch_set_visit(ut_trs_sch* sch, ut_trs_visit_fn before, ut_trs_visit_fn after,
                          void* arg);
/* the scheduler's mt_sch_schedule_ns(), which the transmitter's catch-up reads */
void ut_trs_sch_set_schedule_ns(ut_trs_sch* sch, uint32_t ns);
/* one video_trs_tasklet_handler() call */
int ut_trs_sch_call(ut_trs_sch* sch);
/* the tx_video_session_dp_get() calls of the last ut_trs_sch_call() */
uint32_t ut_trs_sch_dp_gets(const ut_trs_sch* sch);
/* the mt_get_tsc() calls of the last ut_trs_sch_call() */
uint32_t ut_trs_sch_tsc_reads(const ut_trs_sch* sch);
/* the session trylocks the transmitter took in the last ut_trs_sch_call() */
uint32_t ut_trs_sch_trylocks(const ut_trs_sch* sch);
/* the starts and ends of pacing calls and the bursts of the last ut_trs_sch_call() on a
 * session whose slot the transmitter had not published, or whose lock was held */
uint32_t ut_trs_sch_unguarded(const ut_trs_sch* sch);
/* the slot the transmitter published, -1 for none */
int ut_trs_sch_slot(const ut_trs_sch* sch);
bool ut_trs_sch_locked(const ut_trs_sch* sch, int i);
/* burst(i, arg) runs at each burst of session i, as its notify_frame_done() would */
void ut_trs_sch_set_burst(ut_trs_sch* sch, ut_trs_visit_fn burst, void* arg);
/* a full fence after each slot store, as without membarrier(2) */
void ut_trs_sch_force_fence(ut_trs_sch* sch);
/* A thread that takes session i's lock as the control plane does, while a pass of the
 * scheduler is in flight: tx_video_session_get(). in() waits up to wait_us for it to
 * hold the session; put() ends the pass, joins the thread and unlocks. */
int ut_trs_sch_writer_start(ut_trs_sch* sch, int i);
bool ut_trs_sch_writer_in(ut_trs_sch* sch, uint32_t wait_us);
void ut_trs_sch_writer_put(ut_trs_sch* sch);
/* st20_tx_get_session_stats() of session i, from the scheduler's thread */
int ut_trs_sch_get_stats(ut_trs_sch* sch, int i);
/* slot i holds no session, as after a session was freed */
void ut_trs_sch_empty_slot(ut_trs_sch* sch, int i);
/* locks session i's slot, as the stats thread does, or unlocks it */
void ut_trs_sch_lock(ut_trs_sch* sch, int i, bool lock);

/* ut_trs_wire() of a pad */
#define UT_TRS_WIRE_PAD (UINT32_MAX - 1)

/* Frames mode: frames of total_pkts pkts reach the ring as tv_tasklet_frame() builds
 * them, bulk pkts at a time, dummies past a frame's end. Pkt 0 is due hold_ns after its
 * bulk is queued, or long past when hold_ns is 0. */
struct ut_trs_frames_case {
  unsigned int bulk;
  int total_pkts;
  int frames;
  float pad_interval;
  uint64_t hold_ns;
  uint16_t accept_limit; /* most pkts a burst takes, 0 = all */
  uint32_t fail_every;   /* every fail_every-th burst call takes none, 0 = never */
  /* the last lead pkts of an earlier frame precede frame 0 in its first bulk, as an RTP
   * level timestamp change mid-bulk leaves them, so frame 0's bulks are not 4-aligned */
  unsigned int lead;
  bool redundant; /* 2022-7: both legs get the frames, each its own ring and wire */
};
/* runs the RL tasklet until every frame is out; < 0 if it stops short */
int ut_trs_run_frames(ut_trs_ctx* ctx, const struct ut_trs_frames_case* c);
/* logs the wire, as frames mode does */
int ut_trs_log_wire(ut_trs_ctx* ctx);
/* what the bursts took, in order: a pkt's index in its frame, or UT_TRS_WIRE_PAD */
uint32_t ut_trs_wire_count(const ut_trs_ctx* ctx);
uint32_t ut_trs_wire(const ut_trs_ctx* ctx, uint32_t pos);
/* the wire of a leg */
uint32_t ut_trs_wire_count_port(const ut_trs_ctx* ctx, int port);
uint32_t ut_trs_wire_port(const ut_trs_ctx* ctx, int port, uint32_t pos);
uint64_t ut_trs_wire_tsc(const ut_trs_ctx* ctx, uint32_t pos);
uint64_t ut_trs_frame_target(const ut_trs_ctx* ctx, int frame);
unsigned int ut_trs_frame_pkts_in_use(const ut_trs_ctx* ctx);

#ifdef __cplusplus
}
#endif

#endif /* _ST_VIDEO_TRANSMITTER_HARNESS_H_ */
