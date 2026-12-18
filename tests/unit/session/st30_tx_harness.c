/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for the ST 2110-30 (audio) TX pacing/timestamp unit tests.
 *
 * Includes the production st_tx_audio_session.c directly so
 * tx_audio_session_tasklet_frame() and the file-local statics it calls
 * (tx_audio_session_sync_pacing, tx_audio_pacing_required_tai,
 * tx_audio_pacing_update_rtp_time_stamp, ...) become visible in this
 * translation unit. Non-static symbols duplicate those in libmtl; this
 * object's definition preempts the shared library's. USDT is disabled to
 * avoid probe-semaphore link references.
 *
 * mt_get_tsc() is mocked with a preprocessor seam instead of any production
 * source change -- see st20_tx_harness.c for the rationale. mt_get_ptp_time()
 * needs no such seam; it dispatches through the pre-existing production
 * ptp_get_time_fn function-pointer field on struct mt_interface.
 */

#include <stdlib.h>
#include <string.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "common/ut_tx_ring.h"
#include "datapath/mt_queue.h"
#include "dev/mt_dev.h"
#include "mt_admin.h"
#include "mt_main.h"
#include "session/st30_tx_harness.h"
#include "st2110/st_tx_audio_session.h"

/* ── opaque context ───────────────────────────────────────────────────── */

struct ut_txa30_ctx {
  struct mtl_main_impl impl;
  struct st_tx_audio_sessions_mgr mgr;
  struct st_tx_audio_session_impl session;
  struct st_frame_trans frame;
  uint8_t frame_data[64];
  uint64_t mock_ptp_ns;
  uint64_t mock_tsc_ns;
  enum st10_timestamp_fmt app_tfmt;
  uint64_t app_timestamp;
  int get_next_frame_calls;
  int notify_frame_done_calls;
  struct st30_tx_frame_meta notify_frame_done_meta;
  uint32_t wire_rtp_timestamps[64];
  int wire_rtp_count;

  /* RL queue model: FIFO of nb_tx_desc descriptors the shaper drains one per
   * rl_desc_ns, a full queue holds the busy burst */
  int rl_queue_tag;
  long double rl_desc_ns;
  long double rl_drain_end_ns;
  uint64_t slept_ns;

  /* ut_txa30_pipe_*(): the session and its transmitter over ut_txr rings */
  bool pipe_on;
  struct ut_txr* pipe_ring[MTL_SESSION_PORT_MAX][ST30_TX_RL_QUEUES_USED];
  struct mt_txq_entry pipe_queue[MTL_SESSION_PORT_MAX][ST30_TX_RL_QUEUES_USED];
  struct st_audio_transmitter_impl pipe_trs;
  struct rte_mempool* pipe_pad_pool;
  struct rte_mbuf* pipe_held[UT_TXA30_PIPE_HOLD_MAX];
  int pipe_held_cnt;
  uint64_t pipe_step;
  uint64_t pipe_first_alloc_fail;
  uint64_t pipe_first_burst_fail;
  /* ut_txa30_pipe_set_link(): bursts may fail; what each leg's ring took since the mark
   */
  bool pipe_link_mode;
  uint64_t pipe_flag_at[MTL_SESSION_PORT_MAX]; /* the poll sets link_down then, 0: none */
  bool pipe_flag_down[MTL_SESSION_PORT_MAX];
  uint64_t pipe_accepted[MTL_SESSION_PORT_MAX];
  int64_t pipe_max_late_ns[MTL_SESSION_PORT_MAX];
  uint16_t pipe_stale_at_up[MTL_SESSION_PORT_MAX];
  uint64_t pipe_last_accept_ns[MTL_SESSION_PORT_MAX];
  uint64_t pipe_min_gap_ns[MTL_SESSION_PORT_MAX];
  uint32_t pipe_last_dip[MTL_SESSION_PORT_MAX];
  struct rte_ether_addr pipe_last_dmac[MTL_SESSION_PORT_MAX];
  uint32_t pipe_expect_dip;
  uint64_t pipe_to_other_dip[MTL_SESSION_PORT_MAX];
  /* ut_txa30_pipe_arp_wait() */
  uint8_t arp_wait_dip[MTL_IP_ADDR_LEN];
  uint64_t arp_wait_ns;
  uint64_t arp_wait_step_ns;
  bool arp_wait_reply;
  bool arp_wait_then_set;
  struct st_tx_dest_info arp_wait_then;
  int arp_waits;
  int arp_waits_locked;
  bool pipe_seq_seen[MTL_SESSION_PORT_MAX];
  uint16_t pipe_last_seq[MTL_SESSION_PORT_MAX];
  int pipe_seq_breaks[MTL_SESSION_PORT_MAX];
  struct st_tx_audio_session_handle_impl pipe_handle;

  bool attach_probe;
  int attach_txq_calls;
};

/* ── mocked time sources ──────────────────────────────────────────────── */

static uint64_t ut_txa30_ptp_time_fn(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)port;
  struct ut_txa30_ctx* ctx = (struct ut_txa30_ctx*)impl; /* impl is ctx's first member */
  return ctx->mock_ptp_ns;
}

static uint64_t ut_txa30_tsc_time_fn(struct mtl_main_impl* impl) {
  struct ut_txa30_ctx* ctx = (struct ut_txa30_ctx*)impl;
  return ctx->mock_tsc_ns;
}

static int ut_txa30_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                   struct st30_tx_frame_meta* meta) {
  struct ut_txa30_ctx* ctx = priv;
  ctx->get_next_frame_calls++;
  *next_frame_idx = 0;
  meta->tfmt = ctx->app_tfmt;
  meta->timestamp = ctx->app_timestamp;
  return 0;
}

static int ut_txa30_notify_frame_done(void* priv, uint16_t frame_idx,
                                      struct st30_tx_frame_meta* meta) {
  struct ut_txa30_ctx* ctx = priv;
  (void)frame_idx;
  ctx->notify_frame_done_calls++;
  ctx->notify_frame_done_meta = *meta;
  return 0;
}

static struct ut_txa30_ctx* ut_txa30_active_ctx;

static long double ut_txa30_rl_queued_desc(struct ut_txa30_ctx* ctx) {
  long double left = ctx->rl_drain_end_ns - ctx->mock_tsc_ns;
  return left > 0 ? left / ctx->rl_desc_ns : 0;
}

static uint16_t ut_txa30_txq_burst_busy(struct mt_txq_entry* entry,
                                        struct rte_mbuf** tx_pkts, uint16_t nb_pkts,
                                        int timeout_ms) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;
  uint16_t nb_desc = mt_if_nb_tx_desc(&ctx->impl, MTL_PORT_P);
  MTL_MAY_UNUSED(entry);
  MTL_MAY_UNUSED(timeout_ms);

  for (uint16_t i = 0; i < nb_pkts; i++) {
    /* the busy burst spins until the shaper frees a descriptor */
    if (ut_txa30_rl_queued_desc(ctx) > nb_desc - 1)
      ctx->mock_tsc_ns =
          (uint64_t)(ctx->rl_drain_end_ns - (nb_desc - 1) * ctx->rl_desc_ns);
    long double start = RTE_MAX(ctx->rl_drain_end_ns, (long double)ctx->mock_tsc_ns);
    ctx->rl_drain_end_ns = start + ctx->rl_desc_ns;
    if (rte_mbuf_refcnt_read(tx_pkts[i]) > 1) rte_mbuf_refcnt_update(tx_pkts[i], -1);
  }
  return nb_pkts;
}

