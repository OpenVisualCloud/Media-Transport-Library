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

#define UT_PIPE_FRAMES_MAX 4096

static const struct rte_ether_addr ut_txa30_dst_mac[MTL_SESSION_PORT_MAX];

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
  int told[ST_FRAME_STATUS_MAX];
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
  /* two entries for each queue: the one in use, and the one mt_txq_get() gives next */
  struct mt_txq_entry pipe_queue[2][MTL_SESSION_PORT_MAX][ST30_TX_RL_QUEUES_USED];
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
  int pipe_lead_pads[MTL_SESSION_PORT_MAX];
  int64_t pipe_max_late_ns[MTL_SESSION_PORT_MAX];
  uint16_t pipe_stale_at_up[MTL_SESSION_PORT_MAX];
  uint64_t pipe_last_accept_ns[MTL_SESSION_PORT_MAX];
  uint64_t pipe_min_gap_ns[MTL_SESSION_PORT_MAX];
  bool pipe_drain_on; /* ut_txa30_pipe_watch_drained() */
  struct ut_tx_drain_watch pipe_drain;
  int app_frames; /* get_next_frame fails after this many, 0: never */
  struct ut_txa30_pipe_case pipe_case;
  /* mt_txq_get() gives a new one for each queue marked fatal, in order, while free ones
   * are left; the rings of the new and of the old queues */
  int pipe_free_queues;
  bool pipe_new_hung; /* a new queue hangs too */
  size_t pipe_marked[ST30_TX_RL_QUEUES_USED];
  int pipe_marked_cnt;
  int pipe_got;
  int pipe_gen[MTL_SESSION_PORT_MAX * ST30_TX_RL_QUEUES_USED]; /* the entry in use */
  struct ut_txr* pipe_fresh[MTL_SESSION_PORT_MAX * ST30_TX_RL_QUEUES_USED];
  int pipe_refuse_err[MTL_SESSION_PORT_MAX];
  int pipe_refuse_every; /* ut_txa30_pipe_refuse_every() */
  int pipe_tries;
  int pipe_dones;
  bool pipe_lost[UT_PIPE_FRAMES_MAX];
  enum st_frame_status pipe_told[UT_PIPE_FRAMES_MAX];
  int pipe_refuse; /* bursts to refuse yet */
  bool pipe_no_frames;
  int rtp_done;
  struct ut_txr* pipe_dead[UT_TXA30_PIPE_DEAD_MAX];
  int pipe_dead_cnt;
  bool pipe_other_put; /* ut_txa30_pipe_other_port_hang() */
  int recovery_events;
  int fatal_events;

  /* ut_txa30_shared_*(): mt_txq_get() gives a queue that refuses each burst, or NULL */
  bool shared_on;
  bool shared_no_queue;
  struct rte_ring* shared_ring;

  bool attach_probe;
  int attach_txq_calls;
  bool free_stuck; /* no queue drains */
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
  if (ctx->app_frames && ctx->get_next_frame_calls >= ctx->app_frames) return -EBUSY;
  if (ctx->pipe_no_frames) return -EBUSY;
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
  if (meta->status < ST_FRAME_STATUS_MAX) ctx->told[meta->status]++;
  if (ctx->pipe_dones < UT_PIPE_FRAMES_MAX)
    ctx->pipe_told[ctx->pipe_dones++] = meta->status;
  return 0;
}

static int ut_txa30_notify_event(void* priv, enum st_event event, void* args) {
  struct ut_txa30_ctx* ctx = priv;
  (void)args;
  if (event == ST_EVENT_RECOVERY_ERROR) ctx->recovery_events++;
  if (event == ST_EVENT_FATAL_ERROR) ctx->fatal_events++;
  return 0;
}

static int ut_txa30_notify_rtp_done(void* priv) {
  ((struct ut_txa30_ctx*)priv)->rtp_done++;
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
static int ut_txa30_txq_done_cleanup(struct mt_txq_entry* entry);
static int ut_txa30_txq_fatal_error(struct mt_txq_entry* entry);
static int ut_txa30_txq_fatal_clear(struct mt_txq_entry* entry);
static int ut_txa30_txq_put(struct mt_txq_entry* entry);
static int ut_txa30_txq_flush(struct mt_txq_entry* entry, struct rte_mbuf* pad);

#define mt_txq_flush ut_txa30_txq_flush
#define mt_txq_fatal_clear ut_txa30_txq_fatal_clear
#define mt_txq_done_cleanup ut_txa30_txq_done_cleanup
#define mt_txq_fatal_error ut_txa30_txq_fatal_error
#define mt_txq_put ut_txa30_txq_put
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
#undef mt_txq_put
#undef mt_txq_fatal_error
#undef mt_txq_done_cleanup
#undef mt_txq_flush
#undef mt_txq_fatal_clear
#undef mt_get_tsc

static uint16_t ut_txa30_refuse_burst(struct mt_txq_entry* entry,
                                      struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  (void)entry;
  (void)tx_pkts;
  (void)nb_pkts;
  return 0;
}

/* the queue of entry, from 0: its leg, then its place in the leg */
static size_t ut_txa30_pipe_q(const struct ut_txa30_ctx* ctx,
                              const struct mt_txq_entry* entry) {
  return (size_t)(entry - &ctx->pipe_queue[0][0][0]) %
         ((size_t)MTL_SESSION_PORT_MAX * ST30_TX_RL_QUEUES_USED);
}

static struct ut_txr** ut_txa30_pipe_q_ring(struct ut_txa30_ctx* ctx, size_t q) {
  return &ctx->pipe_ring[q / ST30_TX_RL_QUEUES_USED][q % ST30_TX_RL_QUEUES_USED];
}

static struct mt_txq_entry* ut_txa30_pipe_new_queue(struct ut_txa30_ctx* ctx) {
  const struct ut_txa30_pipe_case* c = &ctx->pipe_case;

  if (!ctx->pipe_free_queues || ctx->pipe_got >= ctx->pipe_marked_cnt) return NULL;
  size_t q = ctx->pipe_marked[ctx->pipe_got];
  size_t leg = q / ST30_TX_RL_QUEUES_USED;
  ctx->pipe_fresh[q] =
      ut_txr_create((enum ut_txr_mode)c->ring_mode, c->nb_tx_desc[leg], 32,
                    c->free_thresh, ctx->pipe_new_hung ? UT_TXR_HUNG : 1);
  if (!ctx->pipe_fresh[q]) return NULL;
  ctx->pipe_free_queues--;
  ctx->pipe_got++;
  return &ctx->pipe_queue[!ctx->pipe_gen[q]][leg][q % ST30_TX_RL_QUEUES_USED];
}

static int ut_txa30_txq_done_cleanup(struct mt_txq_entry* entry) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (ctx && (ctx->pipe_on || ctx->pipe_other_put)) return 0;
  return mt_txq_done_cleanup(entry);
}

