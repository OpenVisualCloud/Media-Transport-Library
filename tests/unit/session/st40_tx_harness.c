/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <stdlib.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "common/ut_tx_ring.h"
#include "datapath/mt_queue.h"
#include "dev/mt_dev.h"
#include "mt_admin.h"
#include "mt_main.h"
#include "session/st40_tx_harness.h"
#include "st2110/st_tx_ancillary_session.h"

#define UT_PIPE_FRAMES_MAX 4096

static const struct rte_ether_addr ut_txa_dst_mac[MTL_SESSION_PORT_MAX];

struct ut_txa_ctx {
  struct mtl_main_impl impl;
  struct st_tx_ancillary_sessions_mgr mgr;
  struct st_tx_ancillary_session_impl session;
  struct st_frame_trans frame;
  struct st40_frame frame_data;
  uint64_t mock_ptp_ns;
  uint64_t mock_tsc_ns;
  enum st10_timestamp_fmt app_tfmt;
  uint64_t app_timestamp;
  int get_next_frame_calls;
  int frame_count;
  int notify_frame_done_calls;
  uint16_t notify_frame_done_idx;
  struct st40_tx_frame_meta notify_frame_done_meta;
  enum st40_tx_frame_status frame_status;
  int frame_refcnt;
  uint32_t packet_len;
  int notify_late_calls;
  uint64_t notify_late_last_delta;

  /* ut_txa_pipe_*(): the session and its transmitter over ut_txr rings */
  bool pipe_on;
  struct ut_txr* pipe_ring[MTL_SESSION_PORT_MAX];
  struct mt_txq_entry pipe_queue[2][MTL_SESSION_PORT_MAX]; /* in use, and the next */
  struct st_ancillary_transmitter_impl pipe_trs;
  struct rte_mbuf* pipe_held[UT_TXA_PIPE_HOLD_MAX];
  int pipe_held_cnt;
  uint64_t pipe_step;
  uint64_t pipe_first_alloc_fail;
  uint64_t pipe_first_burst_fail;
  bool pipe_drain_on; /* ut_txa_pipe_watch_drained() */
  struct ut_tx_drain_watch pipe_drain;
  /* ut_txa_pipe_set_link(): bursts may fail; the pkts each leg's ring took */
  bool pipe_link_mode;
  uint64_t pipe_flag_at[MTL_SESSION_PORT_MAX]; /* the poll sets link_down then, 0: none */
  bool pipe_flag_down[MTL_SESSION_PORT_MAX];
  uint64_t pipe_accepted[MTL_SESSION_PORT_MAX];
  int told[ST_FRAME_STATUS_MAX]; /* frame dones by status */
  struct ut_txa_pipe_case pipe_case;
  /* mt_txq_get() gives a new one for the leg marked fatal while free ones are left */
  int pipe_free_queues;
  bool pipe_new_hung; /* a new queue hangs too */
  int pipe_marked_leg;
  int pipe_gen[MTL_SESSION_PORT_MAX]; /* the entry in use */
  struct ut_txr* pipe_fresh;
  int pipe_refuse_err[MTL_SESSION_PORT_MAX];
  int pipe_refuse_every; /* ut_txa_pipe_refuse_every() */
  int pipe_tries;
  int pipe_dones;
  bool pipe_lost[UT_PIPE_FRAMES_MAX];
  enum st_frame_status pipe_told[UT_PIPE_FRAMES_MAX];
  int pipe_refuse; /* bursts to refuse yet */
  int pipe_old_pool_pkts;
  bool pipe_no_frames;
  int rtp_done;
  struct ut_txr* pipe_dead[UT_TXA_PIPE_DEAD_MAX];
  int pipe_dead_cnt;
  int recovery_events;
  int fatal_events;
  bool free_stuck; /* no queue drains */
};

static uint64_t ut_txa_ptp_time_fn(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)port;
  struct ut_txa_ctx* ctx = (struct ut_txa_ctx*)impl;
  return ctx->mock_ptp_ns;
}

static uint64_t ut_txa_tsc_time_fn(struct mtl_main_impl* impl) {
  struct ut_txa_ctx* ctx = (struct ut_txa_ctx*)impl;
  return ctx->mock_tsc_ns;
}

static int ut_txa_notify_frame_late(void* priv, uint64_t epoch_skipped) {
  struct ut_txa_ctx* ctx = priv;
  ctx->notify_late_calls++;
  ctx->notify_late_last_delta = epoch_skipped;
  return 0;
}

static int ut_txa_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                 struct st40_tx_frame_meta* meta) {
  struct ut_txa_ctx* ctx = priv;
  if (ctx->pipe_no_frames) return -EBUSY;
  if (ctx->get_next_frame_calls >= ctx->frame_count) return -EIO;
  ctx->get_next_frame_calls++;
  *next_frame_idx = 0;
  meta->tfmt = ctx->app_tfmt;
  meta->timestamp = ctx->app_timestamp;
  return 0;
}

static int ut_txa_notify_frame_done(void* priv, uint16_t frame_idx,
                                    struct st40_tx_frame_meta* meta) {
  struct ut_txa_ctx* ctx = priv;
  ctx->notify_frame_done_calls++;
  ctx->notify_frame_done_idx = frame_idx;
  ctx->notify_frame_done_meta = *meta;
  if (meta->status < ST_FRAME_STATUS_MAX) ctx->told[meta->status]++;
  if (ctx->pipe_dones < UT_PIPE_FRAMES_MAX)
    ctx->pipe_told[ctx->pipe_dones++] = meta->status;
  return 0;
}

static int ut_txa_notify_event(void* priv, enum st_event event, void* args) {
  struct ut_txa_ctx* ctx = priv;
  (void)args;
  if (event == ST_EVENT_RECOVERY_ERROR) ctx->recovery_events++;
  if (event == ST_EVENT_FATAL_ERROR) ctx->fatal_events++;
  return 0;
}

static int ut_txa_notify_rtp_done(void* priv) {
  ((struct ut_txa_ctx*)priv)->rtp_done++;
  return 0;
}

static struct ut_txa_ctx* ut_txa_active_ctx;

static uint16_t ut_txa_txq_burst(struct mt_txq_entry* entry, struct rte_mbuf** tx_pkts,
                                 uint16_t nb_pkts);
static struct mt_txq_entry* ut_txa_txq_get(struct mtl_main_impl* impl, enum mtl_port port,
                                           struct mt_txq_flow* flow);
static int ut_txa_txq_put(struct mt_txq_entry* entry);
static int ut_txa_txq_flush(struct mt_txq_entry* entry, struct rte_mbuf* pad);
static int ut_txa_txq_done_cleanup(struct mt_txq_entry* entry);
static int ut_txa_txq_fatal_error(struct mt_txq_entry* entry);
static int ut_txa_txq_fatal_clear(struct mt_txq_entry* entry);

#define mt_txq_flush ut_txa_txq_flush
#define mt_txq_fatal_clear ut_txa_txq_fatal_clear
#define mt_txq_get ut_txa_txq_get
#define mt_txq_put ut_txa_txq_put
#define mt_txq_done_cleanup ut_txa_txq_done_cleanup
#define mt_txq_fatal_error ut_txa_txq_fatal_error
#define mt_get_tsc ut_txa_tsc_time_fn
#define mt_txq_burst ut_txa_txq_burst
#include "st2110/st_tx_ancillary_session.c"
#define st_ancillary_transmitter_init ut_txa_unused_transmitter_init
#define st_ancillary_transmitter_uinit ut_txa_unused_transmitter_uinit
#include "st2110/st_ancillary_transmitter.c"
#undef st_ancillary_transmitter_uinit
#undef st_ancillary_transmitter_init
#undef mt_txq_burst
#undef mt_get_tsc
#undef mt_txq_fatal_error
#undef mt_txq_done_cleanup
#undef mt_txq_put
#undef mt_txq_get
#undef mt_txq_flush
#undef mt_txq_fatal_clear