static void ut_txa30_sleep_us(unsigned int us) {
  ut_txa30_active_ctx->mock_tsc_ns += (uint64_t)us * NS_PER_US;
  ut_txa30_active_ctx->slept_ns += (uint64_t)us * NS_PER_US;
}

/* Seam: from here on, calls to mt_get_tsc(), mt_txq_burst_busy() and mt_sleep_us()
 * written inside st_tx_audio_session.c resolve to our mocks instead.
 * st30_tx_get_session_stats()/st30_tx_reset_session_stats() are renamed away too:
 * pipeline/st30p_tx_harness.c already defines its own stub under those exact public
 * names, and this file's #include of the full production .c would otherwise redefine them
 * a second time in the same UnitTest binary. */
static uint16_t ut_txa30_txq_burst(struct mt_txq_entry* entry, struct rte_mbuf** tx_pkts,
                                   uint16_t nb_pkts);
static struct mt_txq_entry* ut_txa30_txq_get(struct mtl_main_impl* impl,
                                             enum mtl_port port,
                                             struct mt_txq_flow* flow);
static int ut_txa30_dst_ip_mac(struct mtl_main_impl* impl, uint8_t dip[MTL_IP_ADDR_LEN],
                               struct rte_ether_addr* ea, enum mtl_port port,
                               int timeout_ms);

#define mt_dst_ip_mac ut_txa30_dst_ip_mac
#define mt_get_tsc ut_txa30_tsc_time_fn
#define mt_txq_get ut_txa30_txq_get
#define mt_txq_burst ut_txa30_txq_burst
#define mt_txq_burst_busy ut_txa30_txq_burst_busy
#define mt_sleep_us ut_txa30_sleep_us
#define st30_tx_get_session_stats ut_txa30_unused_get_session_stats
#define st30_tx_reset_session_stats ut_txa30_unused_reset_session_stats
#include "st2110/st_tx_audio_session.c"
#undef st30_tx_reset_session_stats
#undef st30_tx_get_session_stats
#define st_audio_transmitter_init ut_txa30_unused_transmitter_init
#define st_audio_transmitter_uinit ut_txa30_unused_transmitter_uinit
#include "st2110/st_audio_transmitter.c"
#undef st_audio_transmitter_uinit
#undef st_audio_transmitter_init
#undef mt_txq_burst
#undef mt_txq_get
#undef mt_get_tsc
#undef mt_dst_ip_mac

/* ut_txa30_pipe_arp_wait(): the ARP lookup of one destination takes its time, through
 * which the pipe runs on */
static int ut_txa30_dst_ip_mac(struct mtl_main_impl* impl, uint8_t dip[MTL_IP_ADDR_LEN],
                               struct rte_ether_addr* ea, enum mtl_port port,
                               int timeout_ms) {
  static const uint8_t mac[RTE_ETHER_ADDR_LEN] = {0x02, 0, 0, 0, 0, 0x01};
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (!ctx || !ctx->arp_wait_ns || memcmp(dip, ctx->arp_wait_dip, MTL_IP_ADDR_LEN))
    return mt_dst_ip_mac(impl, dip, ea, port, timeout_ms);
  /* the lock st30_tx_update_destination() takes, which the pipe tasklet does not */
  rte_spinlock_t* lock =
      &mt_sch_instance(&ctx->impl, 0)->tx_a_mgr.mutex[ctx->session.idx];
  ctx->arp_waits++;
  if (rte_spinlock_is_locked(lock)) ctx->arp_waits_locked++;
  ut_txa30_pipe_run(ctx, ctx->arp_wait_ns, ctx->arp_wait_step_ns);
  /* a call under the session lock would spin on it for good */
  if (ctx->arp_wait_then_set && !rte_spinlock_is_locked(lock)) {
    ctx->arp_wait_then_set = false;
    ut_txa30_pipe_update_dest(ctx, &ctx->arp_wait_then);
  }
  ut_txa30_active_ctx = ctx;
  if (!ctx->arp_wait_reply) return -EIO;
  memcpy(ea->addr_bytes, mac, RTE_ETHER_ADDR_LEN);
  return 0;
}

static struct mt_txq_entry* ut_txa30_txq_get(struct mtl_main_impl* impl,
                                             enum mtl_port port,
                                             struct mt_txq_flow* flow) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (ctx && ctx->attach_probe) {
    ctx->attach_txq_calls++;
    return NULL;
  }
  return mt_txq_get(impl, port, flow);
}

/* the destination and RTP sequence of a session pkt: one mbuf, or the header one chained
 * to the RTP one */
static void ut_txa30_pipe_record(struct ut_txa30_ctx* ctx, size_t leg,
                                 struct rte_mbuf* m) {
  struct st_rfc3550_rtp_hdr* rtp = NULL;

  if (m->data_len < sizeof(struct mt_udp_hdr)) return;
  ctx->pipe_last_dip[leg] = rte_pktmbuf_mtod(m, struct mt_udp_hdr*)->ipv4.dst_addr;
  ctx->pipe_last_dmac[leg] =
      *mt_eth_d_addr(&rte_pktmbuf_mtod(m, struct mt_udp_hdr*)->eth);
  if (ntohl(ctx->pipe_last_dip[leg]) != ctx->pipe_expect_dip)
    ctx->pipe_to_other_dip[leg]++;
  if (m->data_len >= sizeof(struct st_rfc3550_audio_hdr))
    rtp = &rte_pktmbuf_mtod(m, struct st_rfc3550_audio_hdr*)->rtp;
  else if (m->next)
    rtp = rte_pktmbuf_mtod(m->next, struct st_rfc3550_rtp_hdr*);
  if (!rtp) return;
  uint16_t seq = ntohs(rtp->seq_number);
  if (ctx->pipe_seq_seen[leg] && seq != (uint16_t)(ctx->pipe_last_seq[leg] + 1))
    ctx->pipe_seq_breaks[leg]++;
  ctx->pipe_seq_seen[leg] = true;
  ctx->pipe_last_seq[leg] = seq;
}

