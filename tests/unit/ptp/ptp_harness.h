/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the PTP servo / delta-adjustment unit tests.
 *
 * The harness wraps a single `struct mt_ptp_impl` driven entirely
 * in-process: `no_timesync` defaults to true, which bypasses every
 * `rte_eth_timesync_*` call in favour of the `no_timesync_delta`
 * accumulator, so the PI servo and delta bookkeeping run on their own. The
 * t3 and user-sync tests clear it, which lets the production wrappers run
 * against harness mocks of `rte_eth_timesync_*`. Both paths run with no
 * NIC, no hugepages, and no real PHC.
 *
 * Only an opaque typedef plus plain C declarations are exposed here so
 * the header is safe to include from the C++ gtest translation units; no
 * MTL-internal header is pulled in.
 */

#ifndef _UT_PTP_HARNESS_H_
#define _UT_PTP_HARNESS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirror of the production `enum servo_state` ordinals (UNLOCKED=0,
 * JUMP=1, LOCKED=2) so the C++ tests can assert state transitions
 * without including the internal enum. */
#define UT_PTP_SERVO_UNLOCKED 0
#define UT_PTP_SERVO_JUMP 1
#define UT_PTP_SERVO_LOCKED 2

/* The NIC RX timestamp offload of port P: off, on for the sessions
 * (MTL_FLAG_ENABLE_HW_TIMESTAMP), or on for the PTP t2 only. */
#define UT_PTP_RX_TS_OFF 0
#define UT_PTP_RX_TS_SESSIONS 1
#define UT_PTP_RX_TS_PTP 2

typedef struct ut_ptp_ctx ut_ptp_ctx;

/* Initialise the shared DPDK EAL (idempotent). Returns 0 on success. */
int ut_ptp_init(void);

/* Create a zeroed PTP context (no_timesync=true, coefficient=1.0,
 * feature bit clear, phc2sys inactive). Caller frees with ut_ptp_destroy. */
ut_ptp_ctx* ut_ptp_create(void);
void ut_ptp_destroy(ut_ptp_ctx* ctx);

/* ── setters ──────────────────────────────────────────────────────────── */
void ut_ptp_set_phc2sys_active(ut_ptp_ctx* ctx, bool active);
void ut_ptp_set_t1(ut_ptp_ctx* ctx, uint64_t t1);
void ut_ptp_set_t2(ut_ptp_ctx* ctx, uint64_t t2);
void ut_ptp_set_t3(ut_ptp_ctx* ctx, uint64_t t3);
void ut_ptp_set_t4(ut_ptp_ctx* ctx, uint64_t t4);
/* Drive the async t3 read state directly. */
void ut_ptp_set_t3_sequence_id(ut_ptp_ctx* ctx, uint16_t seq);
void ut_ptp_set_t3_pending(ut_ptp_ctx* ctx, bool pending, uint16_t pending_seq);
void ut_ptp_set_t3_deadline_ns(ut_ptp_ctx* ctx, uint64_t deadline_ns);
/* Return value forced from the mocked rte_eth_timesync_read_tx_timestamp when
 * no_timesync=false (default 0). Negative simulates a not-yet-ready tx ts. */
void ut_ptp_set_read_tx_ret(int ret);
/* Timestamp (ns) the mocked read returns on success (default 0). */
void ut_ptp_set_read_tx_ns(uint64_t ns);
/* Timestamp (ns) the mocked rte_eth_timesync_read_rx_timestamp returns (default 0). */
void ut_ptp_set_read_rx_ns(uint64_t ns);
/* Return value of the mocked rte_eth_timesync_read_rx_timestamp (default 0). */
void ut_ptp_set_read_rx_ret(int ret);
/* One of UT_PTP_RX_TS_*. */
void ut_ptp_set_rx_timestamp(ut_ptp_ctx* ctx, int rx_ts);
/* Default is true (NIC bypassed). Set false to let the production wrappers call
 * `rte_eth_timesync_*`; the tx and rx timestamp reads resolve to harness stubs. */