static struct mt_txq_entry* ut_txa_txq_get(struct mtl_main_impl* impl, enum mtl_port port,
                                           struct mt_txq_flow* flow) {
  struct ut_txa_ctx* ctx = ut_txa_active_ctx;

  if (!ctx || !ctx->pipe_on) return mt_txq_get(impl, port, flow);
  const struct ut_txa_pipe_case* c = &ctx->pipe_case;
  int leg = ctx->pipe_marked_leg;
  if (!ctx->pipe_free_queues) return NULL;
  ctx->pipe_free_queues--;
  ctx->pipe_fresh = ut_txr_create((enum ut_txr_mode)c->ring_mode, c->nb_tx_desc[leg], 32,
                                  c->free_thresh, ctx->pipe_new_hung ? UT_TXR_HUNG : 1);
  return ctx->pipe_fresh ? &ctx->pipe_queue[!ctx->pipe_gen[leg]][leg] : NULL;
}

static int ut_txa_txq_flush(struct mt_txq_entry* entry, struct rte_mbuf* pad) {
  struct ut_txa_ctx* ctx = ut_txa_active_ctx;

  return ctx && ctx->free_stuck ? -EIO : mt_txq_flush(entry, pad);
}

static int ut_txa_txq_put(struct mt_txq_entry* entry) {
  struct ut_txa_ctx* ctx = ut_txa_active_ctx;

  if (!ctx || !ctx->pipe_on) return mt_txq_put(entry);
  if (ctx->pipe_dead_cnt >= UT_TXA_PIPE_DEAD_MAX) return -ENOSPC;
  int leg = ctx->pipe_marked_leg;
  ctx->pipe_dead[ctx->pipe_dead_cnt++] = ctx->pipe_ring[leg]; /* it keeps its mbufs */
  ctx->pipe_ring[leg] = ctx->pipe_fresh;
  ctx->pipe_gen[leg] = !ctx->pipe_gen[leg];
  return 0;
}

static int ut_txa_txq_done_cleanup(struct mt_txq_entry* entry) {
  if (ut_txa_active_ctx && ut_txa_active_ctx->pipe_on) return 0;
  return mt_txq_done_cleanup(entry);
}

static int ut_txa_txq_fatal_error(struct mt_txq_entry* entry) {
  struct ut_txa_ctx* ctx = ut_txa_active_ctx;

  if (!ctx || !ctx->pipe_on) return mt_txq_fatal_error(entry);
  ctx->pipe_marked_leg = (int)(entry - &ctx->pipe_queue[0][0]) % MTL_SESSION_PORT_MAX;
  return 0;
}

static int ut_txa_txq_fatal_clear(struct mt_txq_entry* entry) {
  if (ut_txa_active_ctx && ut_txa_active_ctx->pipe_on) return 0;
  return mt_txq_fatal_clear(entry);
}

static uint16_t ut_txa_txq_burst(struct mt_txq_entry* entry, struct rte_mbuf** tx_pkts,
                                 uint16_t nb_pkts) {
  struct ut_txa_ctx* ctx = ut_txa_active_ctx;

  if (!ctx || !ctx->pipe_on) return mt_txq_burst(entry, tx_pkts, nb_pkts);
  if (ctx->pipe_refuse) {
    ctx->pipe_refuse--;
    entry->refused = 0;
    return 0;
  }
  int leg = (int)(entry - &ctx->pipe_queue[0][0]) % MTL_SESSION_PORT_MAX;
  if (tx_pkts[0]->pool != ctx->session.mbuf_mempool_hdr[leg]) ctx->pipe_old_pool_pkts++;
  entry->refused = ctx->pipe_refuse_err[leg];
  int frame = ctx->pipe_tries++;
  if (ctx->pipe_refuse_every && ctx->pipe_tries % ctx->pipe_refuse_every == 0) {
    if (frame < UT_PIPE_FRAMES_MAX) ctx->pipe_lost[frame] = true;
    entry->refused = EPERM;
  }
  if (entry->refused) return 0;
  uint16_t tx = ut_txr_xmit(ctx->pipe_ring[leg], tx_pkts, nb_pkts, ctx->mock_tsc_ns);
  if (tx < nb_pkts && !ctx->pipe_first_burst_fail)
    ctx->pipe_first_burst_fail = ctx->pipe_step;
  ctx->pipe_accepted[leg] += tx;
  return tx;
}

int ut_txa_init(void) {
  return ut_eal_init();
}

ut_txa_ctx* ut_txa_create(void) {
  ut_txa_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.tsc_hz = rte_get_tsc_hz();
  ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn = ut_txa_ptp_time_fn;
  ctx->mgr.parent = &ctx->impl;
  ctx->mgr.max_idx = 1;
  rte_spinlock_init(&ctx->mgr.mutex[0]);
  ctx->session.mgr = &ctx->mgr;
  ctx->session.active = true;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) ctx->session.shared_queue[i] = true;
  ctx->mgr.tx_hang_detect_time_thresh = NS_PER_S;
  ut_txa_set_frame_time(ctx, NS_PER_MS);
  ctx->session.pacing.max_onward_epochs = 3;
  ctx->session.fps_tm.sampling_clock_rate = ST10_VIDEO_SAMPLING_RATE_90K;
  ctx->session.max_pkt_len = ST_PKT_MAX_ETHER_BYTES - sizeof(struct st_rfc8331_anc_hdr);
  ctx->session.ops.get_next_frame = ut_txa_get_next_frame;
  ctx->session.ops.notify_frame_done = ut_txa_notify_frame_done;
  ctx->session.ops.notify_frame_late = ut_txa_notify_frame_late;
  ctx->session.ops.notify_event = ut_txa_notify_event;
  ctx->session.ops.flags = ST40_TX_FLAG_NOTIFY_EVENT;
  ctx->session.ops.priv = ctx;
  ctx->frame_count = 1;
  ctx->mgr.sessions[0] = &ctx->session;
  return ctx;
}

void ut_txa_destroy(ut_txa_ctx* ctx) {
  ut_txa_cleanup_frame_tasklet(ctx);
  free(ctx);
}

void ut_txa_set_cur_epochs(ut_txa_ctx* ctx, uint64_t cur_epochs) {
  ctx->session.pacing.cur_epochs = cur_epochs;
}

void ut_txa_set_frame_time(ut_txa_ctx* ctx, uint32_t frame_time_ns) {
  ctx->session.pacing.frame_time = frame_time_ns;
  ctx->session.fps_tm.mul = NS_PER_S;
  ctx->session.fps_tm.den = (int)frame_time_ns;
}

int ut_txa_set_fps(ut_txa_ctx* ctx, enum st_fps fps) {
  if (st_get_fps_timing(fps, &ctx->session.fps_tm) < 0) return -EINVAL;
  return tx_ancillary_session_init_pacing(&ctx->session);
}

void ut_txa_set_user_pacing(ut_txa_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST40_TX_FLAG_USER_PACING;
  else
    ctx->session.ops.flags &= ~ST40_TX_FLAG_USER_PACING;
}

void ut_txa_set_exact_user_pacing(ut_txa_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST40_TX_FLAG_EXACT_USER_PACING;
  else
    ctx->session.ops.flags &= ~ST40_TX_FLAG_EXACT_USER_PACING;
}

void ut_txa_set_user_timestamp(ut_txa_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST40_TX_FLAG_USER_TIMESTAMP;
  else
    ctx->session.ops.flags &= ~ST40_TX_FLAG_USER_TIMESTAMP;
}

void ut_txa_set_mock_ptp_time(ut_txa_ctx* ctx, uint64_t ptp_ns) {
  ctx->mock_ptp_ns = ptp_ns;
}