static uint16_t ut_txa30_txq_burst(struct mt_txq_entry* entry, struct rte_mbuf** tx_pkts,
                                   uint16_t nb_pkts) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (!ctx || !ctx->pipe_on) return mt_txq_burst(entry, tx_pkts, nb_pkts);
  struct mt_txq_entry* first = &ctx->pipe_queue[0][0];
  size_t q = (size_t)(entry - first);
  struct ut_txr* r =
      ctx->pipe_ring[q / ST30_TX_RL_QUEUES_USED][q % ST30_TX_RL_QUEUES_USED];
  uint16_t tx = ut_txr_xmit(r, tx_pkts, nb_pkts, ctx->mock_tsc_ns);
  if (tx < nb_pkts && !ctx->pipe_first_burst_fail)
    ctx->pipe_first_burst_fail = ctx->pipe_step;
  size_t leg = q / ST30_TX_RL_QUEUES_USED;
  for (uint16_t i = 0; i < tx; i++) {
    int64_t late = (int64_t)(ctx->mock_tsc_ns - st_tx_mbuf_get_tsc(tx_pkts[i]));
    ctx->pipe_max_late_ns[leg] = RTE_MAX(ctx->pipe_max_late_ns[leg], late);
    if (ctx->pipe_last_accept_ns[leg])
      ctx->pipe_min_gap_ns[leg] = RTE_MIN(
          ctx->pipe_min_gap_ns[leg], ctx->mock_tsc_ns - ctx->pipe_last_accept_ns[leg]);
    ctx->pipe_last_accept_ns[leg] = ctx->mock_tsc_ns;
    ut_txa30_pipe_record(ctx, leg, tx_pkts[i]);
  }
  ctx->pipe_accepted[leg] += tx;
  return tx;
}

/* ── init (delegates to common) ───────────────────────────────────────── */

int ut_txa30_init(void) {
  return ut_eal_init();
}

/* ── context create / destroy ─────────────────────────────────────────── */

ut_txa30_ctx* ut_txa30_create(void) {
  ut_txa30_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.tsc_hz = rte_get_tsc_hz();
  ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn = ut_txa30_ptp_time_fn;
  ctx->mgr.parent = &ctx->impl;
  ctx->mgr.max_idx = 1;
  rte_spinlock_init(&ctx->mgr.mutex[0]);

  struct st_tx_audio_session_impl* s = &ctx->session;
  s->idx = 0;
  s->mgr = &ctx->mgr;
  s->active = true;
  s->usdt_dump_fd =
      -1; /* 0 is a live fd (stdin); never let the dump-close path touch it */
  s->pacing.trs = NS_PER_MS;           /* 1ms ptime, round number for simple math */
  s->pacing.pkt_time_sampling = 48.0L; /* 48 samples/packet @ 48kHz/1ms */
  s->sample_num = 48;
  s->pacing.max_onward_epochs = 3;
  s->pacing.max_late_epochs = 100;
  s->ops.sampling = ST30_SAMPLING_48K;
  s->ops.ptime = ST30_PTIME_1MS;
  s->ops.channel = 1;
  s->ops.fmt = ST30_FMT_PCM16;
  s->ops.get_next_frame = ut_txa30_get_next_frame;
  s->ops.notify_frame_done = ut_txa30_notify_frame_done;
  s->ops.priv = ctx;
  ctx->mgr.sessions[0] = s;

  return ctx;
}

void ut_txa30_destroy(ut_txa30_ctx* ctx) {
  free(ctx);
}

/* ── pacing setup ─────────────────────────────────────────────────────── */

int ut_txa30_set_ptime(ut_txa30_ctx* ctx, enum st30_ptime ptime,
                       enum st30_sampling sampling) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  int samples = st30_get_sample_num(ptime, sampling);

  if (samples < 0) return samples;
  s->ops.ptime = ptime;
  s->ops.sampling = sampling;
  s->sample_num = samples;
  return tx_audio_session_init_pacing(s);
}

void ut_txa30_set_cur_epochs(ut_txa30_ctx* ctx, uint64_t cur_epochs) {
  ctx->session.pacing.cur_epochs = cur_epochs;
}

void ut_txa30_set_user_pacing(ut_txa30_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST30_TX_FLAG_USER_PACING;
  else
    ctx->session.ops.flags &= ~ST30_TX_FLAG_USER_PACING;
}

void ut_txa30_set_user_timestamp(ut_txa30_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST30_TX_FLAG_USER_TIMESTAMP;
  else
    ctx->session.ops.flags &= ~ST30_TX_FLAG_USER_TIMESTAMP;
}

void ut_txa30_set_rtp_timestamp_delta_us(ut_txa30_ctx* ctx, int32_t delta_us) {
  ctx->session.ops.rtp_timestamp_delta_us = delta_us;
}

void ut_txa30_set_mock_ptp_time(ut_txa30_ctx* ctx, uint64_t ptp_ns) {
  ctx->mock_ptp_ns = ptp_ns;
}

void ut_txa30_set_mock_tsc_time(ut_txa30_ctx* ctx, uint64_t tsc_ns) {
  ctx->mock_tsc_ns = tsc_ns;
}

/* ── code under test ──────────────────────────────────────────────────── */

static uint32_t ut_txa30_read_rtp_timestamp(struct rte_mbuf* pkt) {
  struct mt_udp_hdr* hdr = rte_pktmbuf_mtod(pkt, struct mt_udp_hdr*);
  struct rte_udp_hdr* udp = &hdr->udp;
  struct st_rfc3550_rtp_hdr* rtp =
      (struct st_rfc3550_rtp_hdr*)((uint8_t*)udp + sizeof(struct rte_udp_hdr));
  return ntohl(rtp->tmstamp);
}

int ut_txa30_run_frame_tasklet(ut_txa30_ctx* ctx, enum st10_timestamp_fmt tfmt,
                               uint64_t timestamp, int total_pkts) {
  static unsigned int test_idx;
  struct st_tx_audio_session_impl* s = &ctx->session;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  int ret = -1;

  if (total_pkts <= 0 || (size_t)total_pkts > sizeof(ctx->frame_data)) return -EINVAL;

  snprintf(pool_name, sizeof(pool_name), "ut_txa30_pool_%u", test_idx++);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] =
      rte_pktmbuf_pool_create(pool_name, 32, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
  s->trans_ring[MTL_SESSION_PORT_P] = mt_u64_fifo_init(32, rte_socket_id());
  if (!s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] || !s->trans_ring[MTL_SESSION_PORT_P])
    goto out;
  s->trans_ring_thresh = 32;

  memset(&ctx->frame, 0, sizeof(ctx->frame));
  memset(ctx->frame_data, 0, sizeof(ctx->frame_data));
  ctx->frame.addr = ctx->frame_data;
  ctx->frame.idx = 0;
  ctx->frame.priv = s;
  s->st30_frames = &ctx->frame;
  s->st30_frames_cnt = 1;
  s->pkt_len = 1;
  s->st30_total_pkts = total_pkts;
  s->st30_pkt_idx = 0;
  s->st30_frame_idx = 0;
  s->st30_frame_stat = ST30_TX_STAT_WAIT_FRAME;
  s->calculate_time_cursor = true;
  s->tx_no_chain = true;
  s->ops.num_port = 1;
  s->ops.type = ST30_TYPE_FRAME_LEVEL;
  ctx->app_tfmt = tfmt;
  ctx->app_timestamp = timestamp;
  ctx->get_next_frame_calls = 0;
  ctx->notify_frame_done_calls = 0;
  ctx->wire_rtp_count = 0;
  memset(&ctx->notify_frame_done_meta, 0, sizeof(ctx->notify_frame_done_meta));

  for (int i = 0; i < total_pkts; i++) {
    tx_audio_session_tasklet_frame(&ctx->impl, s);

    struct rte_mbuf* pkt = NULL;
    if (mt_u64_fifo_get(s->trans_ring[MTL_SESSION_PORT_P], (uint64_t*)&pkt) < 0) goto out;
    ctx->wire_rtp_timestamps[ctx->wire_rtp_count++] = ut_txa30_read_rtp_timestamp(pkt);
    rte_pktmbuf_free(pkt);
  }
  ret = 0;