static int ut_txa30_txq_fatal_error(struct mt_txq_entry* entry) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (!ctx || (!ctx->pipe_on && !ctx->pipe_other_put)) return mt_txq_fatal_error(entry);
  if (!ctx->pipe_on) return 0;
  if (ctx->pipe_got || ctx->pipe_marked_cnt >= ST30_TX_RL_QUEUES_USED)
    ctx->pipe_marked_cnt = 0;
  ctx->pipe_got = 0;
  ctx->pipe_marked[ctx->pipe_marked_cnt++] = ut_txa30_pipe_q(ctx, entry);
  return 0;
}

static int ut_txa30_txq_fatal_clear(struct mt_txq_entry* entry) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (!ctx || (!ctx->pipe_on && !ctx->pipe_other_put)) return mt_txq_fatal_clear(entry);
  ctx->pipe_marked_cnt = 0;
  return 0;
}

static int ut_txa30_txq_flush(struct mt_txq_entry* entry, struct rte_mbuf* pad) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  return ctx && ctx->free_stuck ? -EIO : mt_txq_flush(entry, pad);
}

static int ut_txa30_txq_put(struct mt_txq_entry* entry) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (ctx && ctx->pipe_other_put) return 0;
  if (!ctx || !ctx->pipe_on) return mt_txq_put(entry);
  size_t q = ut_txa30_pipe_q(ctx, entry);
  size_t nb = (size_t)MTL_SESSION_PORT_MAX * ST30_TX_RL_QUEUES_USED;
  size_t gen = (size_t)(entry - &ctx->pipe_queue[0][0][0]) / nb;
  if ((int)gen != ctx->pipe_gen[q]) { /* the new one, not wanted */
    ut_txr_destroy(ctx->pipe_fresh[q]);
    ctx->pipe_fresh[q] = NULL;
    return 0;
  }
  if (ctx->pipe_dead_cnt >= UT_TXA30_PIPE_DEAD_MAX) return -ENOSPC;
  struct ut_txr** r = ut_txa30_pipe_q_ring(ctx, q);
  ctx->pipe_dead[ctx->pipe_dead_cnt++] = *r; /* the port keeps its mbufs */
  *r = ctx->pipe_fresh[q];
  ctx->pipe_fresh[q] = NULL;
  ctx->pipe_gen[q] = !ctx->pipe_gen[q];
  return 0;
}

static struct mt_txq_entry* ut_txa30_txq_get(struct mtl_main_impl* impl,
                                             enum mtl_port port,
                                             struct mt_txq_flow* flow) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (ctx && ctx->pipe_on) return ut_txa30_pipe_new_queue(ctx);
  if (ctx && ctx->shared_on) {
    if (ctx->shared_no_queue) return NULL;
    struct mt_txq_entry* entry =
        mt_rte_zmalloc_socket(sizeof(*entry), (int)rte_socket_id());
    if (entry) entry->burst = ut_txa30_refuse_burst;
    return entry;
  }

  if (ctx && ctx->attach_probe) {
    ctx->attach_txq_calls++;
    return NULL;
  }
  return mt_txq_get(impl, port, flow);
}

static uint16_t ut_txa30_txq_burst(struct mt_txq_entry* entry, struct rte_mbuf** tx_pkts,
                                   uint16_t nb_pkts) {
  struct ut_txa30_ctx* ctx = ut_txa30_active_ctx;

  if (!ctx || !ctx->pipe_on) return mt_txq_burst(entry, tx_pkts, nb_pkts);
  if (ctx->pipe_refuse) {
    ctx->pipe_refuse--;
    entry->refused = 0;
    return 0;
  }
  size_t q = ut_txa30_pipe_q(ctx, entry);
  entry->refused = ctx->pipe_refuse_err[q / ST30_TX_RL_QUEUES_USED];
  int frame = ctx->pipe_tries++ / ctx->session.st30_total_pkts;
  if (ctx->pipe_refuse_every && ctx->pipe_tries % ctx->pipe_refuse_every == 0) {
    if (frame < UT_PIPE_FRAMES_MAX) ctx->pipe_lost[frame] = true;
    entry->refused = EPERM;
  }
  if (entry->refused) return 0;
  struct ut_txr* r = *ut_txa30_pipe_q_ring(ctx, q);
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
  }
  if (tx && ctx->pipe_accepted[leg] == (uint64_t)ctx->pipe_lead_pads[leg] &&
      tx_pkts[0] == ctx->session.rl.port_info[leg].pad)
    ctx->pipe_lead_pads[leg] += tx;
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
  s->ops.notify_event = ut_txa30_notify_event;
  s->ops.flags = ST30_TX_FLAG_NOTIFY_EVENT;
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
  ctx->session.pacing.rtp_delta_ns = (uint64_t)delta_us * NS_PER_US;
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

