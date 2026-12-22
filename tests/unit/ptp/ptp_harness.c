/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for the PTP servo / delta-adjustment unit tests.
 *
 * Includes the production mt_ptp.c directly so that the file-local static
 * functions (pi_sample, ptp_adjust_delta, ptp_correct_ts,
 * ptp_net_tmstamp_to_ns, ...) become visible in this translation unit.
 * Non-static symbols duplicate those in libmtl; this object's definition
 * preempts the shared library's. USDT is disabled to avoid probe-semaphore
 * link references.
 */

/* mt_main.h defines _GNU_SOURCE, but ut_common.h pulls system headers first;
 * define it here so struct timex / clock_adjtime are exposed to mt_ptp.c. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#ifdef WINDOWSENV
/* ntohl comes from winsock2.h; mt_ptp.c calls clock_adjtime on Linux only */
#include <win_posix.h>
#else
#include <arpa/inet.h>
#include <sys/timex.h>
#endif

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "datapath/mt_queue.h"

static uint16_t ut_ptp_sys_tx_burst(struct mtl_main_impl* impl, enum mtl_port port,
                                    struct rte_mbuf** tx_pkts, uint16_t nb_pkts);

#include "mt_ptp_shared_memory.h"
int ut_ptp_shared_memory_open_counted(struct mt_ptp_shared_memory_ctx** out);
void ut_ptp_shared_memory_close_counted(struct mt_ptp_shared_memory_ctx* ctx);

#define mt_sys_queue_tx_burst ut_ptp_sys_tx_burst
#define mt_ptp_shared_memory_open ut_ptp_shared_memory_open_counted
#define mt_ptp_shared_memory_close ut_ptp_shared_memory_close_counted
#include "mt_ptp.c"
#undef mt_ptp_shared_memory_close
#undef mt_ptp_shared_memory_open
#undef mt_sys_queue_tx_burst

/* ── opaque context ───────────────────────────────────────────────────── */

struct ut_ptp_ctx {
  struct mtl_main_impl impl;
  struct mt_ptp_impl ptp;
  struct mt_ptp_impl ports[MTL_PORT_MAX]; /* each port but MTL_PORT_P */
  uint64_t user_time_ns;
};

/* pull in the public header after the struct so the opaque typedef resolves */
#include "ptp/ptp_harness.h"

struct ut_timestamp_mbuf {
  struct rte_mbuf mbuf;
  rte_mbuf_timestamp_t timestamp;
};

static int ut_g_read_tx_ret = 0;
static uint64_t ut_g_read_tx_ns = 0;
static uint64_t ut_g_read_rx_ns = 0;
static int ut_g_read_rx_ret = 0;
static uint64_t ut_g_raw_time_ns = 0;
static int ut_g_read_time_ret = 0;
static int ut_g_adjust_time_ret = 0;
static int ut_g_tx_bursts = 0;
static int ut_g_shared_memory_opens = 0;
static int ut_g_shared_memory_closes = 0;

int ut_ptp_shared_memory_open_counted(struct mt_ptp_shared_memory_ctx** out) {
  ut_g_shared_memory_opens++;
  return mt_ptp_shared_memory_open(out);
}

void ut_ptp_shared_memory_close_counted(struct mt_ptp_shared_memory_ctx* ctx) {
  ut_g_shared_memory_closes++;
  mt_ptp_shared_memory_close(ctx);
}

int ut_ptp_shared_memory_opens(void) {
  return ut_g_shared_memory_opens;
}

int ut_ptp_shared_memory_closes(void) {
  return ut_g_shared_memory_closes;
}

/* sends each packet: frees it and counts the burst */
static uint16_t ut_ptp_sys_tx_burst(struct mtl_main_impl* impl, enum mtl_port port,
                                    struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(port);
  rte_pktmbuf_free_bulk(tx_pkts, nb_pkts);
  ut_g_tx_bursts++;
  return nb_pkts;
}

int ut_ptp_tx_bursts(void) {
  return ut_g_tx_bursts;
}

int rte_eth_timesync_read_time(uint16_t port_id, struct timespec* timestamp) {
  (void)port_id;
  timestamp->tv_sec = ut_g_raw_time_ns / NS_PER_S;
  timestamp->tv_nsec = ut_g_raw_time_ns % NS_PER_S;
  return ut_g_read_time_ret;
}

int rte_eth_timesync_adjust_time(uint16_t port_id, int64_t delta) {
  (void)port_id;
  if (ut_g_adjust_time_ret) return ut_g_adjust_time_ret;
  ut_g_raw_time_ns += delta;
  return 0;
}