void ut_txa_set_mock_tsc_time(ut_txa_ctx* ctx, uint64_t tsc_ns) {
  ctx->mock_tsc_ns = tsc_ns;
}

uint64_t ut_txa_calc_epoch(ut_txa_ctx* ctx, uint64_t cur_tai, uint64_t required_tai) {
  return tx_ancillary_calc_epoch(&ctx->session, cur_tai, required_tai);
}

uint64_t ut_txa_pacing_required_tai(ut_txa_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                    uint64_t timestamp) {
  return tx_ancillary_pacing_required_tai(&ctx->session, tfmt, timestamp);
}

int ut_txa_sync_pacing(ut_txa_ctx* ctx, uint64_t required_tai) {
  return tx_ancillary_session_sync_pacing(&ctx->impl, &ctx->session, required_tai);
}

void ut_txa_update_rtp_time_stamp(ut_txa_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                  uint64_t timestamp) {
  tx_ancillary_update_rtp_time_stamp(&ctx->session, tfmt, timestamp);
}

int ut_txa_prepare_frame_tasklet(ut_txa_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                 uint64_t timestamp, unsigned int packets) {
  static unsigned int test_idx;
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  char ring_name[RTE_RING_NAMESIZE];

  if (!packets || packets > 2) return -EINVAL;
  ut_txa_cleanup_frame_tasklet(ctx);

  snprintf(pool_name, sizeof(pool_name), "ut_txa_pool_%u", test_idx);
  snprintf(ring_name, sizeof(ring_name), "ut_txa_ring_%u", test_idx++);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] =
      rte_pktmbuf_pool_create(pool_name, 32, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
  ctx->mgr.ring[MTL_PORT_P] = ut_ring_create(ring_name, 32);
  if (!s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] || !ctx->mgr.ring[MTL_PORT_P]) {
    ut_txa_cleanup_frame_tasklet(ctx);
    return -ENOMEM;
  }

  memset(&ctx->frame, 0, sizeof(ctx->frame));
  memset(&ctx->frame_data, 0, sizeof(ctx->frame_data));
  ctx->frame.addr = &ctx->frame_data;
  ctx->frame_data.meta_num = packets == 2 ? 2 : 0;
  s->st40_frames = &ctx->frame;
  s->st40_frames_cnt = 1;
  s->st40_frame_stat = ST40_TX_STAT_WAIT_FRAME;
  s->calculate_time_cursor = true;
  s->max_pkt_len = 1200;
  s->tx_no_chain = true;
  s->split_payload = packets == 2;
  s->ops.num_port = 1;
  s->ops.type = ST40_TYPE_FRAME_LEVEL;
  ctx->app_tfmt = tfmt;
  ctx->app_timestamp = timestamp;
  ctx->get_next_frame_calls = 0;
  ctx->notify_frame_done_calls = 0;
  memset(&ctx->notify_frame_done_meta, 0, sizeof(ctx->notify_frame_done_meta));
  return 0;
}

int ut_txa_prepare_rtp_tasklet(ut_txa_ctx* ctx) {
  static unsigned int test_idx;
  char ring_name[RTE_RING_NAMESIZE];
  int ret = ut_txa_prepare_frame_tasklet(ctx, ST10_TIMESTAMP_FMT_TAI, 0, 1);

  if (ret < 0) return ret;
  (void)snprintf(ring_name, sizeof(ring_name), "ut_txa_rtp_%u", test_idx++);
  ctx->session.packet_ring = ut_ring_create(ring_name, 32);
  if (!ctx->session.packet_ring) {
    ut_txa_cleanup_frame_tasklet(ctx);
    return -ENOMEM;
  }
  ctx->session.ops.type = ST40_TYPE_RTP_LEVEL;
  ctx->session.ops.notify_rtp_done = ut_txa_notify_rtp_done;
  return 0;
}

int ut_txa_add_rtp_r_leg(ut_txa_ctx* ctx, unsigned int r_mbufs) {
  static unsigned int test_idx;
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  char name[RTE_RING_NAMESIZE];

  (void)snprintf(name, sizeof(name), "ut_txa_rtp_r_%u", test_idx++);
  s->ops.num_port = 2;
  s->port_maps[MTL_SESSION_PORT_R] = MTL_PORT_R;
  ctx->mgr.ring[MTL_PORT_R] = ut_ring_create(name, 2); /* a ring of 2 holds 1 */
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] =
      rte_pktmbuf_pool_create(name, r_mbufs, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  return ctx->mgr.ring[MTL_PORT_R] && s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] ? 0
                                                                              : -ENOMEM;
}

void ut_txa_remove_r_leg(ut_txa_ctx* ctx) {
  struct st_tx_ancillary_session_impl* s = &ctx->session;

  if (ctx->mgr.ring[MTL_PORT_R]) ut_ring_drain(ctx->mgr.ring[MTL_PORT_R]);
  rte_ring_free(ctx->mgr.ring[MTL_PORT_R]);
  ctx->mgr.ring[MTL_PORT_R] = NULL;
  rte_pktmbuf_free(s->inflight[MTL_SESSION_PORT_R]);
  s->inflight[MTL_SESSION_PORT_R] = NULL;
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_R]);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = NULL;
}

int ut_txa_err_rtp_inflight_r(void) {
  return -STI_RTP_INFLIGHT_R_ENQUEUE_FAIL;
}

int ut_txa_put_app_rtp(ut_txa_ctx* ctx, const uint8_t* rtp, uint16_t len) {
  struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());

  if (!m) return -ENOMEM;
  if (rte_pktmbuf_tailroom(m) < sizeof(struct mt_udp_hdr) + len) {
    rte_pktmbuf_free(m);
    return -ENOSPC;
  }
  memcpy(rte_pktmbuf_mtod_offset(m, uint8_t*, sizeof(struct mt_udp_hdr)), rtp, len);
  m->data_len = sizeof(struct mt_udp_hdr) + len;
  m->pkt_len = m->data_len;
  if (rte_ring_sp_enqueue(ctx->session.packet_ring, m) < 0) {
    rte_pktmbuf_free(m);
    return -ENOSPC;
  }
  return 0;
}

int ut_txa_step_frame_tasklet(ut_txa_ctx* ctx) {
  return tx_ancillary_sessions_tasklet_handler(&ctx->mgr);
}

unsigned int ut_txa_queued_packets(const ut_txa_ctx* ctx) {
  if (!ctx->mgr.ring[MTL_PORT_P]) return 0;
  return rte_ring_count(ctx->mgr.ring[MTL_PORT_P]);
}

void ut_txa_set_frame_count(ut_txa_ctx* ctx, int frames) {
  ctx->frame_count = frames;
}

int ut_txa_pop_packet(ut_txa_ctx* ctx, uint64_t* packet_tsc, uint8_t* out, uint32_t cap) {
  struct rte_mbuf* packet = NULL;

  if (!ctx->mgr.ring[MTL_PORT_P] ||
      rte_ring_sc_dequeue(ctx->mgr.ring[MTL_PORT_P], (void**)&packet) < 0)
    return -ENOENT;
  int len = RTE_MIN(packet->pkt_len, cap);
  const void* data = rte_pktmbuf_read(packet, 0, len, out);
  if (data != out) memcpy(out, data, len);
  *packet_tsc = st_tx_mbuf_get_tsc(packet);
  rte_pktmbuf_free(packet);
  return len;
}

int ut_txa_pop_packet_tsc(ut_txa_ctx* ctx, uint64_t* packet_tsc) {
  struct rte_mbuf* packet = NULL;

  if (!ctx->mgr.ring[MTL_PORT_P] ||
      rte_ring_sc_dequeue(ctx->mgr.ring[MTL_PORT_P], (void**)&packet) < 0)
    return -ENOENT;
  *packet_tsc = st_tx_mbuf_get_tsc(packet);
  rte_pktmbuf_free(packet);
  return 0;
}