int ut_txa30_attach_shares(ut_txa30_ctx* ctx, const enum mtl_pmd_type pmd[2],
                           bool shares[2]) {
  struct st30_tx_ops ops;
  struct mt_txq_entry queue;

  memset(&ops, 0, sizeof(ops));
  memset(&queue, 0, sizeof(queue));
  ctx->impl.user_para.num_ports = 2;
  ops.num_port = 2;
  for (int i = 0; i < 2; i++) {
    (void)snprintf(ctx->impl.user_para.port[i], MTL_PORT_MAX_LEN, "ut_txa30_p%d", i);
    (void)snprintf(ops.port[i], MTL_PORT_MAX_LEN, "ut_txa30_p%d", i);
    ctx->impl.user_para.pmd[i] = pmd[i];
    /* an attach that takes the manager's queue asks for a new one, as it is hung */
    ctx->mgr.queue[i] = &queue;
    ctx->mgr.tx_link[i].hung = true;
  }
  /* stops the attach past the ports and before any resource */
  ops.fmt = ST30_FMT_MAX;
  int ret = tx_audio_session_attach(&ctx->impl, &ctx->mgr, &ctx->session, &ops,
                                    ut_txa30_dst_mac);
  for (int i = 0; i < 2; i++) {
    shares[i] = ctx->mgr.tx_link[i].renew;
    ctx->mgr.queue[i] = NULL;
    memset(&ctx->mgr.tx_link[i], 0, sizeof(ctx->mgr.tx_link[i]));
  }
  return ret < 0 ? 0 : -EIO;
}

int ut_txa30_attach_ports(ut_txa30_ctx* ctx, bool random_src_port) {
  struct st30_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ctx->impl.user_para.num_ports = 1;
  if (random_src_port) ctx->impl.user_para.flags |= MTL_FLAG_RANDOM_SRC_PORT;
  (void)snprintf(ctx->impl.user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut_txa30_p0");
  ops.num_port = 1;
  (void)snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut_txa30_p0");
  /* the attach stops at the value below, past the ports and before any resource */
  ops.flags = ST30_TX_FLAG_DEDICATE_QUEUE | ST30_TX_FLAG_USER_P_MAC;
  ops.fmt = ST30_FMT_MAX;
  return tx_audio_session_attach(&ctx->impl, &ctx->mgr, &ctx->session, &ops,
                                 ut_txa30_dst_mac) < 0
             ? 0
             : -EIO;
}

const char* ut_txa30_ops_name(const ut_txa30_ctx* ctx) {
  return ctx->session.ops_name;
}

int ut_txa30_attach_frame_size(ut_txa30_ctx* ctx, uint32_t framebuff_size) {
  struct st30_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ctx->impl.user_para.num_ports = 1;
  (void)snprintf(ctx->impl.user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut_txa30_p0");
  ops.num_port = 1;
  (void)snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut_txa30_p0");
  ops.flags = ST30_TX_FLAG_DEDICATE_QUEUE;
  ops.fmt = ST30_FMT_PCM24;
  ops.channel = 2;
  ops.sampling = ST30_SAMPLING_48K;
  ops.ptime = ST30_PTIME_1MS;
  ops.framebuff_size = framebuff_size;
  return tx_audio_session_attach(&ctx->impl, &ctx->mgr, &ctx->session, &ops,
                                 ut_txa30_dst_mac);
}

int ut_txa30_update_dst_no_port(ut_txa30_ctx* ctx) {
  struct st_tx_dest_info dst = {.dip_addr = {{239, 1, 1, 2}}};

  ctx->impl.inf[MTL_PORT_P].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
  return tx_audio_session_update_dst(&ctx->impl, &ctx->mgr, &ctx->session, &dst,
                                     ut_txa30_dst_mac);
}

uint16_t ut_txa30_dst_port(const ut_txa30_ctx* ctx) {
  return ctx->session.st30_dst_port[MTL_SESSION_PORT_P];
}

uint16_t ut_txa30_src_port(const ut_txa30_ctx* ctx) {
  return ctx->session.st30_src_port[MTL_SESSION_PORT_P];
}

int ut_txa30_rtp_setup(ut_txa30_ctx* ctx, int num_port) {
  static unsigned int test_idx;
  struct st_tx_audio_session_impl* s = &ctx->session;
  char name[RTE_RING_NAMESIZE];

  (void)snprintf(name, sizeof(name), "ut_txa30_rtp_%u", test_idx++);
  s->ops.type = ST30_TYPE_RTP_LEVEL;
  s->ops.num_port = num_port;
  s->ops.notify_rtp_done = ut_txa30_notify_rtp_done;
  s->tx_no_chain = true;
  s->trans_ring_thresh = 32;
  s->packet_ring = ut_ring_create(name, 32);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] =
      rte_pktmbuf_pool_create(name, 1, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  for (int i = 0; i < num_port; i++) {
    s->trans_ring[i] = mt_u64_fifo_init(32, (int)rte_socket_id());
    if (!s->trans_ring[i]) return -ENOMEM;
  }
  return s->packet_ring && s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] ? 0 : -ENOMEM;
}

void ut_txa30_rtp_teardown(ut_txa30_ctx* ctx) {
  struct st_tx_audio_session_impl* s = &ctx->session;

  tx_audio_session_uinit_trans_ring(s);
  if (s->packet_ring) ut_ring_drain(s->packet_ring);
  rte_ring_free(s->packet_ring);
  s->packet_ring = NULL;
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_R]);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = NULL;
}

int ut_txa30_rtp_put_and_visit(ut_txa30_ctx* ctx) {
  struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());

  if (!m) return -ENOMEM;
  m->data_len = m->pkt_len = sizeof(struct st_rfc3550_audio_hdr) + 1;
  memset(rte_pktmbuf_mtod(m, void*), 0, m->data_len);
  if (rte_ring_sp_enqueue(ctx->session.packet_ring, m) < 0) {
    rte_pktmbuf_free(m);
    return -ENOSPC;
  }
  tx_audio_session_tasklet_rtp(&ctx->impl, &ctx->session);
  return 0;
}