void ut_ptp_set_no_timesync(ut_ptp_ctx* ctx, bool no_timesync);
void ut_ptp_set_coefficient(ut_ptp_ctx* ctx, double coefficient);
void ut_ptp_set_calibrate_t2_t3(ut_ptp_ctx* ctx, bool calibrate);
void ut_ptp_set_expect_t2_t1_delta_avg(ut_ptp_ctx* ctx, int32_t avg);
void ut_ptp_set_expect_t4_t3_delta_avg(ut_ptp_ctx* ctx, int32_t avg);
/* Return values of the mocked rte_eth_timesync_read_time and _adjust_time (default 0). */
void ut_ptp_set_read_time_ret(int ret);
void ut_ptp_set_adjust_time_ret(int ret);
void ut_ptp_set_delta_result_cnt(ut_ptp_ctx* ctx, uint64_t cnt);
void ut_ptp_set_tsn_pacing(ut_ptp_ctx* ctx);
void ut_ptp_set_last_sync_ts(ut_ptp_ctx* ctx, uint64_t last_sync_ts);
void ut_ptp_set_raw_time(uint64_t raw_ns);
/* The mocked NIC PHC, moved only by rte_eth_timesync_adjust_time(). Lets a test
 * assert the hardware clock really was stepped, not just that the reported
 * timestamp is unchanged. */
uint64_t ut_ptp_get_raw_time(void);
void ut_ptp_set_user_time(ut_ptp_ctx* ctx, uint64_t user_ns);

/* ── exercise the production code under test ──────────────────────────── */
void ut_ptp_adjust_delta(ut_ptp_ctx* ctx, int64_t delta, bool error_correct);
void ut_ptp_sync_from_user(ut_ptp_ctx* ctx);
/* Same, but on the no_timesync path: the NIC PHC is never adjusted and the
 * correction lands in the software no_timesync_delta accumulator instead. */
void ut_ptp_sync_from_user_no_timesync(ut_ptp_ctx* ctx);
uint64_t ut_ptp_mbuf_time_stamp(ut_ptp_ctx* ctx, uint64_t raw_ns);
/* Run the static delay_req tx-timestamp (t3) alarm handler. */
void ut_ptp_run_t3_handler(ut_ptp_ctx* ctx);
/* The mbuf pool of the delay_req; the stub sys queue sends each burst and counts it. */
void ut_ptp_set_tx_pool(ut_ptp_ctx* ctx);
int ut_ptp_tx_bursts(void);
void ut_ptp_run_delay_req_task(ut_ptp_ctx* ctx);
void ut_ptp_result_reset(ut_ptp_ctx* ctx);
void ut_ptp_set_flags(ut_ptp_ctx* ctx, uint64_t flags);
/* The static ptp_shared_memory_init() and ptp_uinit() of MTL_FLAG_PTP_SHARED_MEMORY; the
 * time of the port. */
int ut_ptp_shared_memory_init(ut_ptp_ctx* ctx);
void ut_ptp_uinit(ut_ptp_ctx* ctx);
bool ut_ptp_has_shared_memory(const ut_ptp_ctx* ctx);
uint64_t ut_ptp_time(ut_ptp_ctx* ctx);
/* The same for one port of ctx: MTL_PORT_P is the port of ctx, and each other port
 * shares its impl, as the ports of one mtl_init() do. */
int ut_ptp_shared_memory_init_port(ut_ptp_ctx* ctx, int port);
void ut_ptp_uinit_port(ut_ptp_ctx* ctx, int port);
const void* ut_ptp_shared_memory_of_port(const ut_ptp_ctx* ctx, int port);
uint64_t ut_ptp_time_of_port(ut_ptp_ctx* ctx, int port);
void ut_ptp_stat_dump_port(ut_ptp_ctx* ctx, int port);
/* The mt_ptp_shared_memory_open() and _close() calls since ut_ptp_create(). */
int ut_ptp_shared_memory_opens(void);
int ut_ptp_shared_memory_closes(void);
int ut_ptp_wait_stable(ut_ptp_ctx* ctx);
/* Run the static single-owner completion attempt for the current cycle. */
void ut_ptp_try_complete_result(ut_ptp_ctx* ctx);
/* Run the static ptp_parse_result() on the current t1..t4; its return value. */
int ut_ptp_parse_result(ut_ptp_ctx* ctx);
uint64_t ut_ptp_read_time(ut_ptp_ctx* ctx);
void ut_ptp_stat_dump(ut_ptp_ctx* ctx);
/* Capture each MTL log line from start to stop; the text and the ERR-level line count. */
void ut_ptp_log_start(void);
void ut_ptp_log_stop(void);
const char* ut_ptp_log_text(void);
int ut_ptp_log_errs(void);

/* Parse len bytes of an L2 PTP message whose last byte is the last before a PROT_NONE
 * page; mt_ptp_parse()'s return value. */