void ut_txa_cleanup_frame_tasklet(ut_txa_ctx* ctx) {
  struct st_tx_ancillary_session_impl* s;

  if (!ctx) return;
  s = &ctx->session;
  if (ctx->mgr.ring[MTL_PORT_P]) {
    ut_ring_drain(ctx->mgr.ring[MTL_PORT_P]);
    rte_ring_free(ctx->mgr.ring[MTL_PORT_P]);
    ctx->mgr.ring[MTL_PORT_P] = NULL;
  }
  if (s->packet_ring) {
    ut_ring_drain(s->packet_ring);
    rte_ring_free(s->packet_ring);
    s->packet_ring = NULL;
  }
  if (s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]) {
    rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
    s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  }
  s->mbuf_mempool_chain = NULL;
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = NULL;
  s->st40_frames = NULL;
}

int ut_txa_set_chain_r_dry(ut_txa_ctx* ctx) {
  static unsigned int test_idx;
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  struct rte_mempool* pool;

  (void)snprintf(pool_name, sizeof(pool_name), "ut_txa_dry_%u", test_idx++);
  /* P header and payload take both mbufs, so the R header alloc fails */
  pool = rte_pktmbuf_pool_create(pool_name, 2, 0, sizeof(struct mt_muf_priv_data),
                                 RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  if (!pool) return -ENOMEM;
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = pool;
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = pool;
  s->mbuf_mempool_chain = pool;
  s->tx_no_chain = false;
  s->ops.num_port = 2;
  return 0;
}

int ut_txa_put_mbuf_dying(unsigned int* leaked) {
  struct st_tx_ancillary_session_handle_impl handle = {.type = MT_HANDLE_TX_ANC,
                                                       .lc_destroying = 1};
  unsigned int in_use = rte_mempool_in_use_count(ut_pool());
  struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());

  if (!m) return -ENOMEM;
  int ret = st40_tx_put_mbuf(&handle, m, 100);
  *leaked = rte_mempool_in_use_count(ut_pool()) - in_use;
  if (*leaked) rte_pktmbuf_free(m);
  return ret;
}

unsigned int ut_txa_chain_pool_in_use(const ut_txa_ctx* ctx) {
  return rte_mempool_in_use_count(ctx->session.mbuf_mempool_chain);
}

int ut_txa_run_frame_tasklet(ut_txa_ctx* ctx, enum st10_timestamp_fmt tfmt,
                             uint64_t timestamp, uint64_t* packet_tsc) {
  int ret = ut_txa_prepare_frame_tasklet(ctx, tfmt, timestamp, 1);
  if (ret < 0) return ret;

  ut_txa_step_frame_tasklet(ctx);
  ctx->mock_tsc_ns = (uint64_t)ctx->session.pacing.tsc_time_cursor;
  ut_txa_step_frame_tasklet(ctx);
  ctx->frame_status = ctx->session.st40_frame_stat;
  ctx->frame_refcnt = rte_atomic32_read(&ctx->frame.refcnt);
  ret = ut_txa_pop_packet_tsc(ctx, packet_tsc);
  ctx->packet_len = ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].bytes;
  ut_txa_cleanup_frame_tasklet(ctx);
  return ret;
}

uint64_t ut_txa_cur_epochs(const ut_txa_ctx* ctx) {
  return ctx->session.pacing.cur_epochs;
}

uint64_t ut_txa_ptp_time_cursor(const ut_txa_ctx* ctx) {
  return (uint64_t)ctx->session.pacing.ptp_time_cursor;
}

uint64_t ut_txa_tsc_time_cursor(const ut_txa_ctx* ctx) {
  return (uint64_t)ctx->session.pacing.tsc_time_cursor;
}

uint64_t ut_txa_stat_epoch_onward(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_epoch_onward;
}

uint64_t ut_txa_stat_epoch_drop(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_epoch_drop;
}

uint64_t ut_txa_stat_error_user_timestamp(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_error_user_timestamp;
}

uint64_t ut_txa_stat_epoch_mismatch(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_epoch_mismatch;
}

void ut_txa_log_stat(ut_txa_ctx* ctx) {
  tx_ancillary_session_stat(&ctx->session);
}

uint64_t ut_txa_stat_exceed_frame_time(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_exceed_frame_time;
}

int ut_txa_notify_late_calls(const ut_txa_ctx* ctx) {
  return ctx->notify_late_calls;
}

uint64_t ut_txa_notify_late_last_delta(const ut_txa_ctx* ctx) {
  return ctx->notify_late_last_delta;
}

int ut_txa_get_next_frame_calls(const ut_txa_ctx* ctx) {
  return ctx->get_next_frame_calls;
}

int ut_txa_notify_frame_done_calls(const ut_txa_ctx* ctx) {
  return ctx->notify_frame_done_calls;
}

uint16_t ut_txa_notify_frame_done_idx(const ut_txa_ctx* ctx) {
  return ctx->notify_frame_done_idx;
}

uint64_t ut_txa_notify_frame_done_epoch(const ut_txa_ctx* ctx) {
  return ctx->notify_frame_done_meta.epoch;
}

uint64_t ut_txa_notify_frame_done_timestamp(const ut_txa_ctx* ctx) {
  return ctx->notify_frame_done_meta.timestamp;
}

enum st10_timestamp_fmt ut_txa_notify_frame_done_tfmt(const ut_txa_ctx* ctx) {
  return ctx->notify_frame_done_meta.tfmt;
}

uint32_t ut_txa_notify_frame_done_rtp_timestamp(const ut_txa_ctx* ctx) {
  return ctx->notify_frame_done_meta.rtp_timestamp;
}

bool ut_txa_frame_is_waiting(const ut_txa_ctx* ctx) {
  return ctx->frame_status == ST40_TX_STAT_WAIT_FRAME;
}

int ut_txa_frame_refcnt(const ut_txa_ctx* ctx) {
  return ctx->frame_refcnt;
}

uint64_t ut_txa_stat_port_build(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].build;
}

uint64_t ut_txa_stat_port_packets(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].packets;
}

uint64_t ut_txa_stat_port_bytes(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].bytes;
}

uint32_t ut_txa_packet_len(const ut_txa_ctx* ctx) {
  return ctx->packet_len;
}

uint64_t ut_txa_stat_port_frames(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].frames;
}

uint64_t ut_txa_stat_recoverable_error(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_recoverable_error;
}

uint64_t ut_txa_stat_unrecoverable_error(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_unrecoverable_error;
}

uint32_t ut_txa_rtp_time_stamp(const ut_txa_ctx* ctx) {
  return ctx->session.pacing.rtp_time_stamp;
}

void ut_txa_set_fmd(ut_txa_ctx* ctx, uint32_t fmd_dit, uint8_t fmd_k_bit) {
  ctx->session.ops.flags |= ST40_TX_FLAG_FAST_METADATA;
  ctx->session.ops.fmd_dit = fmd_dit;
  ctx->session.ops.fmd_k_bit = fmd_k_bit;
  ctx->session.max_pkt_len = ST_PKT_MAX_ETHER_BYTES - sizeof(struct st_fmd_hdr);
}

int ut_txa_init_hdr(ut_txa_ctx* ctx, uint8_t payload_type) {
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  static const uint8_t dip[MTL_IP_ADDR_LEN] = {239, 1, 1, 1};

  s->ops.payload_type = payload_type;
  s->ops.flags |= ST40_TX_FLAG_USER_P_MAC;
  memcpy(s->ops.dip_addr[MTL_SESSION_PORT_P], dip, sizeof(dip));
  ctx->impl.inf[MTL_PORT_P].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
  return tx_ancillary_session_init_hdr(&ctx->impl, &ctx->mgr, s, MTL_SESSION_PORT_P,
                                       ut_txa_dst_mac);
}