void ut_txa30_set_trans_ring_thresh(ut_txa30_ctx* ctx, uint16_t pkts) {
  ctx->session.trans_ring_thresh = pkts;
}

int ut_txa30_stat_build_ret_code(const ut_txa30_ctx* ctx) {
  return ctx->session.stat_build_ret_code;
}

int ut_txa30_err_rtp_ring_full(void) {
  return -STI_RTP_RING_FULL;
}

uint64_t ut_txa30_stat_build(const ut_txa30_ctx* ctx, int leg) {
  return ctx->session.port_user_stats.common.port[leg].build;
}

uint64_t ut_txa30_stat_packets(const ut_txa30_ctx* ctx, int leg) {
  return ctx->session.port_user_stats.common.port[leg].packets;
}

uint64_t ut_txa30_stat_bytes(const ut_txa30_ctx* ctx, int leg) {
  return ctx->session.port_user_stats.common.port[leg].bytes;
}

uint64_t ut_txa30_rl_pads(const ut_txa30_ctx* ctx, int leg) {
  const struct st_tx_audio_session_rl_port* rl_port = &ctx->session.rl.port_info[leg];
  return (uint64_t)rl_port->stat_pad_pkts_burst + rl_port->stat_warmup_pkts_burst;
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
    rl_port->queue[j] = &ctx->pipe_queue[0][leg][j];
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

  ctx->pipe_case = *c;
  ops->type = ST30_TYPE_FRAME_LEVEL;
  ops->fmt = ST30_FMT_PCM24;
  ops->channel = 2;
  ops->sampling = ST30_SAMPLING_48K;
  ops->ptime = c->ptime;
  ops->num_port = c->num_port;
  ops->framebuff_cnt = 2;
  ops->flags = ST30_TX_FLAG_NOTIFY_EVENT;
  s->tx_pacing_way =
      c->pacing == UT_TXA30_PIPE_RL ? ST30_TX_PACING_WAY_RL : ST30_TX_PACING_WAY_TSC;
  for (int i = 0; i < c->num_port; i++)
    s->shared_queue[i] = c->pacing == UT_TXA30_PIPE_TSC_SHARED && !c->own_queue[i];
  s->tx_no_chain = c->copy;
  s->socket_id = (int)rte_socket_id();
  s->sample_size = st30_get_sample_size(ops->fmt);
  s->sample_num = st30_get_sample_num(ops->ptime, ops->sampling);
  s->pkt_len = st30_get_packet_size(ops->fmt, ops->ptime, ops->sampling, ops->channel);
  s->st30_pkt_size = s->pkt_len + sizeof(struct st_rfc3550_audio_hdr);
  s->st30_total_pkts = c->frame_pkts ? c->frame_pkts : 10;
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
    } else if (s->shared_queue[i]) {
      (void)snprintf(name, sizeof(name), "ut_txa30_pipe_%u", ring_idx++);
      mgr->ring[i] = rte_ring_create(
          name, c->mgr_ring ? c->mgr_ring : ST_TX_AUDIO_SESSIONS_RING_SIZE, s->socket_id,
          RING_F_MP_HTS_ENQ | RING_F_SC_DEQ);
      if (!mgr->ring[i]) return -ENOMEM;
      mgr->queue[i] = &ctx->pipe_queue[0][i][0];
    } else {
      s->queue[i] = &ctx->pipe_queue[0][i][0];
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

/* What a free would find now. The flush of a shared queue sends what the transmitter
 * has. */
static void ut_txa30_pipe_check_drained(struct ut_txa30_ctx* ctx) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  uint64_t want = (uint64_t)ctx->get_next_frame_calls * s->st30_total_pkts;

  if (!ctx->pipe_drain_on) return;
  bool drained = tx_audio_session_drained(s);
  s->ops.get_next_frame = ut_txa30_get_next_frame; /* the session goes on */
  if (!drained) return;
  ctx->pipe_drain.drained++;
  for (int i = 0; i < s->ops.num_port; i++) {
    uint64_t sent = ctx->pipe_accepted[i];
    if (s->shared_queue[i])
      sent += rte_ring_count(ctx->mgr.ring[i]) + (ctx->pipe_trs.inflight[i] ? 1 : 0);
    if (sent < want) ctx->pipe_drain.pkts_left++;
  }
}

void ut_txa30_pipe_set_wire_ns(ut_txa30_ctx* ctx, int leg, uint64_t ns) {
  ut_txr_set_drain_ns(ctx->pipe_ring[leg][0], ns);
}

void ut_txa30_pipe_watch_drained(ut_txa30_ctx* ctx, int frames) {
  ctx->pipe_drain_on = ctx->pipe_link_mode = true;
  ctx->app_frames = frames;
}

struct ut_tx_drain_watch ut_txa30_pipe_drain_watch(const ut_txa30_ctx* ctx) {
  return ctx->pipe_drain;
}

void ut_txa30_pipe_run(ut_txa30_ctx* ctx, uint64_t duration_ns, uint64_t step_ns) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  uint64_t end = ctx->mock_tsc_ns + duration_ns;

  ut_txa30_active_ctx = ctx;
  while (ctx->mock_tsc_ns < end && s->active && !ctx->pipe_first_alloc_fail &&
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
    ut_txa30_pipe_check_drained(ctx);
    if (tx_audio_session_shares(s)) st_audio_trs_tasklet_handler(&ctx->pipe_trs);
    ctx->mock_tsc_ns += step_ns;
    ctx->mock_ptp_ns += step_ns;
  }
  ut_txa30_active_ctx = NULL;
}

/* the pools a recovery left to a dead ring, freed as a port stop does */
static void ut_txa30_pipe_find_pool(struct rte_mempool* mp, void* arg) {
  if (!strncmp(mp->name, ST_TX_AUDIO_PREFIX "M", strlen(ST_TX_AUDIO_PREFIX) + 1))
    *(struct rte_mempool**)arg = mp;
}