int rte_eth_timesync_read_tx_timestamp(uint16_t port_id, struct timespec* timestamp) {
  (void)port_id;
  if (timestamp) {
    timestamp->tv_sec = ut_g_read_tx_ns / NS_PER_S;
    timestamp->tv_nsec = ut_g_read_tx_ns % NS_PER_S;
  }
  return ut_g_read_tx_ret;
}

int rte_eth_timesync_read_rx_timestamp(uint16_t port_id, struct timespec* timestamp,
                                       uint32_t flags) {
  (void)port_id;
  (void)flags;
  if (ut_g_read_rx_ret) return ut_g_read_rx_ret;
  timestamp->tv_sec = (time_t)(ut_g_read_rx_ns / NS_PER_S);
  timestamp->tv_nsec = (long)(ut_g_read_rx_ns % NS_PER_S);
  return 0;
}

void ut_ptp_set_read_tx_ret(int ret) {
  ut_g_read_tx_ret = ret;
}

void ut_ptp_set_read_tx_ns(uint64_t ns) {
  ut_g_read_tx_ns = ns;
}

void ut_ptp_set_read_time_ret(int ret) {
  ut_g_read_time_ret = ret;
}

void ut_ptp_set_adjust_time_ret(int ret) {
  ut_g_adjust_time_ret = ret;
}

static char ut_g_log_text[16384];
static size_t ut_g_log_len;
static int ut_g_log_errs;

static void ut_ptp_log_printer(enum mtl_log_level level, const char* format, ...) {
  va_list args;
  int n;

  if (level == MTL_LOG_LEVEL_ERR) ut_g_log_errs++;
  if (ut_g_log_len >= sizeof(ut_g_log_text) - 1) return;
  va_start(args, format);
  n = vsnprintf(ut_g_log_text + ut_g_log_len, sizeof(ut_g_log_text) - ut_g_log_len,
                format, args);
  va_end(args);
  if (n > 0) ut_g_log_len = RTE_MIN(ut_g_log_len + n, sizeof(ut_g_log_text) - 1);
}

void ut_ptp_log_start(void) {
  ut_g_log_text[0] = '\0';
  ut_g_log_len = 0;
  ut_g_log_errs = 0;
  mtl_set_log_printer(ut_ptp_log_printer);
}

void ut_ptp_log_stop(void) {
  mtl_set_log_printer(NULL);
}

const char* ut_ptp_log_text(void) {
  return ut_g_log_text;
}

int ut_ptp_log_errs(void) {
  return ut_g_log_errs;
}

void ut_ptp_set_read_rx_ns(uint64_t ns) {
  ut_g_read_rx_ns = ns;
}

void ut_ptp_set_read_rx_ret(int ret) {
  ut_g_read_rx_ret = ret;
}

void ut_ptp_set_rx_timestamp(ut_ptp_ctx* ctx, int rx_ts) {
  uint32_t* feature = &ctx->impl.inf[MTL_PORT_P].feature;

  *feature &= ~(MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP | MT_IF_FEATURE_PTP_RX_TIMESTAMP);
  if (rx_ts == UT_PTP_RX_TS_SESSIONS) *feature |= MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP;
  if (rx_ts == UT_PTP_RX_TS_PTP) *feature |= MT_IF_FEATURE_PTP_RX_TIMESTAMP;
  ctx->impl.dynfield_offset = offsetof(struct ut_timestamp_mbuf, timestamp);
  ctx->impl.dyn_rx_timestamp_flag = ut_hw_rx_timestamp_flag();
}

/* ── init ─────────────────────────────────────────────────────────────── */

int ut_ptp_init(void) {
  return ut_eal_init();
}

/* ── create / destroy ─────────────────────────────────────────────────── */

ut_ptp_ctx* ut_ptp_create(void) {
  ut_ptp_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  /* these mocks are process-global; reset them so a test that reads one without
   * seeding it cannot inherit the previous test's value */
  ut_g_read_tx_ret = 0;
  ut_g_read_tx_ns = 0;
  ut_g_read_rx_ns = 0;
  ut_g_read_rx_ret = 0;
  ut_g_raw_time_ns = 0;
  ut_g_read_time_ret = 0;
  ut_g_adjust_time_ret = 0;
  ut_g_tx_bursts = 0;
  ut_g_shared_memory_opens = 0;
  ut_g_shared_memory_closes = 0;

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.tsc_hz = rte_get_tsc_hz();

  ctx->ptp.impl = &ctx->impl;
  ctx->ptp.port = MTL_PORT_P;
  ctx->ptp.port_id = 0;
  ctx->ptp.no_timesync = true;
  ctx->ptp.coefficient = 1.0;

  /* feature bit lives on the per-interface descriptor reached via mt_if() */
  ctx->impl.inf[MTL_PORT_P].feature = 0;
  return ctx;
}