void ut_txa_set_frame_payload(ut_txa_ctx* ctx, uint8_t* data, uint32_t size) {
  struct st_tx_ancillary_session_impl* s = &ctx->session;

  ctx->frame.addr = &ctx->frame_data;
  ctx->frame_data.data = data;
  ctx->frame_data.data_size = size;
  s->st40_frames = &ctx->frame;
  s->st40_frames_cnt = 1;
  s->st40_frame_idx = 0;
  s->st40_total_pkts = 1;
  s->st40_pkt_idx = 0;
}

void ut_txa_set_anc_meta(ut_txa_ctx* ctx, uint16_t udw_size, uint32_t meta_num) {
  for (uint32_t i = 0; i < meta_num; i++) {
    memset(&ctx->frame_data.meta[i], 0, sizeof(ctx->frame_data.meta[i]));
    ctx->frame_data.meta[i].did = 0x41;
    ctx->frame_data.meta[i].sdid = 0x05;
    ctx->frame_data.meta[i].udw_size = udw_size;
  }
  ctx->frame_data.meta_num = meta_num;
}

void ut_txa_set_ssrc(ut_txa_ctx* ctx, uint32_t ssrc) {
  ctx->session.ops.ssrc = ssrc;
}

void ut_txa_set_seq(ut_txa_ctx* ctx, uint16_t seq) {
  ctx->session.st40_seq_id = seq;
}

struct rte_mbuf* ut_txa_alloc_mbuf(size_t room) {
  struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());
  if (!m) return NULL;
  if (room > m->buf_len) {
    rte_pktmbuf_free(m);
    return NULL;
  }
  m->data_off = (uint16_t)(m->buf_len - room);
  return m;
}

void ut_txa_free_mbuf(struct rte_mbuf* m) {
  rte_pktmbuf_free(m);
}

int ut_txa_build_packet(ut_txa_ctx* ctx, struct rte_mbuf* pkt) {
  return tx_ancillary_session_build_packet(&ctx->session, pkt);
}

int ut_txa_build_rtp_packet(ut_txa_ctx* ctx, struct rte_mbuf* pkt) {
  return tx_ancillary_session_build_rtp_packet(&ctx->session, pkt,
                                               ctx->session.st40_anc_idx);
}

int ut_txa_attach_shares(ut_txa_ctx* ctx, const enum mtl_pmd_type pmd[2],
                         bool shares[2]) {
  struct st40_tx_ops ops;
  struct mt_txq_entry queue;

  memset(&ops, 0, sizeof(ops));
  memset(&queue, 0, sizeof(queue));
  ctx->impl.user_para.num_ports = 2;
  ops.num_port = 2;
  for (int i = 0; i < 2; i++) {
    (void)snprintf(ctx->impl.user_para.port[i], MTL_PORT_MAX_LEN, "ut_txa_p%d", i);
    (void)snprintf(ops.port[i], MTL_PORT_MAX_LEN, "ut_txa_p%d", i);
    ctx->impl.user_para.pmd[i] = pmd[i];
    /* an attach that takes the manager's queue asks for a new one, as it is hung */
    ctx->mgr.queue[i] = &queue;
    ctx->mgr.tx_link[i].hung = true;
  }
  /* stops the attach past the ports and before any resource */
  ops.fps = ST_FPS_MAX;
  int ret = tx_ancillary_session_attach(&ctx->impl, &ctx->mgr, &ctx->session, &ops,
                                        ut_txa_dst_mac);
  for (int i = 0; i < 2; i++) {
    shares[i] = ctx->mgr.tx_link[i].renew;
    ctx->mgr.queue[i] = NULL;
    memset(&ctx->mgr.tx_link[i], 0, sizeof(ctx->mgr.tx_link[i]));
  }
  return ret < 0 ? 0 : -EIO;
}