static void ut_txa30_pipe_free_old_pools(void) {
  struct rte_mempool* mp;

  do {
    mp = NULL;
    rte_mempool_walk(ut_txa30_pipe_find_pool, &mp);
    rte_mempool_free(mp);
  } while (mp);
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
  for (int i = 0; i < ctx->pipe_dead_cnt; i++) ut_txr_destroy(ctx->pipe_dead[i]);
  ctx->pipe_dead_cnt = 0;
  for (int i = 0; i < ctx->pipe_held_cnt; i++) rte_pktmbuf_free(ctx->pipe_held[i]);
  ctx->pipe_held_cnt = 0;
  for (int i = 0; i <= UT_TXA30_PIPE_CHAIN; i++) {
    struct rte_mempool* mp = ut_txa30_pipe_mempool(ctx, i);
    if (mp && rte_mempool_in_use_count(mp)) ret = -EBUSY;
  }
  if (s->packet_ring) ut_ring_drain(s->packet_ring);
  tx_audio_session_uinit_sw(mgr, s);
  if (s->recovery_idx) ut_txa30_pipe_free_old_pools();
  rte_mempool_free(ctx->pipe_pad_pool);
  ctx->pipe_pad_pool = NULL;
  ctx->pipe_on = false;
  return ret;
}

void ut_txa30_set_hang_ns(ut_txa30_ctx* ctx, uint64_t hang_ns) {
  ctx->mgr.tx_hang_detect_time_thresh = hang_ns;
}

void ut_txa30_pipe_set_link(ut_txa30_ctx* ctx, int leg, bool up) {
  ctx->pipe_link_mode = true;
  ctx->pipe_flag_down[leg] = !up;
  ctx->pipe_flag_at[leg] = ctx->mock_tsc_ns + (uint64_t)MT_ADMIN_LINK_POLL_US * NS_PER_US;
  if (up) ctx->pipe_stale_at_up[leg] = ut_txr_in_use(ctx->pipe_ring[leg][0]);
  for (int j = 0; j < ST30_TX_RL_QUEUES_USED; j++) {
    struct ut_txr* r = ctx->pipe_ring[leg][j];
    if (!r) continue;
    if (up)
      ut_txr_resume(r, 1, ctx->mock_tsc_ns);
    else
      ut_txr_set_drain_ns(r, UT_TXR_HUNG);
  }
}

void ut_txa30_pipe_set_flag(ut_txa30_ctx* ctx, int leg, bool up) {
  rte_atomic32_set(&ctx->impl.inf[leg].link_down, !up);
}

void ut_txa30_pipe_lose_queue(ut_txa30_ctx* ctx, int leg, bool new_queue) {
  ctx->pipe_link_mode = true;
  ctx->pipe_free_queues = new_queue ? INT_MAX : 0;
  ut_txa30_pipe_hang(ctx, leg);
}

void ut_txa30_pipe_set_free_queues(ut_txa30_ctx* ctx, int nb, bool hung) {
  ctx->pipe_free_queues = nb;
  ctx->pipe_new_hung = hung;
}

void ut_txa30_pipe_end_stall(ut_txa30_ctx* ctx, int leg) {
  for (int j = 0; j < ST30_TX_RL_QUEUES_USED; j++)
    if (ctx->pipe_ring[leg][j])
      ut_txr_resume(ctx->pipe_ring[leg][j], 1, ctx->mock_tsc_ns);
}

void ut_txa30_pipe_set_kernel(ut_txa30_ctx* ctx) {
  for (int i = 0; i < MTL_PORT_MAX; i++)
    ctx->impl.user_para.pmd[i] = MTL_PMD_KERNEL_SOCKET;
}

void ut_txa30_pipe_refuse_leg(ut_txa30_ctx* ctx, int leg, int err) {
  ctx->pipe_link_mode = true;
  ctx->pipe_refuse_err[leg] = err;
}

void ut_txa30_pipe_refuse_every(ut_txa30_ctx* ctx, int every) {
  ctx->pipe_link_mode = true;
  ctx->pipe_refuse_every = every;
}

int ut_txa30_pipe_wrong_drops(const ut_txa30_ctx* ctx, int* lost) {
  int frames = RTE_MIN(ctx->pipe_dones, ctx->pipe_tries / ctx->session.st30_total_pkts);
  int wrong = 0;

  *lost = 0;
  for (int i = 0; i < frames; i++) {
    if (ctx->pipe_lost[i])
      (*lost)++;
    else if (ctx->pipe_told[i] == ST_FRAME_STATUS_DROPPED)
      wrong++;
  }
  return wrong;
}

void ut_txa30_pipe_refuse(ut_txa30_ctx* ctx, int bursts) {
  ctx->pipe_link_mode = true;
  ctx->pipe_refuse = bursts;
}

void ut_txa30_pipe_stop_frames(ut_txa30_ctx* ctx, bool stop) {
  ctx->pipe_no_frames = stop;
}

void ut_txa30_pipe_clear_event_flag(ut_txa30_ctx* ctx) {
  ctx->session.ops.flags &= ~ST30_TX_FLAG_NOTIFY_EVENT;
}

int ut_txa30_pipe_queues_lost(const ut_txa30_ctx* ctx) {
  return ctx->pipe_dead_cnt;
}

void ut_txa30_pipe_forget_hang(ut_txa30_ctx* ctx) {
  memset(ctx->session.tx_hang_told, 0, sizeof(ctx->session.tx_hang_told));
  ctx->session.tx_fatal = false;
}

int ut_txa30_pipe_attach(ut_txa30_ctx* ctx, int leg) {
  ut_txa30_active_ctx = ctx;
  int ret = tx_audio_sessions_mgr_init_hw(&ctx->impl, &ctx->mgr, (enum mtl_port)leg);
  ut_txa30_active_ctx = NULL;
  return ret;
}