void ut_ptp_destroy(ut_ptp_ctx* ctx) {
  rte_eal_alarm_cancel(ptp_delay_req_handler, &ctx->ptp);
  rte_eal_alarm_cancel(ptp_delay_req_read_tx_time_handler, &ctx->ptp);
  free(ctx);
}

/* ── setters ──────────────────────────────────────────────────────────── */

void ut_ptp_set_phc2sys_active(ut_ptp_ctx* ctx, bool active) {
  ctx->ptp.phc2sys_active = active;
}

void ut_ptp_set_t1(ut_ptp_ctx* ctx, uint64_t t1) {
  ctx->ptp.t1 = t1;
}

void ut_ptp_set_t2(ut_ptp_ctx* ctx, uint64_t t2) {
  ctx->ptp.t2 = t2;
}

void ut_ptp_set_t3(ut_ptp_ctx* ctx, uint64_t t3) {
  ctx->ptp.t3 = t3;
}

void ut_ptp_set_t4(ut_ptp_ctx* ctx, uint64_t t4) {
  ctx->ptp.t4 = t4;
}

void ut_ptp_set_t3_sequence_id(ut_ptp_ctx* ctx, uint16_t seq) {
  ctx->ptp.t3_sequence_id = seq;
}

void ut_ptp_set_t3_pending(ut_ptp_ctx* ctx, bool pending, uint16_t pending_seq) {
  ctx->ptp.t3_pending = pending;
  ctx->ptp.t3_pending_seq = pending_seq;
}

void ut_ptp_set_t3_deadline_ns(ut_ptp_ctx* ctx, uint64_t deadline_ns) {
  ctx->ptp.t3_deadline_ns = deadline_ns;
}

void ut_ptp_set_no_timesync(ut_ptp_ctx* ctx, bool no_timesync) {
  ctx->ptp.no_timesync = no_timesync;
}

void ut_ptp_set_coefficient(ut_ptp_ctx* ctx, double coefficient) {
  ctx->ptp.coefficient = coefficient;
}

void ut_ptp_set_calibrate_t2_t3(ut_ptp_ctx* ctx, bool calibrate) {
  ctx->ptp.calibrate_t2_t3 = calibrate;
}

void ut_ptp_set_expect_t2_t1_delta_avg(ut_ptp_ctx* ctx, int32_t avg) {
  ctx->ptp.expect_t2_t1_delta_avg = avg;
}

void ut_ptp_set_expect_t4_t3_delta_avg(ut_ptp_ctx* ctx, int32_t avg) {
  ctx->ptp.expect_t4_t3_delta_avg = avg;
}

void ut_ptp_set_delta_result_cnt(ut_ptp_ctx* ctx, uint64_t cnt) {
  ctx->ptp.delta_result_cnt = cnt;
}

void ut_ptp_set_tsn_pacing(ut_ptp_ctx* ctx) {
  ctx->impl.inf[MTL_PORT_P].tx_pacing_way = ST21_TX_PACING_WAY_TSN;
}

void ut_ptp_set_last_sync_ts(ut_ptp_ctx* ctx, uint64_t last_sync_ts) {
  ctx->ptp.last_sync_ts = last_sync_ts;
}

void ut_ptp_set_raw_time(uint64_t raw_ns) {
  ut_g_raw_time_ns = raw_ns;
}

uint64_t ut_ptp_get_raw_time(void) {
  return ut_g_raw_time_ns;
}

static uint64_t ut_ptp_from_user(struct mtl_main_impl* impl, enum mtl_port port) {
  ut_ptp_ctx* ctx = impl->user_para.priv;
  MTL_MAY_UNUSED(port);
  return ctx->user_time_ns;
}

void ut_ptp_set_user_time(ut_ptp_ctx* ctx, uint64_t user_ns) {
  ctx->user_time_ns = user_ns;
  ctx->impl.user_para.priv = ctx;
  ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn = ut_ptp_from_user;
}

/* ── code under test ──────────────────────────────────────────────────── */