out:
  if (s->trans_ring[MTL_SESSION_PORT_P]) {
    struct rte_mbuf* leftover;
    while (mt_u64_fifo_get(s->trans_ring[MTL_SESSION_PORT_P], (uint64_t*)&leftover) == 0)
      rte_pktmbuf_free(leftover);
    mt_u64_fifo_uinit(s->trans_ring[MTL_SESSION_PORT_P]);
    s->trans_ring[MTL_SESSION_PORT_P] = NULL;
  }
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  s->st30_frames = NULL;
  return ret;
}

int ut_txa30_build_chain_r_dry(ut_txa30_ctx* ctx, unsigned int* pool_in_use) {
  static unsigned int test_idx;
  struct st_tx_audio_session_impl* s = &ctx->session;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  struct rte_mempool* pool;
  int ret = -ENOMEM;

  (void)snprintf(pool_name, sizeof(pool_name), "ut_txa30_dry_%u", test_idx++);
  /* P header and payload take both mbufs, so the R header alloc fails */
  pool = rte_pktmbuf_pool_create(pool_name, 2, 0, sizeof(struct mt_muf_priv_data),
                                 RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  s->trans_ring[MTL_SESSION_PORT_P] = mt_u64_fifo_init(32, (int)rte_socket_id());
  if (pool && s->trans_ring[MTL_SESSION_PORT_P]) {
    s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = pool;
    s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = pool;
    s->mbuf_mempool_chain = pool;
    s->trans_ring_thresh = 32;
    ctx->frame.addr = ctx->frame_data;
    s->st30_frames = &ctx->frame;
    s->st30_frames_cnt = 1;
    s->st30_total_pkts = 1;
    s->pkt_len = 1;
    s->ops.num_port = 2;
    tx_audio_session_tasklet_frame(&ctx->impl, s);
    *pool_in_use = rte_mempool_in_use_count(pool);
    ret = 0;
  }

  if (s->trans_ring[MTL_SESSION_PORT_P]) {
    (void)mt_u64_fifo_uinit(s->trans_ring[MTL_SESSION_PORT_P]);
    s->trans_ring[MTL_SESSION_PORT_P] = NULL;
  }
  rte_mempool_free(pool);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = NULL;
  s->mbuf_mempool_chain = NULL;
  s->st30_frames = NULL;
  return ret;
}

/* ── accessors ─────────────────────────────────────────────────────────── */

uint64_t ut_txa30_stat_error_user_timestamp(const ut_txa30_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_error_user_timestamp;
}

int ut_txa30_notify_frame_done_calls(const ut_txa30_ctx* ctx) {
  return ctx->notify_frame_done_calls;
}

uint64_t ut_txa30_notify_frame_done_timestamp(const ut_txa30_ctx* ctx) {
  return ctx->notify_frame_done_meta.timestamp;
}

uint32_t ut_txa30_notify_frame_done_rtp_timestamp(const ut_txa30_ctx* ctx) {
  return ctx->notify_frame_done_meta.rtp_timestamp;
}

int ut_txa30_wire_rtp_timestamp_count(const ut_txa30_ctx* ctx) {
  return ctx->wire_rtp_count;
}

uint32_t ut_txa30_wire_rtp_timestamp(const ut_txa30_ctx* ctx, int i) {
  return ctx->wire_rtp_timestamps[i];
}

/* ── RL profiling ─────────────────────────────────────────────────────── */

int ut_txa30_setup_rl(ut_txa30_ctx* ctx, long double trs_ns, uint16_t nb_tx_desc) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct st_tx_audio_session_rl_port* rl_port = &s->rl.port_info[MTL_SESSION_PORT_P];

  ctx->impl.inf[MTL_PORT_P].nb_tx_desc = nb_tx_desc;
  s->pacing.trs = trs_ns;
  rl_port->queue[0] = (struct mt_txq_entry*)&ctx->rl_queue_tag;
  rl_port->pad = rte_pktmbuf_alloc(ut_pool());
  rl_port->pkt = rte_pktmbuf_alloc(ut_pool());
  if (!rl_port->pad || !rl_port->pkt) return -ENOMEM;
  ctx->rl_desc_ns = trs_ns / (1 + ST30_TX_RL_PADS_PER_PKT);
  return 0;
}

void ut_txa30_teardown_rl(ut_txa30_ctx* ctx) {
  struct st_tx_audio_session_rl_port* rl_port =
      &ctx->session.rl.port_info[MTL_SESSION_PORT_P];
  if (rl_port->pad) rte_pktmbuf_free(rl_port->pad);
  if (rl_port->pkt) rte_pktmbuf_free(rl_port->pkt);
  rl_port->pad = NULL;
  rl_port->pkt = NULL;
}

uint64_t ut_txa30_profile_rl(ut_txa30_ctx* ctx, uint64_t initial_bytes_per_sec) {
  ut_txa30_active_ctx = ctx;
  uint64_t trained = tx_audio_session_profiling_rl_bps(
      &ctx->impl, &ctx->session, MTL_SESSION_PORT_P, initial_bytes_per_sec, 0);
  ut_txa30_active_ctx = NULL;
  return trained;
}

uint64_t ut_txa30_rl_queued_ns(const ut_txa30_ctx* ctx) {
  long double left = ctx->rl_drain_end_ns - ctx->mock_tsc_ns;
  return left > 0 ? (uint64_t)left : 0;
}

uint64_t ut_txa30_slept_ns(const ut_txa30_ctx* ctx) {
  return ctx->slept_ns;
}

int ut_txa30_sync_pacing(ut_txa30_ctx* ctx, uint64_t required_tai) {
  return tx_audio_session_sync_pacing(&ctx->impl, &ctx->session, false, required_tai);
}

uint64_t ut_txa30_cur_epochs(const ut_txa30_ctx* ctx) {
  return ctx->session.pacing.cur_epochs;
}

uint64_t ut_txa30_ptp_time_cursor(const ut_txa30_ctx* ctx) {
  return (uint64_t)ctx->session.pacing.ptp_time_cursor;
}

/* ── session and transmitter over modeled NIC rings ───────────────────── */

static struct rte_mempool* ut_txa30_pipe_pool(unsigned int n, uint16_t priv_size,
                                              uint16_t data_room) {
  static unsigned int pool_idx;
  char name[RTE_MEMPOOL_NAMESIZE];

  (void)snprintf(name, sizeof(name), "ut_txa30_pipe_%u", pool_idx++);
  return rte_pktmbuf_pool_create(name, n, 0, priv_size, RTE_PKTMBUF_HEADROOM + data_room,
                                 (int)rte_socket_id());
}

static int ut_txa30_pipe_hold(struct ut_txa30_ctx* ctx, struct rte_mempool* pool,
                              unsigned int n) {
  for (unsigned int i = 0; i < n; i++) {
    if (ctx->pipe_held_cnt >= UT_TXA30_PIPE_HOLD_MAX) return -ENOSPC;
    struct rte_mbuf* m = rte_pktmbuf_alloc(pool);
    if (!m) return -ENOMEM;
    ctx->pipe_held[ctx->pipe_held_cnt++] = m;
  }
  return 0;
}