int ut_txa30_pipe_put_rtp(ut_txa30_ctx* ctx, int pkts) {
  struct st_tx_audio_session_impl* s = &ctx->session;

  if (!s->packet_ring) s->packet_ring = ut_ring_create("ut_txa30_pipe_rtp", 32);
  if (!s->packet_ring) return -ENOMEM;
  s->ops.notify_rtp_done = ut_txa30_notify_rtp_done;
  for (int i = 0; i < pkts; i++) {
    struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());
    if (!m || rte_ring_sp_enqueue(s->packet_ring, m) < 0) return -ENOSPC;
  }
  return 0;
}

int ut_txa30_take_rtp_done(ut_txa30_ctx* ctx) {
  int n = ctx->rtp_done;
  ctx->rtp_done = 0;
  return n;
}

bool ut_txa30_get_mbuf_without_pool(void) {
  struct rte_ring* ring = ut_ring_create("ut_txa30_no_pool", 32);
  struct st_tx_audio_session_impl s = {.packet_ring = ring};
  struct st_tx_audio_session_handle_impl handle = {.type = MT_HANDLE_TX_AUDIO,
                                                   .impl = &s};
  void* usr = NULL;
  void* pkt = ring ? st30_tx_get_mbuf(&handle, &usr) : &s;
  rte_ring_free(ring);
  return pkt == NULL;
}

struct rte_mempool* ut_txa30_pipe_block_pool(ut_txa30_ctx* ctx) {
  const struct st_tx_audio_session_impl* s = &ctx->session;
  char name[64];

  (void)snprintf(name, sizeof(name), "%sM%dS%dP0_HDR_%d_%d", ST_TX_AUDIO_PREFIX,
                 ctx->mgr.idx, s->idx, s->recovery_idx + 1, ctx->impl.mempool_idx);
  return rte_pktmbuf_pool_create(name, 8, 0, 0, RTE_PKTMBUF_HEADROOM,
                                 (int)rte_socket_id());
}

void ut_txa30_take_events(ut_txa30_ctx* ctx, int* recovery, int* fatal) {
  *recovery = ctx->recovery_events;
  *fatal = ctx->fatal_events;
  ctx->recovery_events = 0;
  ctx->fatal_events = 0;
}

int ut_txa30_pipe_other_port_hang(ut_txa30_ctx* ctx) {
  struct mt_txq_entry other = {0};
  struct st_tx_audio_session_impl* s = &ctx->session;
  int idx = s->recovery_idx;

  ctx->mgr.queue[MTL_PORT_2] = &other;
  ctx->shared_on = true; /* mt_txq_get(): no queue */
  ctx->shared_no_queue = true;
  ctx->pipe_on = false;
  other.parent = &ctx->impl;
  ut_txa30_active_ctx = ctx;
  ctx->pipe_other_put = true;
  st_audio_queue_fatal_error(&ctx->impl, &ctx->mgr, MTL_PORT_2);
  ctx->pipe_other_put = false;
  ut_txa30_active_ctx = NULL;
  ctx->pipe_on = true;
  ctx->shared_on = false;
  return s->recovery_idx - idx;
}

void ut_txa30_pipe_mark(ut_txa30_ctx* ctx) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    ctx->pipe_lead_pads[i] = 0;
    ctx->pipe_accepted[i] = 0;
    ctx->pipe_max_late_ns[i] = INT64_MIN;
    ctx->pipe_last_accept_ns[i] = 0;
    ctx->pipe_min_gap_ns[i] = UINT64_MAX;
  }
}

void ut_txa30_pipe_get_told(ut_txa30_ctx* ctx, int* complete, int* dropped) {
  *complete = ctx->told[ST_FRAME_STATUS_COMPLETE];
  *dropped = ctx->told[ST_FRAME_STATUS_DROPPED];
  memset(ctx->told, 0, sizeof(ctx->told));
}

uint64_t ut_txa30_stat_frames(const ut_txa30_ctx* ctx, int leg) {
  return ctx->session.port_user_stats.common.port[leg].frames;
}

uint64_t ut_txa30_pipe_min_gap_ns(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_min_gap_ns[leg];
}

int ut_txa30_pipe_lead_pads(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_lead_pads[leg];
}

uint64_t ut_txa30_pipe_accepted(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_accepted[leg];
}

int64_t ut_txa30_pipe_max_late_ns(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_max_late_ns[leg];
}

uint16_t ut_txa30_pipe_stale_at_up(const ut_txa30_ctx* ctx, int leg) {
  return ctx->pipe_stale_at_up[leg];
}

void ut_txa30_set_link_down(ut_txa30_ctx* ctx, bool down) {
  for (int i = 0; i < MTL_PORT_MAX; i++)
    rte_atomic32_set(&ctx->impl.inf[i].link_down, down);
}

int ut_txa30_trs_refuse(ut_txa30_ctx* ctx, int port, uint64_t thresh_ns) {
  struct mt_txq_entry queue = {.parent = &ctx->impl, .burst = ut_txa30_refuse_burst};
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(ut_pool());

  if (!pkt) return -ENOMEM;
  ctx->mgr.tx_hang_detect_time_thresh = thresh_ns;
  ctx->mgr.queue[port] = &queue;
  ctx->pipe_other_put = true;
  ctx->shared_on = true; /* mt_txq_get(): no queue */
  ctx->shared_no_queue = true;
  ut_txa30_active_ctx = ctx;
  uint16_t ret = st_audio_trs_burst(&ctx->impl, &ctx->mgr, (enum mtl_port)port, pkt);
  ut_txa30_active_ctx = NULL;
  ctx->shared_on = false;
  ctx->pipe_other_put = false;
  ctx->mgr.queue[port] = NULL;
  if (!ret) rte_pktmbuf_free(pkt);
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
  ctx->mgr.tx_link[MTL_PORT_P].stat_drop = 0;
  ut_txa30_set_link_down(ctx, true);

  ut_txa30_active_ctx = ctx;
  st_audio_trs_session_tasklet(&ctx->impl, &trs, &ctx->mgr, MTL_PORT_P);
  ut_txa30_active_ctx = NULL;

  *bursts = ctx->mgr.stat_pkts_burst;
  *drops = ctx->mgr.tx_link[MTL_PORT_P].stat_drop;
  ctx->mgr.ring[MTL_PORT_P] = NULL;
  ctx->mgr.queue[MTL_PORT_P] = NULL;
  ut_ring_drain(ring);
  rte_ring_free(ring);
  rte_mempool_free(pool);
  return 0;
}