void ut_ptp_adjust_delta(ut_ptp_ctx* ctx, int64_t delta, bool error_correct) {
  ptp_adjust_delta(&ctx->ptp, delta, error_correct);
}

void ut_ptp_sync_from_user(ut_ptp_ctx* ctx) {
  ctx->ptp.no_timesync = false;
  ptp_sync_from_user(&ctx->impl, &ctx->ptp);
}

void ut_ptp_sync_from_user_no_timesync(ut_ptp_ctx* ctx) {
  ctx->ptp.no_timesync = true;
  ptp_sync_from_user(&ctx->impl, &ctx->ptp);
}

uint64_t ut_ptp_mbuf_time_stamp(ut_ptp_ctx* ctx, uint64_t raw_ns) {
  struct ut_timestamp_mbuf timestamp_mbuf;
  /* not = {0}: mingw-w64 GCC sees an excess element of the zero-length rte_mbuf marker */
  memset(&timestamp_mbuf, 0, sizeof(timestamp_mbuf));

  ctx->impl.ptp[MTL_PORT_P] = &ctx->ptp;
  ctx->impl.dynfield_offset = offsetof(struct ut_timestamp_mbuf, timestamp);
  ctx->impl.dyn_rx_timestamp_flag = ut_hw_rx_timestamp_flag();
  ctx->impl.inf[MTL_PORT_P].feature |= MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP;
  timestamp_mbuf.mbuf.ol_flags |= ctx->impl.dyn_rx_timestamp_flag;
  timestamp_mbuf.timestamp = raw_ns;
  return mt_mbuf_time_stamp(&ctx->impl, &timestamp_mbuf.mbuf, MTL_PORT_P);
}

void ut_ptp_run_t3_handler(ut_ptp_ctx* ctx) {
  ptp_delay_req_read_tx_time_handler(&ctx->ptp);
}

void ut_ptp_set_tx_pool(ut_ptp_ctx* ctx) {
  static struct rte_mempool* pool;
  if (!pool)
    pool = rte_pktmbuf_pool_create("ut_ptp_tx_pool", 63, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE,
                                   SOCKET_ID_ANY);
  ctx->ptp.mbuf_pool = pool;
  ctx->impl.inf[MTL_PORT_P].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD; /* MAC of the inf */
}

void ut_ptp_run_delay_req_task(ut_ptp_ctx* ctx) {
  ptp_delay_req_task(&ctx->ptp);
}

void ut_ptp_set_flags(ut_ptp_ctx* ctx, uint64_t flags) {
  ctx->impl.user_para.flags = flags;
}

static uint64_t ut_ptp_user_time(void* priv) {
  (void)priv;
  return 1;
}

void ut_ptp_set_hw_rx_timestamp(ut_ptp_ctx* ctx, bool timesync) {
  uint32_t* feature = &ctx->impl.inf[MTL_PORT_P].feature;

  *feature |= MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP;
  if (timesync) *feature |= MT_IF_FEATURE_TIMESYNC;
}

void ut_ptp_set_user_time_fn(ut_ptp_ctx* ctx) {
  ctx->impl.user_para.ptp_get_time_fn = ut_ptp_user_time;
}

int ut_ptp_shared_memory_init(ut_ptp_ctx* ctx) {
  return ut_ptp_shared_memory_init_port(ctx, MTL_PORT_P);
}

void ut_ptp_uinit(ut_ptp_ctx* ctx) {
  ptp_uinit(&ctx->impl, &ctx->ptp);
}

static struct mt_ptp_impl* ut_ptp_port(ut_ptp_ctx* ctx, int port) {
  return port == MTL_PORT_P ? &ctx->ptp : &ctx->ports[port];
}

int ut_ptp_shared_memory_init_port(ut_ptp_ctx* ctx, int port) {
  struct mt_ptp_impl* ptp = ut_ptp_port(ctx, port);

  ptp->impl = &ctx->impl;
  ptp->port = port;
  ctx->impl.ptp[port] = ptp;
  return ptp_shared_memory_init(&ctx->impl, ptp, port);
}

void ut_ptp_uinit_port(ut_ptp_ctx* ctx, int port) {
  ptp_uinit(&ctx->impl, ut_ptp_port(ctx, port));
}

const void* ut_ptp_shared_memory_of_port(const ut_ptp_ctx* ctx, int port) {
  return ut_ptp_port((ut_ptp_ctx*)ctx, port)->shared_memory;
}