static int ut_txa30_pipe_pools(struct ut_txa30_ctx* ctx,
                               const struct ut_txa30_pipe_case* c) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  uint16_t chain_room = s->pkt_len + sizeof(struct st_rfc3550_rtp_hdr);
  uint16_t hdr_room = sizeof(struct mt_udp_hdr) + (s->tx_no_chain ? chain_room : 0);

  if (!c->hdr_pool[MTL_SESSION_PORT_P])
    return tx_audio_session_mempool_init(&ctx->impl, &ctx->mgr, s);
  for (int i = 0; i < c->num_port; i++) {
    s->mbuf_mempool_hdr[i] =
        ut_txa30_pipe_pool(c->hdr_pool[i], sizeof(struct mt_muf_priv_data), hdr_room);
    if (!s->mbuf_mempool_hdr[i] ||
        ut_txa30_pipe_hold(ctx, s->mbuf_mempool_hdr[i], c->hold) < 0)
      return -ENOMEM;
  }
  if (s->tx_no_chain) return 0;
  s->mbuf_mempool_chain = ut_txa30_pipe_pool(c->chain_pool, 0, chain_room);
  if (!s->mbuf_mempool_chain ||
      ut_txa30_pipe_hold(ctx, s->mbuf_mempool_chain, c->hold) < 0)
    return -ENOMEM;
  return 0;
}

static int ut_txa30_pipe_rl(struct ut_txa30_ctx* ctx, int leg) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct st_tx_audio_session_rl_info* rl = &s->rl;
  struct st_tx_audio_session_rl_port* rl_port = &rl->port_info[leg];

  rl->pad_pkt_size = MTL_UDP_MAX_BYTES;
  rl->required_accuracy_ns = 40 * NS_PER_US;
  rl->pkts_prepare_warmup = 4;
  rl->max_warmup_trs = 4;
  rl->pkts_per_sync = (int)((double)NS_PER_S / s->pacing.trs / 100);
  rl_port->pad = rte_pktmbuf_alloc(ctx->pipe_pad_pool);
  rl_port->pkt = rte_pktmbuf_alloc(ctx->pipe_pad_pool);
  if (!rl_port->pad || !rl_port->pkt) return -ENOMEM;
  for (int j = 0; j < ST30_TX_RL_QUEUES_USED; j++)
    rl_port->queue[j] = &ctx->pipe_queue[leg][j];
  return 0;
}

int ut_txa30_pipe_setup(ut_txa30_ctx* ctx, const struct ut_txa30_pipe_case* c) {
  static unsigned int ring_idx;
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct st30_tx_ops* ops = &s->ops;
  struct st_tx_audio_sessions_mgr* mgr = &ctx->mgr;
  int queues = c->pacing == UT_TXA30_PIPE_RL ? ST30_TX_RL_QUEUES_USED : 1;
  char name[RTE_RING_NAMESIZE];
  int ret;

  ops->type = ST30_TYPE_FRAME_LEVEL;
  ops->fmt = ST30_FMT_PCM24;
  ops->channel = 2;
  ops->sampling = ST30_SAMPLING_48K;
  ops->ptime = c->ptime;
  ops->num_port = c->num_port;
  ops->framebuff_cnt = 2;
  ops->flags = 0;
  s->tx_pacing_way =
      c->pacing == UT_TXA30_PIPE_RL ? ST30_TX_PACING_WAY_RL : ST30_TX_PACING_WAY_TSC;
  s->shared_queue = c->pacing == UT_TXA30_PIPE_TSC_SHARED;
  s->tx_no_chain = c->copy;
  s->socket_id = (int)rte_socket_id();
  s->sample_size = st30_get_sample_size(ops->fmt);
  s->sample_num = st30_get_sample_num(ops->ptime, ops->sampling);
  s->pkt_len = st30_get_packet_size(ops->fmt, ops->ptime, ops->sampling, ops->channel);
  s->st30_pkt_size = s->pkt_len + sizeof(struct st_rfc3550_audio_hdr);
  s->st30_total_pkts = 10;
  ops->framebuff_size = s->pkt_len * s->st30_total_pkts;
  s->st30_frame_size = ops->framebuff_size;
  s->st30_frames_cnt = ops->framebuff_cnt;
  s->st30_frame_stat = ST30_TX_STAT_WAIT_FRAME;
  s->calculate_time_cursor = true;
  ctx->mock_ptp_ns = 1000ull * NS_PER_S;
  ret = tx_audio_session_init_pacing(s);
  if (ret < 0) return ret;
  tx_audio_session_reset_pacing_epoch(&ctx->impl, s);

  (void)snprintf(name, sizeof(name), "ut_txa30_pad_%u", ring_idx);
  ctx->pipe_pad_pool =
      rte_pktmbuf_pool_create(name, 2 * MTL_SESSION_PORT_MAX, 0, 0,
                              RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  if (!ctx->pipe_pad_pool) return -ENOMEM;
  mgr->tx_hang_detect_time_thresh = UINT64_MAX;
  ctx->impl.user_para.num_ports = c->num_port;
  ctx->pipe_trs.parent = &ctx->impl;
  ctx->pipe_trs.mgr = mgr;
  for (int i = 0; i < c->num_port; i++) {
    struct mt_interface* inf = &ctx->impl.inf[i];
    inf->nb_tx_desc = c->nb_tx_desc[i];
    inf->tx_deep = c->nb_tx_desc[i] == MT_DEV_TX_DESC_DEEP;
    inf->ptp_get_time_fn = ut_txa30_ptp_time_fn;
    s->port_maps[i] = (enum mtl_port)i;
    for (int j = 0; j < queues; j++) {
      ctx->pipe_ring[i][j] =
          ut_txr_create((enum ut_txr_mode)c->ring_mode, c->nb_tx_desc[i], 32,
                        c->free_thresh, c->hung[i] ? UT_TXR_HUNG : 1);
      if (!ctx->pipe_ring[i][j]) return -ENOMEM;
    }
    if (c->pacing == UT_TXA30_PIPE_RL) {
      if (ut_txa30_pipe_rl(ctx, i) < 0) return -ENOMEM;
    } else if (s->shared_queue) {
      (void)snprintf(name, sizeof(name), "ut_txa30_pipe_%u", ring_idx++);
      mgr->ring[i] = rte_ring_create(
          name, c->mgr_ring ? c->mgr_ring : ST_TX_AUDIO_SESSIONS_RING_SIZE, s->socket_id,
          RING_F_MP_HTS_ENQ | RING_F_SC_DEQ);
      if (!mgr->ring[i]) return -ENOMEM;
      mgr->queue[i] = &ctx->pipe_queue[i][0];
    } else {
      s->queue[i] = &ctx->pipe_queue[i][0];
    }
  }
  ring_idx++;
  ret = tx_audio_session_init_trans_ring(mgr, s);
  if (ret < 0) return ret;
  if (ut_txa30_pipe_pools(ctx, c) < 0) return -ENOMEM;
  ret = tx_audio_session_alloc_frames(s);
  if (ret < 0) return ret;
  ctx->pipe_on = true;
  return 0;
}

void ut_txa30_pipe_hang(ut_txa30_ctx* ctx, int leg) {
  for (int j = 0; j < ST30_TX_RL_QUEUES_USED; j++)
    if (ctx->pipe_ring[leg][j]) ut_txr_set_drain_ns(ctx->pipe_ring[leg][j], UT_TXR_HUNG);
}

static struct rte_mempool* ut_txa30_pipe_mempool(const struct ut_txa30_ctx* ctx,
                                                 int pool) {
  const struct st_tx_audio_session_impl* s = &ctx->session;
  return pool < UT_TXA30_PIPE_CHAIN ? s->mbuf_mempool_hdr[pool] : s->mbuf_mempool_chain;
}

static void ut_txa30_pipe_note(struct ut_txa30_ctx* ctx) {
  if (!ctx->pipe_first_alloc_fail &&
      ctx->session.stat_build_ret_code == -STI_FRAME_PKT_ALLOC_FAIL)
    ctx->pipe_first_alloc_fail = ctx->pipe_step;
}

void ut_txa30_pipe_run(ut_txa30_ctx* ctx, uint64_t duration_ns, uint64_t step_ns) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  uint64_t end = ctx->mock_tsc_ns + duration_ns;

  ut_txa30_active_ctx = ctx;
  while (ctx->mock_tsc_ns < end && !ctx->pipe_first_alloc_fail &&
         (!ctx->pipe_first_burst_fail || ctx->pipe_link_mode)) {
    ctx->pipe_step++;
    for (int i = 0; i < s->ops.num_port; i++) {
      if (!ctx->pipe_flag_at[i] || ctx->mock_tsc_ns < ctx->pipe_flag_at[i]) continue;
      ctx->pipe_flag_at[i] = 0;
      rte_atomic32_set(&ctx->impl.inf[mt_port_logic2phy(s->port_maps, i)].link_down,
                       ctx->pipe_flag_down[i]);
    }
    tx_audio_sessions_tasklet(&ctx->mgr);
    ut_txa30_pipe_note(ctx);
    if (s->shared_queue) st_audio_trs_tasklet_handler(&ctx->pipe_trs);
    ctx->mock_tsc_ns += step_ns;
    ctx->mock_ptp_ns += step_ns;
  }
  ut_txa30_active_ctx = NULL;
}