bool ut_txa30_hung(const ut_txa30_ctx* ctx, int port) {
  return ctx->mgr.tx_link[port].hung;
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

int ut_txa30_shared_setup(ut_txa30_ctx* ctx) {
  struct st_tx_audio_session_impl* s = &ctx->session;

  ctx->impl.user_para.num_ports = 1;
  ctx->impl.inf[MTL_PORT_P].nb_tx_desc = 64;
  s->socket_id = (int)rte_socket_id();
  s->shared_queue[MTL_SESSION_PORT_P] = true;
  s->tx_no_chain = true;
  s->pkt_len = 1;
  s->ops.num_port = 1;
  s->ops.type = ST30_TYPE_FRAME_LEVEL;
  s->trans_ring[MTL_SESSION_PORT_P] = mt_u64_fifo_init(32, s->socket_id);
  if (!s->trans_ring[MTL_SESSION_PORT_P]) return -ENOMEM;
  ctx->shared_on = true;
  ut_txa30_active_ctx = ctx;
  int ret = tx_audio_sessions_mgr_init_hw(&ctx->impl, &ctx->mgr, MTL_PORT_P);
  if (ret < 0) return ret;
  ctx->shared_ring = ctx->mgr.ring[MTL_PORT_P];
  return tx_audio_session_mempool_init(&ctx->impl, &ctx->mgr, s);
}

void ut_txa30_shared_teardown(ut_txa30_ctx* ctx) {
  tx_audio_session_uinit_trans_ring(&ctx->session);
  tx_audio_session_mempool_free(&ctx->session);
  tx_audio_sessions_mgr_uinit_hw(&ctx->mgr, MTL_PORT_P);
  ctx->shared_on = false;
  ut_txa30_active_ctx = NULL;
}

int ut_txa30_shared_hang(ut_txa30_ctx* ctx, enum ut_txa30_holder holder, bool new_queue,
                         bool* pool_freed) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct st_audio_transmitter_impl trs = {.parent = &ctx->impl, .mgr = &ctx->mgr};
  struct rte_mempool* pool = s->mbuf_mempool_hdr[MTL_SESSION_PORT_P];
  char name[RTE_MEMPOOL_NAMESIZE];

  (void)snprintf(name, sizeof(name), "%s", pool->name);
  trs.inflight[MTL_PORT_P] =
      rte_pktmbuf_alloc(holder == UT_TXA30_HELD_BY_TRS ? pool : ut_pool());
  if (!trs.inflight[MTL_PORT_P]) return -ENOMEM;
  if (holder == UT_TXA30_HELD_BY_BUILDER)
    s->inflight[MTL_SESSION_PORT_P] = rte_pktmbuf_alloc(pool);
  if (holder == UT_TXA30_HELD_BY_PACING)
    s->trans_ring_inflight[MTL_SESSION_PORT_P] = rte_pktmbuf_alloc(pool);

  ctx->shared_no_queue = !new_queue;
  ctx->mgr.tx_hang_detect_time_thresh = NS_PER_S;
  ctx->mock_tsc_ns += NS_PER_S;
  st_audio_trs_session_tasklet(&ctx->impl, &trs, &ctx->mgr, MTL_PORT_P);
  ctx->mock_tsc_ns += 2ull * NS_PER_S;
  st_audio_trs_session_tasklet(&ctx->impl, &trs, &ctx->mgr, MTL_PORT_P);

  pool = rte_mempool_lookup(name);
  *pool_freed = pool == NULL;
  /* a leaked pool would fail the pools of the tests that follow by its name */
  if (pool != s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]) rte_mempool_free(pool);
  s->inflight[MTL_SESSION_PORT_P] = NULL;
  s->trans_ring_inflight[MTL_SESSION_PORT_P] = NULL;
  return trs.inflight[MTL_PORT_P] ? -EIO : 0;
}

int ut_txa30_shared_attach(ut_txa30_ctx* ctx, bool* kept) {
  ctx->shared_no_queue = false;
  int ret = tx_audio_sessions_mgr_init_hw(&ctx->impl, &ctx->mgr, MTL_PORT_P);
  *kept =
      ctx->mgr.ring[MTL_PORT_P] == ctx->shared_ring && ctx->mgr.tx_link[MTL_PORT_P].renew;
  return ret;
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
  ops.rtp_timestamp_delta_us = s->ops.rtp_timestamp_delta_us;

  ctx->attach_probe = true;
  ctx->attach_txq_calls = 0;
  ut_txa30_active_ctx = ctx;
  int ret = tx_audio_session_attach(&ctx->impl, &ctx->mgr, s, &ops, ut_txa30_dst_mac);
  ctx->attach_probe = false;
  if (txq_requested) *txq_requested = ctx->attach_txq_calls > 0;
  if (chosen) *chosen = s->tx_pacing_way;
  return ret;
}

int64_t ut_txa30_attach_rtp_delta(ut_txa30_ctx* ctx, int32_t delta_us) {
  ctx->session.ops.rtp_timestamp_delta_us = delta_us;
  ut_txa30_attach_pacing(ctx, ST30_TX_PACING_WAY_TSC, ST30_PTIME_1MS, false, NULL, NULL);
  return (int64_t)ctx->session.pacing.rtp_delta_ns;
}

#include "experimental/media_time_harness.h"

static uint8_t ut_txa30_app_data[4096];