uint64_t ut_ptp_time_of_port(ut_ptp_ctx* ctx, int port) {
  return mt_get_ptp_time(&ctx->impl, port);
}

void ut_ptp_stat_dump_port(ut_ptp_ctx* ctx, int port) {
  struct mt_ptp_impl* ptp = ut_ptp_port(ctx, port);

  ptp->active = true;
  ptp_stat(ptp);
}

bool ut_ptp_has_shared_memory(const ut_ptp_ctx* ctx) {
  return ctx->ptp.shared_memory != NULL;
}

uint64_t ut_ptp_time(ut_ptp_ctx* ctx) {
  return mt_get_ptp_time(&ctx->impl, MTL_PORT_P);
}

int ut_ptp_wait_stable(ut_ptp_ctx* ctx) {
  return mt_ptp_wait_stable(&ctx->impl, MTL_PORT_P, 0);
}

void ut_ptp_result_reset(ut_ptp_ctx* ctx) {
  ptp_result_reset(&ctx->ptp);
}

void ut_ptp_try_complete_result(ut_ptp_ctx* ctx) {
  ptp_try_complete_result(&ctx->ptp);
}

int ut_ptp_parse_result(ut_ptp_ctx* ctx) {
  return ptp_parse_result(&ctx->ptp);
}

uint64_t ut_ptp_read_time(ut_ptp_ctx* ctx) {
  return ptp_get_raw_time(&ctx->ptp);
}

void ut_ptp_stat_dump(ut_ptp_ctx* ctx) {
  ctx->impl.ptp[MTL_PORT_P] = &ctx->ptp;
  if (!ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn)
    ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn = ptp_from_eth;
  ctx->ptp.active = true;
  ptp_stat(&ctx->ptp);
}

int ut_ptp_parse(ut_ptp_ctx* ctx, const uint8_t* msg, size_t len) {
  uint8_t* hdr = ut_guarded_copy(msg, len);
  struct rte_mbuf m;
  memset(&m, 0, sizeof(m));
  ctx->ptp.active = true;
  int ret = mt_ptp_parse(&ctx->ptp, (struct mt_ptp_header*)hdr, len, false, MT_PTP_L2, &m,
                         NULL);
  ut_guarded_free(hdr, len);
  return ret;
}

int ut_ptp_parse_sync(ut_ptp_ctx* ctx, uint64_t stamp_ns, bool stamped) {
  struct mt_ptp_sync_msg msg;
  struct ut_timestamp_mbuf timestamp_mbuf = {0};

  memset(&msg, 0, sizeof(msg));
  msg.hdr.message_type = PTP_SYNC;
  msg.hdr.version = 2;
  timestamp_mbuf.timestamp = stamp_ns;
  if (stamped) timestamp_mbuf.mbuf.ol_flags |= ctx->impl.dyn_rx_timestamp_flag;
  ctx->ptp.active = true;
  ctx->ptp.master_initialized = true;
  return mt_ptp_parse(&ctx->ptp, &msg.hdr, sizeof(msg), false, MT_PTP_L2,
                      &timestamp_mbuf.mbuf, NULL);
}

int ut_ptp_rxq_handle(ut_ptp_ctx* ctx, const uint8_t* frame, size_t len) {
  uint8_t* data = ut_guarded_copy(frame, len);
  struct rte_mbuf m;
  memset(&m, 0, sizeof(m));
  m.buf_addr = data;
  m.data_len = len;
  m.pkt_len = len;
  m.nb_segs = 1;
  ctx->ptp.active = true;
  int ret = ptp_rxq_mbuf_handle(&ctx->ptp, &m);
  ut_guarded_free(data, len);
  return ret;
}

void ut_ptp_set_master_initialized(ut_ptp_ctx* ctx, bool initialized) {
  ctx->ptp.master_initialized = initialized;
}

void ut_ptp_set_t2_sequence_id(ut_ptp_ctx* ctx, uint16_t seq) {
  ctx->ptp.t2_sequence_id = htons(seq);
}

void ut_ptp_set_our_port_id(ut_ptp_ctx* ctx, const uint8_t id[10]) {
  memcpy(&ctx->ptp.our_port_id, id, sizeof(ctx->ptp.our_port_id));
}

bool ut_ptp_master_initialized(const ut_ptp_ctx* ctx) {
  return ctx->ptp.master_initialized;
}