int ut_txa30_pipe_teardown(ut_txa30_ctx* ctx) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct st_tx_audio_sessions_mgr* mgr = &ctx->mgr;
  int ret = 0;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    struct st_tx_audio_session_rl_port* rl_port = &s->rl.port_info[i];
    if (mgr->ring[i]) {
      ut_ring_drain(mgr->ring[i]);
      rte_ring_free(mgr->ring[i]);
      mgr->ring[i] = NULL;
    }
    rte_pktmbuf_free(ctx->pipe_trs.inflight[i]);
    ctx->pipe_trs.inflight[i] = NULL;
    for (int j = 0; j < ST30_TX_RL_QUEUES_USED; j++) {
      ut_txr_destroy(ctx->pipe_ring[i][j]);
      ctx->pipe_ring[i][j] = NULL;
      rl_port->queue[j] = NULL;
    }
    rte_pktmbuf_free(rl_port->pad);
    rte_pktmbuf_free(rl_port->pkt);
    rl_port->pad = NULL;
    rl_port->pkt = NULL;
    mgr->queue[i] = NULL;
    s->queue[i] = NULL;
  }
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    rte_pktmbuf_free(s->inflight[i]);
    rte_pktmbuf_free(s->trans_ring_inflight[i]);
    s->inflight[i] = NULL;
    s->trans_ring_inflight[i] = NULL;
    if (s->trans_ring[i]) mt_fifo_mbuf_clean(s->trans_ring[i]);
  }
  for (int i = 0; i < ctx->pipe_held_cnt; i++) rte_pktmbuf_free(ctx->pipe_held[i]);
  ctx->pipe_held_cnt = 0;
  for (int i = 0; i <= UT_TXA30_PIPE_CHAIN; i++) {
    struct rte_mempool* mp = ut_txa30_pipe_mempool(ctx, i);
    if (mp && rte_mempool_in_use_count(mp)) ret = -EBUSY;
  }
  tx_audio_session_uinit_sw(mgr, s);
  rte_mempool_free(ctx->pipe_pad_pool);
  ctx->pipe_pad_pool = NULL;
  ctx->pipe_on = false;
  return ret;
}

void ut_txa30_set_hang_ns(ut_txa30_ctx* ctx, uint64_t hang_ns) {
  ctx->mgr.tx_hang_detect_time_thresh = hang_ns;
}

void ut_txa30_pipe_set_link(ut_txa30_ctx* ctx, int leg, bool up) {
  struct ut_txr* r = ctx->pipe_ring[leg][0];

  ctx->pipe_link_mode = true;
  ctx->pipe_flag_down[leg] = !up;
  ctx->pipe_flag_at[leg] = ctx->mock_tsc_ns + (uint64_t)MT_ADMIN_LINK_POLL_US * NS_PER_US;
  if (up) {
    ctx->pipe_stale_at_up[leg] = ut_txr_in_use(r);
    ut_txr_resume(r, 1, ctx->mock_tsc_ns);
  } else {
    ut_txr_set_drain_ns(r, UT_TXR_HUNG);
  }
}

void ut_txa30_pipe_mark(ut_txa30_ctx* ctx) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    ctx->pipe_accepted[i] = 0;
    ctx->pipe_max_late_ns[i] = INT64_MIN;
    ctx->pipe_last_accept_ns[i] = 0;
    ctx->pipe_min_gap_ns[i] = UINT64_MAX;
    ctx->pipe_to_other_dip[i] = 0;
  }
}

uint64_t ut_txa30_pipe_min_gap_ns(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_min_gap_ns[leg];
}

uint64_t ut_txa30_pipe_accepted(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_accepted[leg];
}

int64_t ut_txa30_pipe_max_late_ns(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_max_late_ns[leg];
}

void ut_txa30_pipe_last_dmac(const ut_txa30_ctx* ctx, int leg, uint8_t mac[6]) {
  memcpy(mac, ctx->pipe_last_dmac[leg].addr_bytes, RTE_ETHER_ADDR_LEN);
}

void ut_txa30_pipe_expect_dip(ut_txa30_ctx* ctx, uint32_t dip) {
  ctx->pipe_expect_dip = dip;
}

uint64_t ut_txa30_pipe_to_other_dip(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_to_other_dip[leg];
}

uint32_t ut_txa30_pipe_last_dip(const ut_txa30_ctx* ctx, int leg) {
  return ntohl(ctx->pipe_last_dip[leg]);
}

int ut_txa30_pipe_seq_breaks(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_seq_breaks[leg];
}