st30_tx_handle ut_txa30_app_create(void* session, struct st30_tx_ops* ops, int pkts) {
  ut_txa30_ctx* ctx = session;
  static unsigned int idx;
  struct st_tx_audio_session_impl* s = &ctx->session;
  char name[RTE_MEMPOOL_NAMESIZE];

  snprintf(name, sizeof(name), "ut_txa30_app_%u", idx++);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] =
      rte_pktmbuf_pool_create(name, 128, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  s->trans_ring[MTL_SESSION_PORT_P] = mt_u64_fifo_init(64, (int)rte_socket_id());
  if (!s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] || !s->trans_ring[MTL_SESSION_PORT_P])
    return NULL;
  s->trans_ring_thresh = 64;
  struct {
    struct st_frame_trans frames[UT_APP_FRAMES];
    struct st_tx_audio_session_handle_impl handle;
  }* app = calloc(1, sizeof(*app));
  struct st_frame_trans* frames = (void*)app;
  if (!frames) return NULL;
  for (int i = 0; i < UT_APP_FRAMES; i++) {
    frames[i].addr = ut_txa30_app_data;
    frames[i].idx = i;
    frames[i].priv = s;
  }
  s->st30_frames = frames;
  s->st30_frames_cnt = UT_APP_FRAMES;
  s->pkt_len = 1;
  s->st30_total_pkts = pkts;
  s->st30_frame_stat = ST30_TX_STAT_WAIT_FRAME;
  s->calculate_time_cursor = true;
  s->tx_no_chain = true;
  s->ops.num_port = 1;
  s->ops.type = ST30_TYPE_FRAME_LEVEL;
  s->ops.flags = ops->flags;
  s->ops.rtp_timestamp_delta_us = ops->rtp_timestamp_delta_us;
  s->ops.priv = ops->priv;
  s->ops.get_next_frame = ops->get_next_frame;
  s->ops.notify_frame_done = ops->notify_frame_done;
  s->ops.notify_frame_late = ops->notify_frame_late;
  if (ut_txa30_set_ptime(ctx, ops->ptime, ops->sampling) < 0) return NULL;
  s->frames_per_sec = (int)(NS_PER_S / s->pacing.trs / pkts); /* as the attach */
  app->handle.type = MT_HANDLE_TX_AUDIO;
  app->handle.impl = s;
  return &app->handle;
}

void ut_txa30_app_teardown(ut_txa30_ctx* ctx) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct ut_app_pkt pkt;

  while (ut_txa30_app_run(ctx, ctx->mock_ptp_ns, 0, &pkt, 1));
  mt_u64_fifo_uinit(s->trans_ring[MTL_SESSION_PORT_P]);
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  s->trans_ring[MTL_SESSION_PORT_P] = NULL;
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  free(s->st30_frames);
  s->st30_frames = NULL;
}

int ut_txa30_app_run(ut_txa30_ctx* ctx, uint64_t now, int visits, struct ut_app_pkt* pkts,
                     int max) {
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct rte_mbuf* m = NULL;
  int n = 0;

  ctx->mock_ptp_ns = now;
  ctx->mock_tsc_ns = now;
  for (int i = 0; i < visits; i++) tx_audio_session_tasklet_frame(&ctx->impl, s);
  while (n < max && !mt_u64_fifo_get(s->trans_ring[MTL_SESSION_PORT_P], (uint64_t*)&m)) {
    pkts[n].rtp = ut_txa30_read_rtp_timestamp(m);
    pkts[n++].tsc = st_tx_mbuf_get_tsc(m);
    rte_pktmbuf_free(m);
  }
  return n;
}

int ut_txa30_free_then_get(ut_txa30_ctx* ctx, const struct ut_txa30_free_case* c) {
  struct mtl_main_impl* impl = &ctx->impl;
  struct mt_interface* inf = &impl->inf[MTL_PORT_P];
  struct st_tx_audio_session_impl* s = &ctx->session;
  struct mt_tx_queue queues[4];
  struct mt_txq_flow flow;
  int nb = c->rl ? ST30_TX_RL_QUEUES_USED : 1;
  struct mt_txq_entry** queue = c->mgr  ? &ctx->mgr.queue[0]
                                : c->rl ? s->rl.port_info[0].queue
                                        : &s->queue[0];

  memset(queues, 0, sizeof(queues));
  memset(&flow, 0, sizeof(flow));
  for (uint16_t q = 0; q < 4; q++) queues[q].queue_id = q;
  inf->tx_queues = queues;
  inf->nb_tx_q = (uint16_t)(nb + c->free_queues);
  mt_pthread_mutex_init(&inf->tx_queues_mutex, NULL);
  inf->pad = rte_pktmbuf_alloc(ut_pool());
  s->ops.num_port = 1;
  for (int j = 0; j < nb; j++) {
    queue[j] = mt_txq_get(impl, MTL_PORT_P, &flow);
    if (!queue[j]) return -ENOMEM;
  }
  (c->mgr ? &ctx->mgr.tx_link[0] : &s->tx_link[0])->hung = c->hung;
  if (c->shared_txq) impl->user_para.flags |= MTL_FLAG_SHARED_TX_QUEUE;
  ctx->free_stuck = c->stuck;
  ut_txa30_active_ctx = ctx;
  if (c->mgr)
    tx_audio_sessions_mgr_uinit_hw(&ctx->mgr, MTL_PORT_P);
  else if (c->rl)
    tx_audio_session_uinit_rl(impl, s);
  else
    tx_audio_session_uinit_queue(impl, s);
  ut_txa30_active_ctx = NULL;
  ctx->free_stuck = false;
  impl->user_para.flags = 0;

  struct mt_txq_entry* entry = mt_txq_get(impl, MTL_PORT_P, &flow);
  int id = entry ? (int)mt_txq_queue_id(entry) : -EIO;
  if (entry) mt_txq_put(entry);
  rte_pktmbuf_free(inf->pad);
  inf->pad = NULL;
  mt_pthread_mutex_destroy(&inf->tx_queues_mutex);
  inf->tx_queues = NULL;
  inf->nb_tx_q = 0;
  return id;
}