int ut_txa_attach_ports(ut_txa_ctx* ctx, bool random_src_port) {
  struct st40_tx_ops ops;

  memset(&ops, 0, sizeof(ops));
  ctx->impl.user_para.num_ports = 1;
  if (random_src_port) ctx->impl.user_para.flags |= MTL_FLAG_RANDOM_SRC_PORT;
  (void)snprintf(ctx->impl.user_para.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut_txa_p0");
  ops.num_port = 1;
  (void)snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut_txa_p0");
  /* the attach stops at the value below, past the ports and before any resource */
  ops.flags = ST40_TX_FLAG_DEDICATE_QUEUE | ST40_TX_FLAG_USER_P_MAC;
  ops.fps = ST_FPS_MAX;
  return tx_ancillary_session_attach(&ctx->impl, &ctx->mgr, &ctx->session, &ops,
                                     ut_txa_dst_mac) < 0
             ? 0
             : -EIO;
}

int ut_txa_update_dst_no_port(ut_txa_ctx* ctx) {
  struct st_tx_dest_info dst = {.dip_addr = {{239, 1, 1, 2}}};

  ctx->impl.inf[MTL_PORT_P].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
  return tx_ancillary_session_update_dst(&ctx->impl, &ctx->mgr, &ctx->session, &dst,
                                         ut_txa_dst_mac);
}

uint16_t ut_txa_dst_port(const ut_txa_ctx* ctx) {
  return ctx->session.st40_dst_port[MTL_SESSION_PORT_P];
}

uint16_t ut_txa_src_port(const ut_txa_ctx* ctx) {
  return ctx->session.st40_src_port[MTL_SESSION_PORT_P];
}

uint8_t* ut_txa_pkt_data(struct rte_mbuf* pkt) {
  return rte_pktmbuf_mtod(pkt, uint8_t*);
}

uint32_t ut_txa_pkt_data_len(const struct rte_mbuf* pkt) {
  return pkt->data_len;
}

uint32_t ut_txa_pkt_pkt_len(const struct rte_mbuf* pkt) {
  return pkt->pkt_len;
}

void ut_txa_set_pkt_len(struct rte_mbuf* pkt, uint32_t len) {
  pkt->data_len = len;
  pkt->pkt_len = len;
}

size_t ut_txa_udp_hdr_len(void) {
  return sizeof(struct mt_udp_hdr);
}

size_t ut_txa_fmd_hdr_len(void) {
  return sizeof(struct st_fmd_hdr);
}

size_t ut_txa_chain_room(void) {
  return ST_PKT_MAX_ETHER_BYTES - sizeof(struct mt_udp_hdr);
}

int ut_txa_stat_build_ret_code(const ut_txa_ctx* ctx) {
  return ctx->session.stat_build_ret_code;
}

int ut_txa_err_anc_too_large(void) {
  return -STI_FRAME_ANC_TOO_LARGE;
}

bool ut_txa_session_waiting_frame(const ut_txa_ctx* ctx) {
  return ctx->session.st40_frame_stat == ST40_TX_STAT_WAIT_FRAME;
}

void ut_txa_set_rtp_level(ut_txa_ctx* ctx, bool interlaced) {
  ctx->session.ops.type = ST40_TYPE_RTP_LEVEL;
  ctx->session.ops.interlaced = interlaced;
  ctx->session.ops.num_port = 1;
}

int ut_txa_rtp_update_packet(ut_txa_ctx* ctx, struct rte_mbuf* pkt) {
  return tx_ancillary_session_rtp_update_packet(&ctx->impl, &ctx->session, pkt);
}

int ut_txa_build_packet_chain(ut_txa_ctx* ctx, struct rte_mbuf* pkt,
                              struct rte_mbuf* rtp) {
  return tx_ancillary_session_build_packet_chain(&ctx->impl, &ctx->session, pkt, rtp,
                                                 MTL_SESSION_PORT_P);
}

uint64_t ut_txa_stat_interlace_first(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.stat_interlace_first_field;
}

uint64_t ut_txa_stat_interlace_second(const ut_txa_ctx* ctx) {
  return ctx->session.port_user_stats.stat_interlace_second_field;
}

int ut_txa_ops_check(uint32_t flags, uint32_t fmd_dit, uint8_t fmd_k_bit,
                     uint8_t payload_type) {
  struct st40_tx_ops ops;
  static const uint8_t dip[MTL_IP_ADDR_LEN] = {239, 1, 1, 1};

  memset(&ops, 0, sizeof(ops));
  ops.num_port = 1;
  memcpy(ops.dip_addr[MTL_SESSION_PORT_P], dip, sizeof(dip));
  ops.type = ST40_TYPE_FRAME_LEVEL;
  ops.framebuff_cnt = 1;
  ops.get_next_frame = ut_txa_get_next_frame;
  ops.flags = flags;
  ops.fmd_dit = fmd_dit;
  ops.fmd_k_bit = fmd_k_bit;
  ops.payload_type = payload_type;
  return tx_ancillary_ops_check(&ops);
}

/* ── session and transmitter over modeled NIC rings ───────────────────── */

static struct rte_mempool* ut_txa_pipe_pool(unsigned int n, uint16_t data_room) {
  static unsigned int pool_idx;
  char name[RTE_MEMPOOL_NAMESIZE];

  (void)snprintf(name, sizeof(name), "ut_txa_pipe_%u", pool_idx++);
  return rte_pktmbuf_pool_create(name, n, 0, sizeof(struct mt_muf_priv_data),
                                 RTE_PKTMBUF_HEADROOM + data_room, (int)rte_socket_id());
}

static int ut_txa_pipe_hold(struct ut_txa_ctx* ctx, struct rte_mempool* pool,
                            unsigned int n) {
  for (unsigned int i = 0; i < n; i++) {
    if (ctx->pipe_held_cnt >= UT_TXA_PIPE_HOLD_MAX) return -ENOSPC;
    struct rte_mbuf* m = rte_pktmbuf_alloc(pool);
    if (!m) return -ENOMEM;
    ctx->pipe_held[ctx->pipe_held_cnt++] = m;
  }
  return 0;
}

static int ut_txa_pipe_pools(struct ut_txa_ctx* ctx, const struct ut_txa_pipe_case* c) {
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  uint16_t chain_room = ST_PKT_MAX_ETHER_BYTES - sizeof(struct mt_udp_hdr);
  uint16_t hdr_room = sizeof(struct mt_udp_hdr) + (s->tx_no_chain ? chain_room : 0);

  if (!c->hdr_pool[MTL_SESSION_PORT_P])
    return tx_ancillary_session_mempool_init(&ctx->impl, &ctx->mgr, s);
  for (int i = 0; i < c->num_port; i++) {
    s->mbuf_mempool_hdr[i] = ut_txa_pipe_pool(c->hdr_pool[i], hdr_room);
    if (!s->mbuf_mempool_hdr[i] ||
        ut_txa_pipe_hold(ctx, s->mbuf_mempool_hdr[i], c->hold) < 0)
      return -ENOMEM;
  }
  if (s->tx_no_chain) return 0;
  s->mbuf_mempool_chain = ut_txa_pipe_pool(c->chain_pool, chain_room);
  if (!s->mbuf_mempool_chain || ut_txa_pipe_hold(ctx, s->mbuf_mempool_chain, c->hold) < 0)
    return -ENOMEM;
  return 0;
}

int ut_txa_pipe_setup(ut_txa_ctx* ctx, const struct ut_txa_pipe_case* c) {
  static unsigned int ring_idx;
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  struct st_tx_ancillary_sessions_mgr* mgr = &ctx->mgr;
  char name[RTE_RING_NAMESIZE];

  memset(&ctx->frame, 0, sizeof(ctx->frame));
  memset(&ctx->frame_data, 0, sizeof(ctx->frame_data));
  ctx->frame.addr = &ctx->frame_data;
  ctx->frame_count = INT_MAX;
  s->st40_frames = &ctx->frame;
  s->st40_frames_cnt = 1;
  s->st40_frame_stat = ST40_TX_STAT_WAIT_FRAME;
  s->calculate_time_cursor = true;
  s->tx_no_chain = c->copy;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    s->shared_queue[i] = c->shared && !c->own_queue[i];
  s->socket_id = (int)rte_socket_id();
  s->ops.num_port = c->num_port;
  s->ops.type = ST40_TYPE_FRAME_LEVEL;
  if (ut_txa_set_fps(ctx, ST_FPS_P59_94) < 0) return -EINVAL;
  ctx->mock_ptp_ns = 1000ull * NS_PER_S;
  tx_ancillary_session_reset_pacing_epoch(&ctx->impl, s);
  ctx->impl.user_para.num_ports = c->num_port;
  ctx->pipe_case = *c;
  ctx->pipe_trs.parent = &ctx->impl;
  ctx->pipe_trs.mgr = mgr;
  for (int i = 0; i < c->num_port; i++) {
    struct mt_interface* inf = &ctx->impl.inf[i];
    inf->nb_tx_desc = c->nb_tx_desc[i];
    inf->tx_deep = c->nb_tx_desc[i] == MT_DEV_TX_DESC_DEEP;
    inf->ptp_get_time_fn = ut_txa_ptp_time_fn;
    s->port_maps[i] = (enum mtl_port)i;
    ctx->pipe_ring[i] = ut_txr_create((enum ut_txr_mode)c->ring_mode, c->nb_tx_desc[i],
                                      32, c->free_thresh, c->hung[i] ? UT_TXR_HUNG : 1);
    if (!ctx->pipe_ring[i]) return -ENOMEM;
    if (s->shared_queue[i]) {
      (void)snprintf(name, sizeof(name), "ut_txa_pipe_%u", ring_idx++);
      mgr->ring[i] = rte_ring_create(name, ST_TX_ANC_SESSIONS_RING_SIZE, s->socket_id,
                                     RING_F_MP_HTS_ENQ | RING_F_SC_DEQ);
      if (!mgr->ring[i]) return -ENOMEM;
      mgr->queue[i] = &ctx->pipe_queue[0][i];
    } else {
      s->queue[i] = &ctx->pipe_queue[0][i];
    }
  }
  if (ut_txa_pipe_pools(ctx, c) < 0) return -ENOMEM;
  ctx->pipe_on = true;
  return 0;
}

void ut_txa_pipe_hang(ut_txa_ctx* ctx, int leg) {
  ut_txr_set_drain_ns(ctx->pipe_ring[leg], UT_TXR_HUNG);
}

void ut_txa_pipe_set_link(ut_txa_ctx* ctx, int leg, bool up) {
  ctx->pipe_link_mode = true;
  ctx->pipe_flag_down[leg] = !up;
  ctx->pipe_flag_at[leg] = ctx->mock_tsc_ns + (uint64_t)MT_ADMIN_LINK_POLL_US * NS_PER_US;
  if (up)
    ut_txr_resume(ctx->pipe_ring[leg], 1, ctx->mock_tsc_ns);
  else
    ut_txr_set_drain_ns(ctx->pipe_ring[leg], UT_TXR_HUNG);
}

void ut_txa_pipe_set_flag(ut_txa_ctx* ctx, int leg, bool up) {
  rte_atomic32_set(&ctx->impl.inf[leg].link_down, !up);
}

void ut_txa_pipe_lose_queue(ut_txa_ctx* ctx, int leg, bool new_queue) {
  ctx->pipe_link_mode = true;
  ctx->pipe_free_queues = new_queue ? INT_MAX : 0;
  ut_txa_pipe_hang(ctx, leg);
}

void ut_txa_pipe_set_free_queues(ut_txa_ctx* ctx, int nb, bool hung) {
  ctx->pipe_free_queues = nb;
  ctx->pipe_new_hung = hung;
}

void ut_txa_pipe_end_stall(ut_txa_ctx* ctx, int leg) {
  ut_txr_resume(ctx->pipe_ring[leg], 1, ctx->mock_tsc_ns);
}

void ut_txa_pipe_set_kernel(ut_txa_ctx* ctx) {
  for (int i = 0; i < MTL_PORT_MAX; i++)
    ctx->impl.user_para.pmd[i] = MTL_PMD_KERNEL_SOCKET;
}

void ut_txa_pipe_refuse_leg(ut_txa_ctx* ctx, int leg, int err) {
  ctx->pipe_link_mode = true;
  ctx->pipe_refuse_err[leg] = err;
}

void ut_txa_pipe_refuse_every(ut_txa_ctx* ctx, int every) {
  ctx->pipe_link_mode = true;
  ctx->pipe_refuse_every = every;
}

int ut_txa_pipe_wrong_drops(const ut_txa_ctx* ctx, int* lost) {
  int frames = RTE_MIN(ctx->pipe_dones, ctx->pipe_tries);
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

void ut_txa_pipe_refuse(ut_txa_ctx* ctx, int bursts) {
  ctx->pipe_link_mode = true;
  ctx->pipe_refuse = bursts;
}

void ut_txa_pipe_stop_frames(ut_txa_ctx* ctx, bool stop) {
  ctx->pipe_no_frames = stop;
}

void ut_txa_pipe_clear_event_flag(ut_txa_ctx* ctx) {
  ctx->session.ops.flags &= ~ST40_TX_FLAG_NOTIFY_EVENT;
}

int ut_txa_pipe_old_pool_pkts(const ut_txa_ctx* ctx) {
  return ctx->pipe_old_pool_pkts;
}

struct rte_mempool* ut_txa_pipe_block_pool(ut_txa_ctx* ctx) {
  const struct st_tx_ancillary_session_impl* s = &ctx->session;
  char name[64];

  (void)snprintf(name, sizeof(name), "%sM%dS%dP0_HDR_%d_%d", ST_TX_ANCILLARY_PREFIX,
                 ctx->mgr.idx, s->idx, s->recovery_idx + 1, ctx->impl.mempool_idx);
  return rte_pktmbuf_pool_create(name, 8, 0, 0, RTE_PKTMBUF_HEADROOM,
                                 (int)rte_socket_id());
}

int ut_txa_pipe_queues_lost(const ut_txa_ctx* ctx) {
  return ctx->pipe_dead_cnt;
}

int ut_txa_pipe_put_rtp(ut_txa_ctx* ctx, int pkts) {
  struct st_tx_ancillary_session_impl* s = &ctx->session;

  if (!s->packet_ring) s->packet_ring = ut_ring_create("ut_txa_pipe_rtp", 32);
  if (!s->packet_ring) return -ENOMEM;
  s->ops.notify_rtp_done = ut_txa_notify_rtp_done;
  for (int i = 0; i < pkts; i++) {
    struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());
    if (!m || rte_ring_sp_enqueue(s->packet_ring, m) < 0) return -ENOSPC;
  }
  return 0;
}

int ut_txa_take_rtp_done(ut_txa_ctx* ctx) {
  int n = ctx->rtp_done;
  ctx->rtp_done = 0;
  return n;
}

void ut_txa_pipe_split(ut_txa_ctx* ctx, int pkts) {
  ctx->session.split_payload = true;
  ctx->frame_data.meta_num = pkts;
}

int ut_txa_pipe_attach(ut_txa_ctx* ctx, int leg) {
  ctx->pipe_free_queues = 1;
  ut_txa_active_ctx = ctx;
  int ret = tx_ancillary_sessions_mgr_init_hw(&ctx->impl, &ctx->mgr, (enum mtl_port)leg);
  ut_txa_active_ctx = NULL;
  return ret;
}

void ut_txa_take_events(ut_txa_ctx* ctx, int* recovery, int* fatal) {
  *recovery = ctx->recovery_events;
  *fatal = ctx->fatal_events;
  ctx->recovery_events = 0;
  ctx->fatal_events = 0;
}

void ut_txa_pipe_get_told(ut_txa_ctx* ctx, int* complete, int* dropped) {
  *complete = ctx->told[ST_FRAME_STATUS_COMPLETE];
  *dropped = ctx->told[ST_FRAME_STATUS_DROPPED];
  memset(ctx->told, 0, sizeof(ctx->told));
}

uint64_t ut_txa_pipe_take_accepted(ut_txa_ctx* ctx, int leg) {
  uint64_t n = ctx->pipe_accepted[leg];
  ctx->pipe_accepted[leg] = 0;
  return n;
}

uint64_t ut_txa_pipe_frames(const ut_txa_ctx* ctx, int leg) {
  return ctx->session.port_user_stats.common.port[leg].frames;
}

uint64_t ut_txa_pipe_packets(const ut_txa_ctx* ctx, int leg) {
  return ctx->session.port_user_stats.common.port[leg].packets;
}

static struct rte_mempool* ut_txa_pipe_mempool(const struct ut_txa_ctx* ctx, int pool) {
  const struct st_tx_ancillary_session_impl* s = &ctx->session;
  return pool < UT_TXA_PIPE_CHAIN ? s->mbuf_mempool_hdr[pool] : s->mbuf_mempool_chain;
}

static void ut_txa_pipe_note(struct ut_txa_ctx* ctx) {
  if (!ctx->pipe_first_alloc_fail &&
      ctx->session.stat_build_ret_code == -STI_FRAME_PKT_ALLOC_FAIL)
    ctx->pipe_first_alloc_fail = ctx->pipe_step;
}

/* What a free would find now. The flush of a shared queue sends what the transmitter
 * has. */
static void ut_txa_pipe_check_drained(struct ut_txa_ctx* ctx) {
  struct st_tx_ancillary_session_impl* s = &ctx->session;

  if (!ctx->pipe_drain_on) return;
  bool drained = tx_ancillary_session_drained(s);
  s->ops.get_next_frame = ut_txa_get_next_frame; /* the session goes on */
  if (!drained) return;
  ctx->pipe_drain.drained++;
  for (int i = 0; i < s->ops.num_port; i++) {
    uint64_t sent = ctx->pipe_accepted[i];
    if (s->shared_queue[i])
      sent += rte_ring_count(ctx->mgr.ring[i]) + (ctx->pipe_trs.inflight[i] ? 1 : 0);
    if (sent < (uint64_t)ctx->get_next_frame_calls) ctx->pipe_drain.pkts_left++;
  }
}

void ut_txa_pipe_set_wire_ns(ut_txa_ctx* ctx, int leg, uint64_t ns) {
  ut_txr_set_drain_ns(ctx->pipe_ring[leg], ns);
}

void ut_txa_pipe_watch_drained(ut_txa_ctx* ctx, int frames) {
  ctx->pipe_drain_on = true;
  ctx->frame_count = frames;
}

struct ut_tx_drain_watch ut_txa_pipe_drain_watch(const ut_txa_ctx* ctx) {
  return ctx->pipe_drain;
}

void ut_txa_pipe_run(ut_txa_ctx* ctx, uint64_t duration_ns, uint64_t step_ns) {
  uint64_t end = ctx->mock_tsc_ns + duration_ns;

  ut_txa_active_ctx = ctx;
  while (ctx->mock_tsc_ns < end && !ctx->pipe_first_alloc_fail &&
         (!ctx->pipe_first_burst_fail || ctx->pipe_link_mode || ctx->pipe_drain_on)) {
    ctx->pipe_step++;
    for (int i = 0; i < ctx->session.ops.num_port; i++) {
      if (!ctx->pipe_flag_at[i] || ctx->mock_tsc_ns < ctx->pipe_flag_at[i]) continue;
      ctx->pipe_flag_at[i] = 0;
      rte_atomic32_set(&ctx->impl.inf[i].link_down, ctx->pipe_flag_down[i]);
    }
    tx_ancillary_sessions_tasklet_handler(&ctx->mgr);
    ut_txa_pipe_note(ctx);
    ut_txa_pipe_check_drained(ctx);
    if (tx_ancillary_session_shares(&ctx->session))
      st_ancillary_trs_tasklet_handler(&ctx->pipe_trs);
    ctx->mock_tsc_ns += step_ns;
    ctx->mock_ptp_ns += step_ns;
  }
  ut_txa_active_ctx = NULL;
}

/* the pools of the recoveries, held by a dead ring until a port stop */
static void ut_txa_pipe_find_pool(struct rte_mempool* mp, void* arg) {
  if (!strncmp(mp->name, ST_TX_ANCILLARY_PREFIX "M", strlen(ST_TX_ANCILLARY_PREFIX) + 1))
    *(struct rte_mempool**)arg = mp;
}

static void ut_txa_pipe_free_new_pools(void) {
  struct rte_mempool* mp;

  do {
    mp = NULL;
    rte_mempool_walk(ut_txa_pipe_find_pool, &mp);
    rte_mempool_free(mp);
  } while (mp);
}

int ut_txa_pipe_teardown(ut_txa_ctx* ctx) {
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  struct st_tx_ancillary_sessions_mgr* mgr = &ctx->mgr;
  int ret = 0;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    if (mgr->ring[i]) {
      ut_ring_drain(mgr->ring[i]);
      rte_ring_free(mgr->ring[i]);
      mgr->ring[i] = NULL;
    }
    rte_pktmbuf_free(ctx->pipe_trs.inflight[i]);
    ctx->pipe_trs.inflight[i] = NULL;
    rte_pktmbuf_free(s->inflight[i]);
    s->inflight[i] = NULL;
    ut_txr_destroy(ctx->pipe_ring[i]);
    ctx->pipe_ring[i] = NULL;
    mgr->queue[i] = NULL;
    s->queue[i] = NULL;
  }
  for (int i = 0; i < ctx->pipe_dead_cnt; i++) ut_txr_destroy(ctx->pipe_dead[i]);
  ctx->pipe_dead_cnt = 0;
  for (int i = 0; i < ctx->pipe_held_cnt; i++) rte_pktmbuf_free(ctx->pipe_held[i]);
  ctx->pipe_held_cnt = 0;
  for (int i = 0; i <= UT_TXA_PIPE_CHAIN; i++) {
    struct rte_mempool* mp = ut_txa_pipe_mempool(ctx, i);
    if (!mp) continue;
    if (rte_mempool_in_use_count(mp))
      ret = -EBUSY;
    else
      rte_mempool_free(mp);
  }
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = NULL;
  s->mbuf_mempool_chain = NULL;
  ut_txa_pipe_free_new_pools();
  if (s->packet_ring) ut_ring_drain(s->packet_ring);
  rte_ring_free(s->packet_ring);
  s->packet_ring = NULL;
  s->st40_frames = NULL;
  ctx->pipe_on = false;
  return ret;
}