uint32_t ut_txa30_pipe_rtp_timestamp(ut_txa30_ctx* ctx, uint32_t app_tmstamp) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  uint32_t tmstamp = 0;

  if (!pkt) return 0;
  char* data = rte_pktmbuf_append(
      pkt, sizeof(struct mt_udp_hdr) + sizeof(struct st_rfc3550_rtp_hdr));
  if (data) {
    struct st_rfc3550_rtp_hdr* rtp =
        (struct st_rfc3550_rtp_hdr*)(data + sizeof(struct mt_udp_hdr));
    memset(rtp, 0, sizeof(*rtp));
    rtp->tmstamp = htonl(app_tmstamp);
    tx_audio_session_rtp_update_packet(s, pkt);
    tmstamp = ntohl(rtp->tmstamp);
  }
  rte_pktmbuf_free(pkt);
  return tmstamp;
}

st30_tx_handle ut_txa30_pipe_handle(ut_txa30_ctx* ctx) {
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0);
  static const uint8_t sip[MTL_IP_ADDR_LEN] = {192, 168, 0, 1};
  static const uint8_t netmask[MTL_IP_ADDR_LEN] = {255, 255, 255, 0};

  sch->tx_a_mgr.parent = &ctx->impl;
  rte_spinlock_init(&sch->tx_a_mgr.mutex[ctx->session.idx]);
  sch->tx_a_mgr.sessions[ctx->session.idx] = &ctx->session;
  for (int i = 0; i < ctx->session.ops.num_port; i++) {
    /* the source MAC then comes from inf->k_mac_addr instead of an ethdev */
    ctx->impl.inf[i].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
    memcpy(ctx->impl.user_para.sip_addr[i], sip, MTL_IP_ADDR_LEN);
    memcpy(ctx->impl.user_para.netmask[i], netmask, MTL_IP_ADDR_LEN);
  }
  ctx->pipe_handle.parent = &ctx->impl;
  ctx->pipe_handle.type = MT_HANDLE_TX_AUDIO;
  ctx->pipe_handle.sch = sch;
  ctx->pipe_handle.impl = &ctx->session;
  return &ctx->pipe_handle;
}

uint64_t ut_txa30_port_pkts(const ut_txa30_ctx* ctx, int port) {
  return ctx->session.port_user_stats.common.port[port].packets;
}

int ut_txa30_pipe_update_dest(ut_txa30_ctx* ctx, struct st_tx_dest_info* dst) {
  st30_tx_handle handle = ut_txa30_pipe_handle(ctx);

  ut_txa30_active_ctx = ctx;
  int ret = st30_tx_update_destination(handle, dst);
  ut_txa30_active_ctx = NULL;
  return ret;
}

void ut_txa30_pipe_arp_wait(ut_txa30_ctx* ctx, const uint8_t dip[MTL_IP_ADDR_LEN],
                            uint64_t wait_ns, uint64_t step_ns, bool reply) {
  memcpy(ctx->arp_wait_dip, dip, MTL_IP_ADDR_LEN);
  ctx->arp_wait_ns = wait_ns;
  ctx->arp_wait_step_ns = step_ns;
  ctx->arp_wait_reply = reply;
}

void ut_txa30_pipe_arp_wait_then(ut_txa30_ctx* ctx, const struct st_tx_dest_info* then) {
  ctx->arp_wait_then_set = true;
  ctx->arp_wait_then = *then;
}

int ut_txa30_pipe_arp_waits(const ut_txa30_ctx* ctx, bool locked) {
  return locked ? ctx->arp_waits_locked : ctx->arp_waits;
}

int ut_txa30_pipe_update_dest_st30p(ut_txa30_ctx* ctx, st30p_tx_handle pipe,
                                    struct st_tx_dest_info* dst) {
  ut_txa30_pipe_handle(ctx);
  ut_txa30_active_ctx = ctx;
  int ret = st30p_tx_update_destination(pipe, dst);
  ut_txa30_active_ctx = NULL;
  return ret;
}

uint16_t ut_txa30_pipe_stale_at_up(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_stale_at_up[leg];
}

void ut_txa30_set_link_down(ut_txa30_ctx* ctx, bool down) {
  for (int i = 0; i < MTL_PORT_MAX; i++)
    rte_atomic32_set(&ctx->impl.inf[i].link_down, down);
}

uint16_t ut_txa30_trs_burst_fail(ut_txa30_ctx* ctx, int port, uint64_t thresh_ns) {
  ctx->mgr.tx_hang_detect_time_thresh = thresh_ns;
  ut_txa30_active_ctx = ctx;
  uint16_t ret = st_audio_trs_burst_fail(&ctx->impl, &ctx->mgr, (enum mtl_port)port);
  ut_txa30_active_ctx = NULL;
  return ret;
}

int ut_txa30_trs_link_down_drop_stats(ut_txa30_ctx* ctx, int* bursts, int* drops) {
  static unsigned int idx;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  char ring_name[RTE_RING_NAMESIZE];
  struct st_audio_transmitter_impl trs = {.parent = &ctx->impl, .mgr = &ctx->mgr};
  struct mt_txq_entry dummy_q = {0};

  (void)snprintf(pool_name, sizeof(pool_name), "ut_txa30_ld_pool_%u", idx);
  (void)snprintf(ring_name, sizeof(ring_name), "ut_txa30_ld_ring_%u", idx++);
  struct rte_mempool* pool = rte_pktmbuf_pool_create(
      pool_name, 8, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  struct rte_ring* ring = ut_ring_create(ring_name, 8);
  if (!pool || !ring) {
    rte_ring_free(ring);
    rte_mempool_free(pool);
    return -ENOMEM;
  }
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(pool);
  if (!pkt) {
    rte_ring_free(ring);
    rte_mempool_free(pool);
    return -ENOMEM;
  }
  rte_ring_sp_enqueue(ring, pkt);
  ctx->mgr.ring[MTL_PORT_P] = ring;
  ctx->mgr.queue[MTL_PORT_P] = &dummy_q;
  ctx->mgr.stat_pkts_burst = 0;
  ctx->mgr.stat_pkts_link_down_drop = 0;
  ut_txa30_set_link_down(ctx, true);

  ut_txa30_active_ctx = ctx;
  st_audio_trs_session_tasklet(&ctx->impl, &trs, &ctx->mgr, MTL_PORT_P);
  ut_txa30_active_ctx = NULL;

  *bursts = ctx->mgr.stat_pkts_burst;
  *drops = ctx->mgr.stat_pkts_link_down_drop;
  ctx->mgr.ring[MTL_PORT_P] = NULL;
  ctx->mgr.queue[MTL_PORT_P] = NULL;
  ut_ring_drain(ring);
  rte_ring_free(ring);
  rte_mempool_free(pool);
  return 0;
}

uint64_t ut_txa30_last_burst_succ_tsc(const ut_txa30_ctx* ctx, int port) {
  return ctx->mgr.last_burst_succ_time_tsc[port];
}

uint64_t ut_txa30_pipe_first_alloc_fail(const ut_txa30_ctx* ctx) {
  return ctx->pipe_first_alloc_fail;
}

uint64_t ut_txa30_pipe_first_burst_fail(const ut_txa30_ctx* ctx) {
  return ctx->pipe_first_burst_fail;
}

unsigned int ut_txa30_pipe_pool_size(const ut_txa30_ctx* ctx, int pool) {
  const struct st_tx_audio_session_impl* s = &ctx->session;
  struct rte_mempool* mp =
      pool < UT_TXA30_PIPE_CHAIN ? s->mbuf_mempool_hdr[pool] : s->mbuf_mempool_chain;
  return mp ? mp->size : 0;
}

unsigned int ut_txa30_pipe_mempool_n(ut_txa30_ctx* ctx, int leg) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  return tx_audio_session_mempool_n(&ctx->impl, s, mt_port_logic2phy(s->port_maps, leg));
}