int ut_ptp_parse(ut_ptp_ctx* ctx, const uint8_t* msg, size_t len);
/* Parse an L2 sync of the master from an mbuf whose RX timestamp dynfield holds
 * stamp_ns, with the timestamp flag set only when stamped; mt_ptp_parse()'s return. */
int ut_ptp_parse_sync(ut_ptp_ctx* ctx, uint64_t stamp_ns, bool stamped);
/* Hand a frame placed likewise to the static PTP RX queue handler; its return value. */
int ut_ptp_rxq_handle(ut_ptp_ctx* ctx, const uint8_t* frame, size_t len);
void ut_ptp_set_master_initialized(ut_ptp_ctx* ctx, bool initialized);
/* The sequence id of the last sync, which a follow_up must carry. */
void ut_ptp_set_t2_sequence_id(ut_ptp_ctx* ctx, uint16_t seq);
/* The port id a delay_resp must name, clock identity then port number as on the wire. */
void ut_ptp_set_our_port_id(ut_ptp_ctx* ctx, const uint8_t id[10]);
bool ut_ptp_master_initialized(const ut_ptp_ctx* ctx);

/* Direct wrapper over the static `pi_sample`. Operates on the context's
 * own servo. Returns ppb; writes the resulting servo state ordinal to
 * `*out_state` when non-NULL. */
double ut_pi_sample(ut_ptp_ctx* ctx, double offset, double local_ts, int* out_state);

/* Pure-function wrappers. */
/* The SetSystemTimeAdjustmentPrecise() value of a system clock ppb faster than the
 * increment nominal; *residue carries the rounding to the next call. */
uint64_t ut_ptp_win_time_adjustment(uint64_t nominal, double ppb, double* residue);
uint64_t ut_ptp_correct_ts(ut_ptp_ctx* ctx, uint64_t ts);
/* Host-order seconds/ns are packed into a network-order tmstamp and fed
 * through the production `ptp_net_tmstamp_to_ns`. */
uint64_t ut_ptp_net_tmstamp_to_ns(uint16_t sec_msb, uint32_t sec_lsb, uint32_t ns);

/* ── getters ──────────────────────────────────────────────────────────── */
int64_t ut_ptp_no_timesync_delta(const ut_ptp_ctx* ctx);
int64_t ut_ptp_stat_delta_min(const ut_ptp_ctx* ctx);
int64_t ut_ptp_stat_delta_max(const ut_ptp_ctx* ctx);
int32_t ut_ptp_stat_delta_cnt(const ut_ptp_ctx* ctx);
uint64_t ut_ptp_delta_result_cnt(const ut_ptp_ctx* ctx);
bool ut_ptp_locked(const ut_ptp_ctx* ctx);
uint16_t ut_ptp_stat_sync_keep(const ut_ptp_ctx* ctx);
int ut_ptp_servo_count(const ut_ptp_ctx* ctx);
double ut_ptp_servo_drift(const ut_ptp_ctx* ctx);
uint64_t ut_ptp_t1(const ut_ptp_ctx* ctx);
uint64_t ut_ptp_t2(const ut_ptp_ctx* ctx);
uint64_t ut_ptp_t3(const ut_ptp_ctx* ctx);
uint64_t ut_ptp_t4(const ut_ptp_ctx* ctx);
bool ut_ptp_t3_pending(const ut_ptp_ctx* ctx);
int32_t ut_ptp_stat_t3_timeout(const ut_ptp_ctx* ctx);
uint32_t ut_ptp_t3_timeout_in_a_row(const ut_ptp_ctx* ctx);
bool ut_ptp_t3_no_tx_ts_reported(const ut_ptp_ctx* ctx);
uint32_t ut_ptp_t3_no_tx_ts_limit(void);
bool ut_ptp_no_timesync(const ut_ptp_ctx* ctx);
bool ut_ptp_calibrate_t2_t3(const ut_ptp_ctx* ctx);
/* the time of the port now: the PHC, or the TSC plus no_timesync_delta */
uint64_t ut_ptp_now(ut_ptp_ctx* ctx);
int32_t ut_ptp_result_claimed(const ut_ptp_ctx* ctx);
int32_t ut_ptp_expect_result_avg(const ut_ptp_ctx* ctx);
int32_t ut_ptp_expect_t2_t1_delta_avg(const ut_ptp_ctx* ctx);
int32_t ut_ptp_expect_t4_t3_delta_avg(const ut_ptp_ctx* ctx);

#ifdef __cplusplus
}
#endif

#endif /* _UT_PTP_HARNESS_H_ */