double ut_pi_sample(ut_ptp_ctx* ctx, double offset, double local_ts, int* out_state) {
  enum servo_state state = UNLOCKED;
  double ppb = pi_sample(&ctx->ptp.servo, offset, local_ts, &state);
  if (out_state) *out_state = (int)state;
  return ppb;
}

uint64_t ut_ptp_correct_ts(ut_ptp_ctx* ctx, uint64_t ts) {
  return ptp_correct_ts(&ctx->ptp, ts);
}

uint64_t ut_ptp_net_tmstamp_to_ns(uint16_t sec_msb, uint32_t sec_lsb, uint32_t ns) {
  struct mt_ptp_tmstamp ts;
  ts.sec_msb = htons(sec_msb);
  ts.sec_lsb = htonl(sec_lsb);
  ts.ns = htonl(ns);
  return ptp_net_tmstamp_to_ns(&ts);
}

/* ── getters ──────────────────────────────────────────────────────────── */

int64_t ut_ptp_no_timesync_delta(const ut_ptp_ctx* ctx) {
  return ctx->ptp.no_timesync_delta;
}
int64_t ut_ptp_stat_delta_min(const ut_ptp_ctx* ctx) {
  return ctx->ptp.stat_delta_min;
}
int64_t ut_ptp_stat_delta_max(const ut_ptp_ctx* ctx) {
  return ctx->ptp.stat_delta_max;
}
int32_t ut_ptp_stat_delta_cnt(const ut_ptp_ctx* ctx) {
  return ctx->ptp.stat_delta_cnt;
}
uint64_t ut_ptp_delta_result_cnt(const ut_ptp_ctx* ctx) {
  return ctx->ptp.delta_result_cnt;
}
bool ut_ptp_locked(const ut_ptp_ctx* ctx) {
  return ctx->ptp.locked;
}
uint16_t ut_ptp_stat_sync_keep(const ut_ptp_ctx* ctx) {
  return ctx->ptp.stat_sync_keep;
}
int ut_ptp_servo_count(const ut_ptp_ctx* ctx) {
  return ctx->ptp.servo.count;
}
double ut_ptp_servo_drift(const ut_ptp_ctx* ctx) {
  return ctx->ptp.servo.drift;
}
uint64_t ut_ptp_t1(const ut_ptp_ctx* ctx) {
  return ctx->ptp.t1;
}
uint64_t ut_ptp_t2(const ut_ptp_ctx* ctx) {
  return ctx->ptp.t2;
}
uint64_t ut_ptp_t3(const ut_ptp_ctx* ctx) {
  return ctx->ptp.t3;
}
uint64_t ut_ptp_t4(const ut_ptp_ctx* ctx) {
  return ctx->ptp.t4;
}
bool ut_ptp_t3_pending(const ut_ptp_ctx* ctx) {
  return ctx->ptp.t3_pending;
}
int32_t ut_ptp_stat_t3_timeout(const ut_ptp_ctx* ctx) {
  return ctx->ptp.stat_t3_timeout;
}
uint32_t ut_ptp_t3_timeout_in_a_row(const ut_ptp_ctx* ctx) {
  return ctx->ptp.t3_timeout_in_a_row;
}
bool ut_ptp_t3_no_tx_ts_reported(const ut_ptp_ctx* ctx) {
  return ctx->ptp.t3_no_tx_ts_reported;
}
uint32_t ut_ptp_t3_no_tx_ts_limit(void) {
  return MT_PTP_T3_NO_TX_TS_LIMIT;
}
bool ut_ptp_no_timesync(const ut_ptp_ctx* ctx) {
  return ctx->ptp.no_timesync;
}
bool ut_ptp_calibrate_t2_t3(const ut_ptp_ctx* ctx) {
  return ctx->ptp.calibrate_t2_t3;
}
uint64_t ut_ptp_now(ut_ptp_ctx* ctx) {
  return ptp_get_raw_time(&ctx->ptp);
}
int32_t ut_ptp_result_claimed(const ut_ptp_ctx* ctx) {
  return rte_atomic32_read(&ctx->ptp.result_claimed);
}
int32_t ut_ptp_expect_result_avg(const ut_ptp_ctx* ctx) {
  return ctx->ptp.expect_result_avg;
}
int32_t ut_ptp_expect_t2_t1_delta_avg(const ut_ptp_ctx* ctx) {
  return ctx->ptp.expect_t2_t1_delta_avg;
}
int32_t ut_ptp_expect_t4_t3_delta_avg(const ut_ptp_ctx* ctx) {
  return ctx->ptp.expect_t4_t3_delta_avg;
}