uint64_t ut_txa_pipe_first_alloc_fail(const ut_txa_ctx* ctx) {
  return ctx->pipe_first_alloc_fail;
}

uint64_t ut_txa_pipe_first_burst_fail(const ut_txa_ctx* ctx) {
  return ctx->pipe_first_burst_fail;
}

unsigned int ut_txa_pipe_pool_size(const ut_txa_ctx* ctx, int pool) {
  const struct st_tx_ancillary_session_impl* s = &ctx->session;
  struct rte_mempool* mp =
      pool < UT_TXA_PIPE_CHAIN ? s->mbuf_mempool_hdr[pool] : s->mbuf_mempool_chain;
  return mp ? mp->size : 0;
}

unsigned int ut_txa_pipe_mempool_n(ut_txa_ctx* ctx, int leg) {
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  return tx_ancillary_session_mempool_n(&ctx->impl, s,
                                        mt_port_logic2phy(s->port_maps, leg));
}

#include "experimental/media_time_harness.h"

st40_tx_handle ut_txa_app_create(void* session, struct st40_tx_ops* ops, int pkts) {
  ut_txa_ctx* ctx = session;
  (void)pkts;
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  int ret = ut_txa_prepare_frame_tasklet(ctx, ST10_TIMESTAMP_FMT_TAI, 0, 1);

  if (ret < 0) return NULL;
  struct {
    struct st_frame_trans frames[UT_APP_FRAMES];
    struct st_tx_ancillary_session_handle_impl handle;
  }* app = calloc(1, sizeof(*app));
  struct st_frame_trans* frames = (void*)app;
  if (!frames) return NULL;
  for (int i = 0; i < UT_APP_FRAMES; i++) frames[i].addr = &ctx->frame_data;
  s->st40_frames = frames;
  s->st40_frames_cnt = UT_APP_FRAMES;
  s->ops.flags = ops->flags;
  s->ops.fps = ops->fps;
  s->ops.interlaced = ops->interlaced;
  s->ops.priv = ops->priv;
  s->ops.get_next_frame = ops->get_next_frame;
  s->ops.notify_frame_done = ops->notify_frame_done;
  s->ops.notify_frame_late = ops->notify_frame_late;
  if (ut_txa_set_fps(ctx, ops->fps) < 0) return NULL;
  app->handle.type = MT_HANDLE_TX_ANC;
  app->handle.impl = s;
  return &app->handle;
}