static uint16_t ut_txa30_rl_last_burst;

static uint16_t ut_txa30_rl_burst(struct mt_txq_entry* entry, struct rte_mbuf** tx_pkts,
                                  uint16_t nb_pkts) {
  (void)entry;
  for (uint16_t i = 0; i < nb_pkts; i++) rte_pktmbuf_free(tx_pkts[i]);
  ut_txa30_rl_last_burst = nb_pkts;
  return nb_pkts;
}

int ut_txa30_rl_pads_after_pkt(ut_txa30_ctx* ctx, int* budget_pads) {
  static unsigned int pool_idx;
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct st_tx_audio_session_rl_port* rl_port = &s->rl.port_info[MTL_SESSION_PORT_P];
  struct mt_txq_entry queue = {.burst = ut_txa30_rl_burst};
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  struct rte_mempool* pool;
  struct rte_mbuf* pkt = NULL;
  int num_port = s->ops.num_port, ret;

  s->ops.num_port = 0;
  ret = tx_audio_session_init_rl(&ctx->impl, s);
  s->ops.num_port = num_port;
  if (ret < 0) return ret;
  /* the bytes the queue rate allows per packet time, less the packet: its pads */
  long double budget_bytes =
      (long double)tx_audio_session_initial_rl_bps(s) * s->pacing.trs / NS_PER_S;
  *budget_pads = (int)((budget_bytes - s->st30_pkt_size) / s->rl.pad_pkt_size + 0.5);

  (void)snprintf(pool_name, sizeof(pool_name), "ut_txa30_rl_pool_%u", pool_idx++);
  pool = rte_pktmbuf_pool_create(pool_name, 8, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE,
                                 (int)rte_socket_id());
  if (!pool) return -ENOMEM;
  rl_port->pad = rte_pktmbuf_alloc(pool);
  pkt = rte_pktmbuf_alloc(pool);
  if (!rl_port->pad || !pkt) {
    rte_pktmbuf_free(pkt);
    ret = -ENOMEM;
    goto out;
  }
  rl_port->queue[0] = &queue;
  rl_port->cur_queue = 0;

  ut_txa30_rl_last_burst = 0;
  /* the queue frees what it takes: the packet, then each pad reference */
  ret = tx_audio_session_rl_tx_pkt(s, MTL_SESSION_PORT_P, pkt) == 1
            ? ut_txa30_rl_last_burst
            : -EIO;
  rl_port->queue[0] = NULL;

out:
  rte_pktmbuf_free(rl_port->pad);
  rl_port->pad = NULL;
  rte_mempool_free(pool);
  return ret;
}

int ut_txa30_attach_pacing(ut_txa30_ctx* ctx, enum st30_tx_pacing_way ops_pacing,
                           enum st30_ptime ptime, bool port_rl, bool* txq_requested,
                           enum st30_tx_pacing_way* chosen) {
  struct st30_tx_ops ops;
  struct st_tx_audio_session_impl* s = &ctx->session;

  memset(&ops, 0, sizeof(ops));
  ctx->impl.user_para.num_ports = 1;
  (void)snprintf(ctx->impl.user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut_txa30_p0");
  ctx->impl.inf[MTL_PORT_P].tx_pacing_way =
      port_rl ? ST21_TX_PACING_WAY_RL : ST21_TX_PACING_WAY_TSC;

  ops.num_port = 1;
  (void)snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut_txa30_p0");
  ops.dip_addr[MTL_SESSION_PORT_P][0] = 239; /* multicast: a mac without arp */
  ops.type = ST30_TYPE_FRAME_LEVEL;
  ops.fmt = ST30_FMT_PCM24;
  ops.channel = 2;
  ops.sampling = ST30_SAMPLING_48K;
  ops.ptime = ptime;
  ops.pacing_way = ops_pacing;
  ops.framebuff_cnt = 2;
  ops.framebuff_size = st30_get_packet_size(ops.fmt, ptime, ops.sampling, ops.channel);
  ops.get_next_frame = ut_txa30_get_next_frame;
  ops.notify_frame_done = ut_txa30_notify_frame_done;
  ops.priv = ctx;

  ctx->attach_probe = true;
  ctx->attach_txq_calls = 0;
  ut_txa30_active_ctx = ctx;
  int ret = tx_audio_session_attach(&ctx->impl, &ctx->mgr, s, &ops);
  ctx->attach_probe = false;
  if (txq_requested) *txq_requested = ctx->attach_txq_calls > 0;
  if (chosen) *chosen = s->tx_pacing_way;
  return ret;
}

int ut_txa30_ops_check_dest(const struct st_tx_dest_info* dst) {
  struct st30_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ops.num_port = 2;
  memcpy(ops.dip_addr, dst->dip_addr, sizeof(ops.dip_addr));
  ops.type = ST30_TYPE_FRAME_LEVEL;
  ops.framebuff_cnt = 2;
  ops.framebuff_size = 1024;
  ops.get_next_frame = ut_txa30_get_next_frame;
  ops.payload_type = 111;
  return tx_audio_ops_check(&ops);
}

void ut_txa30_set_random_src_port(ut_txa30_ctx* ctx, bool enable) {
  if (enable)
    ctx->impl.user_para.flags |= MTL_FLAG_RANDOM_SRC_PORT;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_RANDOM_SRC_PORT;
}

int ut_txa30_update_dst(ut_txa30_ctx* ctx, uint16_t udp_src_port,
                        uint16_t created_src_port, uint16_t new_udp_port,
                        uint16_t* hdr_src_port, uint16_t* hdr_dst_port) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct st_tx_dest_info dst = {.dip_addr[MTL_SESSION_PORT_P] = {239, 0, 0, 1},
                                .udp_port[MTL_SESSION_PORT_P] = new_udp_port};

  /* the source MAC then comes from inf->k_mac_addr instead of an ethdev */
  ctx->impl.inf[MTL_PORT_P].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
  s->ops.num_port = 1;
  s->ops.flags |= ST30_TX_FLAG_USER_P_MAC;
  s->ops.udp_src_port[MTL_SESSION_PORT_P] = udp_src_port;
  s->st30_src_port[MTL_SESSION_PORT_P] = created_src_port;
  struct rte_ether_hdr eth[MTL_SESSION_PORT_MAX];
  if (tx_audio_session_dst_eth(&ctx->impl, s, &dst, eth) < 0) return -1;
  tx_audio_session_update_dst(&ctx->impl, s, &dst, eth);
  *hdr_src_port = ntohs(s->hdr[MTL_SESSION_PORT_P].udp.src_port);
  *hdr_dst_port = ntohs(s->hdr[MTL_SESSION_PORT_P].udp.dst_port);
  return 0;
}