void ut_txa_app_teardown(ut_txa_ctx* ctx) {
  free(ctx->session.st40_frames);
  ut_txa_cleanup_frame_tasklet(ctx);
}

int ut_txa_app_run(ut_txa_ctx* ctx, uint64_t now, int visits, struct ut_app_pkt* pkts,
                   int max) {
  uint8_t data[256];
  int n = 0;

  ctx->mock_ptp_ns = now;
  ctx->mock_tsc_ns = now;
  for (int i = 0; i < visits; i++) ut_txa_step_frame_tasklet(ctx);
  while (n < max && ut_txa_pop_packet(ctx, &pkts[n].tsc, data, sizeof(data)) > 0) {
    struct st_rfc3550_rtp_hdr* rtp =
        (struct st_rfc3550_rtp_hdr*)&data[sizeof(struct mt_udp_hdr)];
    struct st40_rfc8331_rtp_hdr anc = *(struct st40_rfc8331_rtp_hdr*)rtp;
    anc.swapped_first_hdr_chunk = ntohl(anc.swapped_first_hdr_chunk);
    pkts[n].field = anc.first_hdr_chunk.f;
    pkts[n++].rtp = ntohl(rtp->tmstamp);
  }
  return n;
}

int ut_txa_free_then_get(ut_txa_ctx* ctx, const struct ut_txa_free_case* c) {
  struct mtl_main_impl* impl = &ctx->impl;
  struct mt_interface* inf = &impl->inf[MTL_PORT_P];
  struct st_tx_ancillary_session_impl* s = &ctx->session;
  struct mt_tx_queue queues[4];
  struct mt_txq_flow flow;
  int nb = 1;
  struct mt_txq_entry** queue = c->mgr ? &ctx->mgr.queue[0] : &s->queue[0];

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
  ut_txa_active_ctx = ctx;
  if (c->mgr)
    tx_ancillary_sessions_mgr_uinit_hw(&ctx->mgr, MTL_PORT_P);
  else
    tx_ancillary_session_uinit_queue(impl, s);
  ut_txa_active_ctx = NULL;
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
