/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness for the ST 2110-20 (video) TX session unit tests.
 *
 * Includes the production st_tx_video_*.c files and st_video_transmitter.c
 * directly so their file-local static functions become visible in this
 * translation unit. Non-static symbols duplicate those in libmtl; this
 * object's definition preempts the shared library's. USDT is disabled to avoid
 * probe-semaphore link references.
 *
 * mt_get_tsc(), mt_txq_get(), mt_txq_burst() and, for tv_pacing_train(),
 * mt_txq_burst_busy(), mt_sleep_us(), mt_ptp_wait_stable() and
 * mt_wait_tsc_stable() are mocked with preprocessor
 * seams instead of any production source change: mt_main.h and
 * datapath/mt_queue.h are included first, under their real names, so their
 * include guards turn the copies the production files include into no-ops and
 * each `#define` below only rewrites call sites inside those files.
 * mt_get_ptp_time() needs no seam -- it dispatches through the production
 * `ptp_get_time_fn` field of `struct mt_interface`.
 */

#define _GNU_SOURCE /* sched_getcpu(), pthread_setaffinity_np() */
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "common/ut_fault.h"
#include "common/ut_tx_ring.h"
#include "datapath/mt_queue.h"
#include "dev/mt_dev.h"
#include "mt_main.h"
#include "mt_rtcp.h"
#include "session/st20_tx_harness.h"
#include "st2110/st_tx_video_session.h"

/* ── opaque context ───────────────────────────────────────────────────── */

#define UT_TXV_PIPE_EXT_MAX (4)
#define UT_TXV_PIPE_DEAD_MAX (8)
#define UT_TXV_RECOVERY_HOLD_MAX (64)
#define UT_TXV_PIPE_FRAMES_MAX (8)

struct ut_txv_ctx {
  struct mtl_main_impl impl;
  struct st_tx_video_sessions_mgr mgr;
  struct st_tx_video_session_impl session;
  uint64_t mock_ptp_ns;
  uint64_t mock_tsc_ns;
  enum st10_timestamp_fmt app_tfmt;
  uint64_t app_timestamp;
  int get_next_frame_calls;
  bool app_busy;
  int peer_get_next_frame_calls;
  int lock_probe_runs;
  bool lock_probe_locked;
  int lock_probe_slot;
  int notify_frame_done_calls;
  uint16_t app_frame_idx;     /* the frame both get_next_frame() mocks hand over */
  size_t app_user_meta_size;  /* > 0: the user meta ut_txv_get_next_frame() hands over */
  size_t app_codestream_size; /* > 0: the size ut_txv_st22_get_next_frame() reports */
  uint64_t app_next_frame_ns; /* the mock clock time a get_next_frame() call takes */
  uint32_t nic_sent_frames;   /* zero copy: frames mt_txq_reclaim() frees */
  /* the rtcp queue of ut_txv_run_rtcp_visit(): its pkts, and when it was polled */
  struct rte_mbuf* rtcp_rx_pkts[4];
  uint16_t rtcp_rx_cnt;
  int rtcp_polls;
  int rtcp_next_calls_at_poll;
  int reclaim_calls;
  struct mt_txq_entry zc_queues[MTL_SESSION_PORT_MAX];
  int leg_reclaims[MTL_SESSION_PORT_MAX];
  struct st_frame_trans zc_frames[UT_TXV_ZC_FRAMES];
  uint8_t zc_data[UT_TXV_ZC_FRAMES][UT_TXV_FRAME_SIZE];
  uint16_t notify_frame_done_idx;
  struct st20_tx_frame_meta notify_frame_done_meta;
  enum st_frame_status notify_frame_done_status;
  enum st21_tx_frame_status frame_status;
  int frame_refcnt;
  int notify_late_calls;
  uint64_t notify_late_last_delta;
  int burst_calls;
  struct rte_mbuf* burst_packets[8];
  unsigned int burst_packets_count;
  struct rte_mbuf* held_hdr_mbuf;
  char hdr_pool_name[RTE_MEMPOOL_NAMESIZE];
  /* Owned by the ctx (not heap-allocated, unlike production's mt_rte_zmalloc())
   * so ut_txv_run_st22_next_frame_step() can point s->st22_info at it and
   * reclaim it for free when the ctx itself is destroyed. */
  struct st22_tx_video_info st22_info;
  struct st_tx_video_session_handle_impl handle;
  struct st20_tx_user_stats control_stats;
  struct st_frame_trans ext_frame;
  bool ext_frame_ready;
  void* rearm_buf;
  int rearm_ret;
  void* done_framebuffer;
  void* rearmed_framebuffer;
  bool build_on_done;
  unsigned int built_on_done;
  bool done_meta_kept;
  int txq_get_calls;
  enum mtl_port txq_get_port;
  uint64_t txq_get_bytes_per_sec;
  /* tv_pacing_train(): an RL queue of nb_tx_desc pads, which the shaper drains in
   * train_pad_ns per NORMAL pad of train_normal_len bytes, by their bytes */
  long double train_pad_ns;
  uint16_t train_normal_len;
  long double train_burst_trs; /* the CPU time of one burst call, in trs */
  bool train_rate_deferred;    /* ut_txv_set_train_rate_deferred() */
  bool train_init_pacing;      /* ut_txv_set_train_init_pacing() */
  bool
      no_trim_pads; /* ut_txv_init_rl_pacing() leaves s->trim_pad and pre_arm_pad empty */
  uint32_t rl_width; /* ut_txv_set_rl_format(), 0 for 1920x1080 */
  uint32_t rl_height;
  bool rl_interlaced;
  enum st_fps rl_fps;
  bool rl_layout; /* ut_txv_set_rl_layout() */
  enum st20_packing rl_packing;
  enum st20_fmt rl_fmt;
  uint16_t rl_nb_tx_desc;          /* 0 for 512 */
  enum ut_txv_pacing_way init_way; /* 0 for RL */
  struct mt_txq_entry rl_queue[MTL_SESSION_PORT_MAX];
  struct mt_tx_queue rl_txq[MTL_SESSION_PORT_MAX];
  bool rl_bps_set[MTL_SESSION_PORT_MAX];
  uint64_t rl_bps[MTL_SESSION_PORT_MAX];
  int trim_pad_tag;
  long double train_drain_end_ns;
  int visit_slice_lines; /* ut_txv_set_visit_slice_lines(), -1 for frame level */
  uint64_t visit_lag_ns; /* ut_txv_set_visit_lag_ns() */
  uint64_t lines_ns;     /* ut_txv_set_visit_lines_ns() */
  bool stale_stamps;     /* ut_txv_set_stale_stamps() */
  int migrated_refused;  /* trs_refused[] of the last ut_txv_run_migrate()'s new slot */
  int64_t r_budget;      /* ut_txv_set_redundant_budget() */
  uint64_t stale_stamp;
  uint64_t slept_ns;
  /* tv_queue_fatal_error(): each leg's queue [0] and its replacement [1] */
  struct mt_txq_entry recovery_queue[MTL_SESSION_PORT_MAX][2];
  struct mt_tx_queue recovery_txq[MTL_SESSION_PORT_MAX][2];
  uint64_t recovery_left_bps[MTL_SESSION_PORT_MAX]; /* ut_txv_recovery_set_left_bps() */
  int recovery_flush_ret[MTL_SESSION_PORT_MAX];
  int recovery_flushes[MTL_SESSION_PORT_MAX];
  int recovery_fallback_flushes[MTL_SESSION_PORT_MAX];
  int recovery_warns;
  bool recovery_no_txq; /* ut_txv_recovery_fail_txq_get() */
  int recovery_done_cleanups[MTL_SESSION_PORT_MAX];
  struct st_frame_trans recovery_frame;
  int fatal_events;
  int recovery_events;
  /* ut_txv_pipe_*(): the builder and the TSC transmitter over a ut_txr ring a leg */
  bool pipe_on;
  struct ut_txr* pipe_ring[MTL_SESSION_PORT_MAX];
  struct mt_txq_entry pipe_queue[MTL_SESSION_PORT_MAX];
  int pipe_done_cleanups[MTL_SESSION_PORT_MAX];
  struct rte_mbuf* pipe_held[UT_TXV_PIPE_HOLD_MAX];
  int pipe_held_cnt;
  uint16_t pipe_next_frame;
  uint64_t pipe_step;
  uint64_t pipe_first_frame_busy;
  uint64_t pipe_frames_asked;
  uint64_t pipe_first_alloc_fail;
  uint64_t pipe_first_burst_fail;
  /* ut_txv_pipe_build(): the pkts of each leg, [freed, cnt) still out */
  struct rte_mbuf* pipe_built[MTL_SESSION_PORT_MAX][UT_TXV_PIPE_BUILT_MAX];
  int pipe_built_cnt[MTL_SESSION_PORT_MAX];
  int pipe_built_freed[MTL_SESSION_PORT_MAX];
  int pipe_flush_ret[MTL_SESSION_PORT_MAX];
  /* notify_frame_done calls when a leg's first flush started */
  bool flush_seen[MTL_SESSION_PORT_MAX];
  int done_at_flush[MTL_SESSION_PORT_MAX];
  bool recovery_owns_pools;
  uint8_t recovery_data[UT_TXV_FRAME_SIZE];
  /* ut_txv_pipe_set_link(): bursts may fail; what each leg's ring took since the mark */
  bool pipe_link_mode;
  bool pipe_refuse[MTL_SESSION_PORT_MAX]; /* ut_txv_pipe_set_socket() */
  int pipe_refuse_err[MTL_SESSION_PORT_MAX];
  uint64_t pipe_flag_at[MTL_SESSION_PORT_MAX]; /* the poll sets link_down then, 0: none */
  bool pipe_flag_down[MTL_SESSION_PORT_MAX];
  uint64_t pipe_accepted[MTL_SESSION_PORT_MAX];
  int64_t pipe_max_late_ns[MTL_SESSION_PORT_MAX];
  uint64_t pipe_last_ptp[MTL_SESSION_PORT_MAX]; /* of the last pkt the ring took */
  bool pipe_drain_on;                           /* ut_txv_pipe_watch_drained() */
  struct ut_tx_drain_watch pipe_drain;
  int64_t mock_ptp_offset_ns[MTL_PORT_MAX];
  uint16_t pipe_stale_at_up[MTL_SESSION_PORT_MAX];
  int pipe_done_while_held;
  int pipe_done_while_unsent;
  int pipe_done_while_up_unsent;
  int rtcp_resets[MTL_SESSION_PORT_MAX];
  /* ut_txv_recovery_own_pools() */
  bool recovery_owned_pools;
  char recovery_first_pool[RTE_MEMPOOL_NAMESIZE];
  struct rte_mbuf* recovery_held[UT_TXV_RECOVERY_HOLD_MAX];
  int recovery_held_cnt;
  int recovery_null_pools;                 /* pools a create of the recovery saw NULL */
  int recovery_live_pool_frees;            /* pools freed while published in session */
  int recovery_create_fail;                /* the create of this number fails, 0: none */
  void* pipe_ext_buf[UT_TXV_PIPE_EXT_MAX]; /* the app's buffer of each ext frame */
  struct ut_txv_pipe_case pipe_case;
  uint64_t pipe_flag_delay_ns;
  bool pipe_sh_info_held;
  /* the rings a TX queue recovery took from their leg, with what they still hold */
  struct ut_txr* pipe_dead[UT_TXV_PIPE_DEAD_MAX];
  int pipe_dead_cnt;
  int pipe_recoveries;
  struct rte_mempool* pipe_pad_pool;
  bool pipe_epoch_seen;
  uint64_t pipe_last_epoch;
  int pipe_epoch_repeats;
  int pipe_late_starts;
  unsigned int first_pool_n; /* of the first pool tv_mempool_init() made */
  char first_pool_name[RTE_MEMPOOL_NAMESIZE];
  bool pipe_rtp_seen[MTL_SESSION_PORT_MAX];
  uint32_t pipe_last_rtp[MTL_SESSION_PORT_MAX];
  int pipe_rtp_repeats[MTL_SESSION_PORT_MAX];
  bool pipe_app_out[UT_TXV_PIPE_FRAMES_MAX]; /* the app handed the frame over */
  int pipe_done_while_built;
  int pipe_done_twice;
  /* the pkts of the frame each leg's ring took since the app handed it over */
  int pipe_taken[UT_TXV_PIPE_FRAMES_MAX][MTL_SESSION_PORT_MAX];
  struct ut_txv_pipe_told pipe_told;
  uint64_t pipe_app_start_ago_ns;
  bool recovery_ext_check;
  int recovery_done_refcnt;
  void* recovery_done_addr;
  void* recovery_done_saved_addr;
  bool recovery_done_link_held;
  int recovery_pacing_calls;
  int notify_rtp_done_calls;
  int pipe_queue_fatal[MTL_SESSION_PORT_MAX];
  uint32_t orc_rtp_pkts;
  unsigned int
      orc_copy_mbufs; /* the copy chain pool of ut_txv_oracle_run(), 0: default */
  bool orc_copy_refill;
  int orc_copy_refills;
};

/* ── mocked time sources ──────────────────────────────────────────────── */

static uint64_t ut_txv_ptp_time_fn(struct mtl_main_impl* impl, enum mtl_port port) {
  struct ut_txv_ctx* ctx = (struct ut_txv_ctx*)impl; /* impl is ctx's first member */
  return ctx->mock_ptp_ns + ctx->mock_ptp_offset_ns[port];
}

static uint64_t ut_txv_tsc_time_fn(struct mtl_main_impl* impl) {
  /* the instance of another harness, as of the TxFree tests, is no ut_txv_ctx */
  if (impl->user_para.priv != impl) return mt_get_monotonic_time();
  struct ut_txv_ctx* ctx = (struct ut_txv_ctx*)impl;
  return ctx->mock_tsc_ns;
}

static int ut_txv_notify_frame_late(void* priv, uint64_t epoch_skipped) {
  struct ut_txv_ctx* ctx = priv;
  ctx->notify_late_calls++;
  ctx->notify_late_last_delta = epoch_skipped;
  return 0;
}

static int ut_txv_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                 struct st20_tx_frame_meta* meta) {
  struct ut_txv_ctx* ctx = priv;
  ctx->get_next_frame_calls++;
  ctx->mock_tsc_ns += ctx->app_next_frame_ns;
  if (ctx->app_busy) return -EBUSY;
  if (ctx->pipe_on) {
    uint16_t cnt = ctx->session.st20_frames_cnt;
    /* in link mode the app waits for the done of a frame, as an app does */
    for (uint16_t i = 0; ctx->pipe_link_mode && i < cnt; i++) {
      if (!rte_atomic32_read(&ctx->session.st20_frames[ctx->pipe_next_frame].refcnt))
        break;
      if (ctx->pipe_case.in_order) return -EBUSY;
      ctx->pipe_next_frame = (ctx->pipe_next_frame + 1) % cnt;
      if (i == cnt - 1) return -EBUSY;
    }
    *next_frame_idx = ctx->pipe_next_frame;
    void* ext = ctx->pipe_next_frame < UT_TXV_PIPE_EXT_MAX
                    ? ctx->pipe_ext_buf[ctx->pipe_next_frame]
                    : NULL;
    if (ext) {
      ctx->session.st20_frames[ctx->pipe_next_frame].addr = ext;
      ctx->session.st20_frames[ctx->pipe_next_frame].iova = rte_malloc_virt2iova(ext);
    }
    ctx->pipe_next_frame = (ctx->pipe_next_frame + 1) % cnt;
    ctx->pipe_frames_asked++;
    if (*next_frame_idx < UT_TXV_PIPE_FRAMES_MAX) {
      ctx->pipe_app_out[*next_frame_idx] = true;
      memset(ctx->pipe_taken[*next_frame_idx], 0, sizeof(ctx->pipe_taken[0]));
    }
    if (ctx->pipe_app_start_ago_ns) {
      meta->tfmt = ST10_TIMESTAMP_FMT_TAI;
      meta->timestamp = ctx->mock_ptp_ns - ctx->pipe_app_start_ago_ns;
      return 0;
    }
  } else {
    *next_frame_idx = ctx->app_frame_idx;
  }
  meta->tfmt = ctx->app_tfmt;
  meta->timestamp = ctx->app_timestamp;
  if (ctx->app_user_meta_size) {
    static uint8_t user_meta[64];
    meta->user_meta = user_meta;
    meta->user_meta_size = ctx->app_user_meta_size;
  }
  return 0;
}

/* compares the status of a done with what the rings took and sent of the frame */
static void ut_txv_pipe_judge(struct ut_txv_ctx* ctx, uint16_t frame_idx,
                              const void* base, enum st_frame_status status) {
  const struct st_tx_video_session_impl* s = &ctx->session;
  bool sent = false;

  for (int p = 0; p < s->ops.num_port; p++) {
    if (ctx->pipe_taken[frame_idx][p] == s->st20_total_pkts &&
        !ut_txr_unsent_range(ctx->pipe_ring[p], base, s->st20_fb_size, ctx->mock_tsc_ns))
      sent = true;
  }
  if (status == ST_FRAME_STATUS_COMPLETE) {
    ctx->pipe_told.complete++;
    if (!sent) ctx->pipe_told.complete_unsent++;
  } else if (status == ST_FRAME_STATUS_DROPPED) {
    ctx->pipe_told.dropped++;
    if (sent) ctx->pipe_told.dropped_sent++;
  }
}

static int ut_txv_notify_frame_done(void* priv, uint16_t frame_idx,
                                    struct st20_tx_frame_meta* meta) {
  struct ut_txv_ctx* ctx = priv;
  ctx->notify_frame_done_calls++;
  ctx->notify_frame_done_idx = frame_idx;
  ctx->notify_frame_done_status = meta->status;
  ctx->notify_frame_done_meta = *meta;
  if (ctx->recovery_ext_check) {
    const struct st_frame_trans* frame = &ctx->session.st20_frames[frame_idx];
    ctx->recovery_done_refcnt = rte_atomic32_read(&frame->refcnt);
    ctx->recovery_done_addr = frame->addr;
    ctx->recovery_done_saved_addr = frame->done_addr;
    ctx->recovery_done_link_held = frame->link_held;
    if (ctx->rearm_buf) {
      struct st20_ext_frame ext = {
          .buf_addr = ctx->rearm_buf,
          .buf_iova = (mtl_iova_t)(uintptr_t)ctx->rearm_buf,
          .buf_len = ctx->session.st20_fb_size,
      };
      ctx->rearm_ret = st20_tx_set_ext_frame(&ctx->handle, frame_idx, &ext);
    }
  }
  if (ctx->pipe_on) {
    const struct st_tx_video_session_impl* s = &ctx->session;
    const struct st_frame_trans* frame = &s->st20_frames[frame_idx];
    if (frame_idx == s->st20_frame_idx && s->st20_frame_stat == ST21_TX_STAT_SENDING_PKTS)
      ctx->pipe_done_while_built++;
    if (frame_idx < UT_TXV_PIPE_FRAMES_MAX) {
      if (!ctx->pipe_app_out[frame_idx]) ctx->pipe_done_twice++;
      ctx->pipe_app_out[frame_idx] = false;
    }
    /* an ext frame clears its addr before the done */
    const void* base = frame->addr ? frame->addr : frame->done_addr;
    if (frame_idx < UT_TXV_PIPE_FRAMES_MAX && ctx->pipe_ring[MTL_SESSION_PORT_P])
      ut_txv_pipe_judge(ctx, frame_idx, base, meta->status);
    for (int p = 0; p < ctx->session.ops.num_port; p++) {
      if (!ctx->pipe_ring[p]) continue;
      if (ut_txr_holds_range(ctx->pipe_ring[p], base, ctx->session.st20_fb_size))
        ctx->pipe_done_while_held++;
      if (ut_txr_unsent_range(ctx->pipe_ring[p], base, ctx->session.st20_fb_size,
                              ctx->mock_tsc_ns)) {
        ctx->pipe_done_while_unsent++;
        if (!ctx->pipe_flag_down[p] && !(s->tx_link_stale & (1 << p)))
          ctx->pipe_done_while_up_unsent++;
      }
    }
  }
  return 0;
}

static int ut_txv_notify_event(void* priv, enum st_event event, void* args) {
  struct ut_txv_ctx* ctx = priv;
  (void)args;
  if (event == ST_EVENT_FATAL_ERROR) ctx->fatal_events++;
  if (event == ST_EVENT_RECOVERY_ERROR) ctx->recovery_events++;
  return 0;
}

/* tv_build_rtp_burst() calls this unconditionally once it has an app packet. */
static int ut_txv_notify_rtp_done(void* priv) {
  if (priv) ((struct ut_txv_ctx*)priv)->notify_rtp_done_calls++;
  return 0;
}

/* ST22 (compressed video) counterpart of ut_txv_get_next_frame() above: same
 * app-supplied tfmt/timestamp, but through st22_tx_video_info's own callback
 * signature so ut_txv_run_st22_next_frame_step() can drive tv_build_st22_burst(). */
static int ut_txv_st22_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                      struct st22_tx_frame_meta* meta) {
  struct ut_txv_ctx* ctx = priv;
  ctx->get_next_frame_calls++;
  ctx->mock_tsc_ns += ctx->app_next_frame_ns;
  if (ctx->app_busy) return -EBUSY;
  *next_frame_idx = ctx->app_frame_idx;
  meta->tfmt = ctx->app_tfmt;
  meta->timestamp = ctx->app_timestamp;
  if (ctx->app_codestream_size) meta->codestream_size = ctx->app_codestream_size;
  return 0;
}

static int ut_txv_st22_notify_frame_done(void* priv, uint16_t frame_idx,
                                         struct st22_tx_frame_meta* meta) {
  struct ut_txv_ctx* ctx = priv;
  ctx->notify_frame_done_calls++;
  ctx->notify_frame_done_idx = frame_idx;
  ctx->notify_frame_done_status = meta->status;
  return 0;
}

static struct ut_txv_ctx* ut_txv_recovery_ctx;
static struct ut_txv_ctx* ut_txv_active_burst_ctx;
static struct mt_txq_entry* ut_txv_pipe_new_queue(struct ut_txv_ctx* ctx,
                                                  enum mtl_port port);

/* Records the queue request. Outside a recovery it fails it, so tv_init_hw() stops right
 * after; in one it hands out the leg's next queue at the rate asked. */
static struct mt_txq_entry* ut_txv_txq_get(struct mtl_main_impl* impl, enum mtl_port port,
                                           struct mt_txq_flow* flow) {
  struct ut_txv_ctx* ctx = (struct ut_txv_ctx*)impl;
  ctx->txq_get_calls++;
  ctx->txq_get_port = port;
  ctx->txq_get_bytes_per_sec = flow->bytes_per_sec;
  if (ut_fault_on()) {
    static struct mt_txq_entry fault_txq[MTL_PORT_MAX];
    if (ut_fault_hit()) return NULL;
    ut_res_take(UT_RES_TXQ, &fault_txq[port]);
    return &fault_txq[port];
  }
  if (ctx->pipe_on) return ut_txv_pipe_new_queue(ctx, port);
  if (ctx != ut_txv_recovery_ctx || ctx->recovery_no_txq) return NULL;
  /* the leg's other entry */
  int q = ctx->session.queue[port] == &ctx->recovery_queue[port][0] ? 1 : 0;
  ctx->recovery_txq[port][q].bps =
      flow->bytes_per_sec ? flow->bytes_per_sec : ctx->recovery_left_bps[port];
  return &ctx->recovery_queue[port][q];
}

/* the leg a queue entry belongs to, -1 outside a recovery */
static int ut_txv_recovery_leg(struct mt_txq_entry* entry) {
  struct ut_txv_ctx* ctx = ut_txv_recovery_ctx;
  if (!ctx) return -1;
  for (int p = 0; p < MTL_SESSION_PORT_MAX; p++)
    for (int q = 0; q < 2; q++)
      if (entry == &ctx->recovery_queue[p][q]) return p;
  return -1;
}

static void ut_txv_note_flush(struct ut_txv_ctx* ctx, int leg) {
  if (ctx->flush_seen[leg]) return;
  ctx->flush_seen[leg] = true;
  ctx->done_at_flush[leg] = ctx->notify_frame_done_calls;
}

static int ut_txv_pipe_leg(struct mt_txq_entry* entry);
static int ut_txv_txq_recovery_flush(struct mt_txq_entry* entry, struct rte_mbuf* pad) {
  int pipe_leg = ut_txv_pipe_leg(entry);
  int leg = ut_txv_recovery_leg(entry);
  (void)pad;
  if (pipe_leg >= 0) return ut_txr_flush(ut_txv_active_burst_ctx->pipe_ring[pipe_leg]);
  if (leg < 0) return 0;
  ut_txv_note_flush(ut_txv_recovery_ctx, leg);
  ut_txv_recovery_ctx->recovery_flushes[leg]++;
  return ut_txv_recovery_ctx->recovery_flush_ret[leg];
}

/* ut_txv_pipe_stop_last_pkt_unsent(): its queues hold the pkts the legs kept */
static struct ut_txv_ctx* ut_txv_stop_ctx;

/* the flush that falls back to the per-pad loop */
static int ut_txv_txq_flush(struct mt_txq_entry* entry, struct rte_mbuf* pad) {
  int leg = ut_txv_recovery_leg(entry);
  struct ut_txv_ctx* stop = ut_txv_stop_ctx;
  (void)pad;
  if (leg >= 0) ut_txv_recovery_ctx->recovery_fallback_flushes[leg]++;
  for (int i = 0; stop && i < MTL_SESSION_PORT_MAX; i++) {
    if (entry != &stop->pipe_queue[i]) continue;
    ut_txv_note_flush(stop, i);
    if (stop->pipe_flush_ret[i] < 0) return stop->pipe_flush_ret[i];
    ut_txv_pipe_free_built(stop, i, stop->pipe_built_cnt[i] - stop->pipe_built_freed[i]);
  }
  return 0;
}

/* the pipe leg of a queue, -1 when no pipe runs */
static int ut_txv_pipe_leg(struct mt_txq_entry* entry) {
  struct ut_txv_ctx* ctx = ut_txv_active_burst_ctx;
  if (!ctx || !ctx->pipe_on) return -1;
  return entry == &ctx->pipe_queue[MTL_SESSION_PORT_R] ? MTL_SESSION_PORT_R
                                                       : MTL_SESSION_PORT_P;
}

static int ut_txv_txq_done_cleanup(struct mt_txq_entry* entry) {
  int pipe_leg = ut_txv_pipe_leg(entry);
  if (pipe_leg >= 0) {
    struct ut_txv_ctx* ctx = ut_txv_active_burst_ctx;
    ctx->pipe_done_cleanups[pipe_leg]++;
    if (ctx->pipe_case.cleanup_enotsup) return -ENOTSUP;
    return ut_txr_done_cleanup(ctx->pipe_ring[pipe_leg], 0, ctx->mock_tsc_ns);
  }
  int leg = ut_txv_recovery_leg(entry);
  if (leg >= 0) ut_txv_recovery_ctx->recovery_done_cleanups[leg]++;
  return 0;
}

static int ut_txv_txq_fatal_error(struct mt_txq_entry* entry) {
  int pipe_leg = ut_txv_pipe_leg(entry);
  if (pipe_leg >= 0) ut_txv_active_burst_ctx->pipe_queue_fatal[pipe_leg]++;
  return 0;
}

static int ut_txv_txq_put(struct mt_txq_entry* entry) {
  ut_res_give(UT_RES_TXQ, entry);
  return 0;
}

static struct ut_txv_ctx* ut_txv_train_ctx;

/* frees the pkts of the frames marked sent, the last of each through its free callback */
static struct ut_txv_ctx* ut_txv_reclaim_ctx;
void tv_frame_free_cb(void* addr, void* opaque);
static int ut_txv_txq_reclaim(struct mt_txq_entry* entry) {
  int pipe_leg = ut_txv_pipe_leg(entry);
  if (pipe_leg >= 0) {
    struct ut_txv_ctx* pipe = ut_txv_active_burst_ctx;
    ut_txr_xmit(pipe->pipe_ring[pipe_leg], NULL, 0, pipe->mock_tsc_ns);
    return 0;
  }
  struct ut_txv_ctx* ctx = ut_txv_reclaim_ctx;
  if (!ctx) return 0;
  ctx->reclaim_calls++;
  for (int p = 0; p < MTL_SESSION_PORT_MAX; p++)
    if (entry == &ctx->zc_queues[p]) ctx->leg_reclaims[p]++;
  for (int i = 0; i < UT_TXV_ZC_FRAMES; i++) {
    struct st_frame_trans* frame = &ctx->zc_frames[i];
    if ((ctx->nic_sent_frames & (1u << i)) && rte_atomic32_read(&frame->refcnt) == 1)
      tv_frame_free_cb(frame->addr, frame);
  }
  return 0;
}

static void ut_txv_advance(struct ut_txv_ctx* ctx, uint64_t ns) {
  ctx->mock_tsc_ns += ns;
  ctx->mock_ptp_ns += ns;
}

static uint16_t ut_txv_txq_burst_busy(struct mt_txq_entry* entry,
                                      struct rte_mbuf** tx_pkts, uint16_t nb_pkts,
                                      int timeout_ms) {
  struct ut_txv_ctx* ctx = ut_txv_train_ctx;
  uint16_t nb_desc = mt_if_nb_tx_desc(&ctx->impl, MTL_PORT_P);
  (void)entry;
  (void)timeout_ms;

  ut_txv_advance(ctx, (uint64_t)ceill(ctx->train_burst_trs * ctx->session.pacing.trs));
  for (uint16_t i = 0; i < nb_pkts; i++) {
    /* the busy burst spins until the shaper frees a descriptor */
    long double full = ctx->train_drain_end_ns - (nb_desc - 1) * ctx->train_pad_ns;
    if (full > ctx->mock_tsc_ns)
      ut_txv_advance(ctx, (uint64_t)ceill(full - ctx->mock_tsc_ns));
    long double start = RTE_MAX(ctx->train_drain_end_ns, (long double)ctx->mock_tsc_ns);
    ctx->train_drain_end_ns =
        start + ctx->train_pad_ns * tx_pkts[i]->pkt_len / ctx->train_normal_len;
    if (rte_mbuf_refcnt_read(tx_pkts[i]) > 1) rte_mbuf_refcnt_update(tx_pkts[i], -1);
  }
  return nb_pkts;
}

/* reprograms the training queue: a pad drains that much faster; 0 unshapes it */
static int ut_txv_txq_set_tx_bps(struct mt_txq_entry* entry, uint64_t bytes_per_sec) {
  struct ut_txv_ctx* ctx = ut_txv_train_ctx;
  if (!entry->txq) return -ENOTSUP;
  if (!bytes_per_sec) {
    entry->txq->bps = 0;
    return 0;
  }
  if (!ctx) return -ENOTSUP;
  if (!ctx->train_rate_deferred)
    ctx->train_pad_ns = ctx->train_pad_ns * entry->txq->bps / bytes_per_sec;
  entry->txq->bps = bytes_per_sec;
  return 0;
}

static void ut_txv_sleep_us(unsigned int us) {
  ut_txv_advance(ut_txv_train_ctx, (uint64_t)us * NS_PER_US);
  ut_txv_train_ctx->slept_ns += (uint64_t)us * NS_PER_US;
}

static int ut_txv_ptp_wait_ret;
static int ut_txv_ptp_wait_stable(struct mtl_main_impl* impl, enum mtl_port port,
                                  int timeout_ms) {
  (void)impl;
  (void)port;
  (void)timeout_ms;
  return ut_txv_ptp_wait_ret;
}

static int ut_txv_wait_tsc_stable(struct mtl_main_impl* impl) {
  (void)impl;
  return 0;
}

/* the retransmit ring tv_init_rtcp() last asked mt_rtcp_tx_create() for */
static uint16_t ut_txv_rtcp_ring;

static struct mt_rtcp_tx* ut_txv_rtcp_tx_create(struct mtl_main_impl* impl,
                                                struct mt_rtcp_tx_ops* ops) {
  (void)impl;
  if (ut_fault_hit()) return NULL;
  ut_txv_rtcp_ring = ops->buffer_size;
  ut_res_take(UT_RES_RTCP, &ut_txv_rtcp_ring);
  return (struct mt_rtcp_tx*)&ut_txv_rtcp_ring;
}

static void ut_txv_rtcp_tx_free(struct mt_rtcp_tx* tx) {
  ut_res_give(UT_RES_RTCP, tx);
}

/* ut_txv_set_rtcp_legs(): a leg's fake rtcp_tx is its counter of resets */
static int* ut_txv_rtcp_reset_counts;
static void ut_txv_rtcp_tx_buffer_reset(struct mt_rtcp_tx* tx) {
  for (int i = 0; ut_txv_rtcp_reset_counts && i < MTL_SESSION_PORT_MAX; i++)
    if (tx == (struct mt_rtcp_tx*)&ut_txv_rtcp_reset_counts[i])
      ut_txv_rtcp_reset_counts[i]++;
}

static struct mt_rxq_entry* ut_txv_rxq_get(struct mtl_main_impl* impl, enum mtl_port port,
                                           struct mt_rxq_flow* flow) {
  (void)impl;
  (void)port;
  (void)flow;
  if (ut_fault_hit()) return NULL;
  ut_res_take(UT_RES_RXQ, &ut_txv_rtcp_ring);
  return (struct mt_rxq_entry*)&ut_txv_rtcp_ring;
}

static int ut_txv_rxq_put(struct mt_rxq_entry* entry) {
  ut_res_give(UT_RES_RXQ, entry);
  return 0;
}

/* the session of ut_txv_run_rtcp_visit(), whose rtcp queue mt_rxq_burst() reads */
static struct ut_txv_ctx* ut_txv_rtcp_visit_ctx;
static uint16_t ut_txv_rxq_burst(struct mt_rxq_entry* entry, struct rte_mbuf** rx_pkts,
                                 const uint16_t nb_pkts) {
  struct ut_txv_ctx* ctx = ut_txv_rtcp_visit_ctx;
  (void)entry;
  if (!ctx) return 0;
  ctx->rtcp_polls++;
  ctx->rtcp_next_calls_at_poll = ctx->get_next_frame_calls;
  uint16_t n = RTE_MIN(nb_pkts, ctx->rtcp_rx_cnt);
  for (uint16_t i = 0; i < n; i++) rx_pkts[i] = ctx->rtcp_rx_pkts[i];
  ctx->rtcp_rx_cnt = 0;
  return n;
}

/* a recovery creates its pools while the app may still take mbufs of the old ones */
static struct rte_mempool* ut_txv_mempool_create_by_socket(
    struct mtl_main_impl* impl, const char* name, unsigned int n, unsigned int cache_size,
    uint16_t priv_size, uint16_t element_size, int socket_id) {
  struct ut_txv_ctx* ctx = ut_txv_recovery_ctx;
  struct ut_txv_ctx* self = (struct ut_txv_ctx*)impl;
  if (!self->first_pool_n) {
    self->first_pool_n = n;
    (void)snprintf(self->first_pool_name, sizeof(self->first_pool_name), "%s", name);
  }
  if (ctx && ctx->recovery_owned_pools) {
    const struct st_tx_video_session_impl* s = &ctx->session;
    for (int i = 0; i < s->ops.num_port; i++)
      if (!s->mbuf_mempool_hdr[i]) ctx->recovery_null_pools++;
    if (ctx->recovery_create_fail && !--ctx->recovery_create_fail) return NULL;
    /* a test holds one mbuf of each pool and can have 18 pools */
    n = 3;
    cache_size = 0;
  }
  if (ut_fault_hit()) return NULL;
  struct rte_mempool* mp = mt_mempool_create_by_socket(
      impl, name, n, cache_size, priv_size, element_size, socket_id);
  ut_res_take(UT_RES_POOL, mp);
  return mp;
}

/* ut_txv_attach_fault(): each fallible call of tv_attach() may fail and each resource
 * it takes and gives back is counted; they pass through while not armed */
static struct rte_mempool* ut_txv_pad_pool;

static void* ut_txv_zmalloc(size_t sz, int socket) {
  if (ut_fault_hit()) return NULL;
  void* p = mt_rte_zmalloc_socket(sz, socket);
  ut_res_take(UT_RES_MEM, p);
  return p;
}

static int ut_txv_frame_uinit(struct st_frame_trans* frame, void* device) {
  if (frame->flags & ST_FT_FLAG_RTE_MALLOC) ut_res_give(UT_RES_MEM, frame->addr);
  ut_res_give(UT_RES_MEM, frame->user_meta);
  return st_frame_trans_uinit(frame, device);
}

static struct rte_ring* ut_txv_ring_create(const char* name, unsigned int count,
                                           int socket_id, unsigned int flags) {
  if (ut_fault_hit()) return NULL;
  struct rte_ring* r = rte_ring_create(name, count, socket_id, flags);
  ut_res_take(UT_RES_RING, r);
  return r;
}

static void ut_txv_ring_free(struct rte_ring* r) {
  ut_res_give(UT_RES_RING, r);
  rte_ring_free(r);
}

static struct rte_mbuf* ut_txv_build_pad(struct mtl_main_impl* impl,
                                         struct rte_mempool* mempool, enum mtl_port port,
                                         uint16_t ether_type, uint16_t len) {
  if (ut_fault_hit()) return NULL;
  struct rte_mbuf* pad = mt_build_pad(impl, mempool, port, ether_type, len);
  ut_res_take(UT_RES_PAD, pad);
  return pad;
}

static void ut_txv_mbuf_free(struct rte_mbuf* m) {
  if (m && m->pool == ut_txv_pad_pool) ut_res_give(UT_RES_PAD, m);
  rte_pktmbuf_free(m);
}

/* ut_txv_run_rtp_r_alloc_fail(): a bulk free of an entry no pool of the run owns is
 * counted and skipped, not a crash */
static struct rte_mempool* ut_txv_run_pools[3];
static unsigned int ut_txv_unset_frees;
struct ut_txv_obj_find {
  const void* obj;
  bool found;
};
static void ut_txv_obj_match(struct rte_mempool* mp, void* arg, void* obj,
                             unsigned int i) {
  struct ut_txv_obj_find* f = arg;
  (void)mp;
  (void)i;
  if (obj == f->obj) f->found = true;
}
static bool ut_txv_run_pools_own(const struct rte_mbuf* m) {
  struct ut_txv_obj_find f = {m, false};
  for (size_t p = 0; p < RTE_DIM(ut_txv_run_pools) && !f.found; p++)
    if (ut_txv_run_pools[p])
      rte_mempool_obj_iter(ut_txv_run_pools[p], ut_txv_obj_match, &f);
  return f.found;
}
static void ut_txv_build_free_bulk(struct rte_mbuf** mbufs, unsigned int count) {
  if (!ut_txv_run_pools[0]) {
    rte_pktmbuf_free_bulk(mbufs, count);
    return;
  }
  for (unsigned int i = 0; i < count; i++) {
    if (!mbufs[i]) continue;
    if (ut_txv_run_pools_own(mbufs[i]))
      rte_pktmbuf_free(mbufs[i]);
    else
      ut_txv_unset_frees++;
  }
}

/* the builder's refs on an mbuf that is not there: counted, not a crash */
static unsigned int ut_txv_null_refs;
static uint16_t ut_txv_refcnt_update(struct rte_mbuf* m, int16_t value) {
  if (m) return rte_mbuf_refcnt_update(m, value);
  ut_txv_null_refs++;
  return 0;
}

#define mt_rte_zmalloc_socket ut_txv_zmalloc
#define st_frame_trans_uinit ut_txv_frame_uinit
#define rte_pktmbuf_free_bulk ut_txv_build_free_bulk
#define rte_mbuf_refcnt_update ut_txv_refcnt_update
#define rte_ring_create ut_txv_ring_create
#define rte_ring_free ut_txv_ring_free
#define mt_build_pad ut_txv_build_pad
#define rte_pktmbuf_free ut_txv_mbuf_free

/* ut_txv_pipe_free_frames(): the frames array the session frees, if it does */
static void* ut_txv_frames_watch;
static int ut_txv_frames_watch_cnt;
static bool ut_txv_frames_watch_freed;
static void ut_txv_rte_free(void* p) {
  ut_res_give(UT_RES_MEM, p);
  if (p && p == ut_txv_frames_watch) ut_txv_frames_watch_freed = true;
  mt_rte_free(p);
}

/* ut_txv_run_sessions_stat(): the pool frees while the session lock is held */
static struct ut_txv_ctx* ut_txv_stat_ctx;
static int ut_txv_stat_locked_frees;
static int ut_txv_pool_free(struct rte_mempool* mp) {
  ut_res_give(UT_RES_POOL, mp);
  if (ut_txv_stat_ctx && rte_spinlock_is_locked(&ut_txv_stat_ctx->mgr.mutex[0]))
    ut_txv_stat_locked_frees++;
  if (ut_txv_recovery_ctx && ut_txv_recovery_ctx->recovery_owned_pools && mp) {
    const struct st_tx_video_session_impl* s = &ut_txv_recovery_ctx->session;
    for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
      if (s->mbuf_mempool_hdr[i] == mp) ut_txv_recovery_ctx->recovery_live_pool_frees++;
    if (s->mbuf_mempool_chain == mp || s->mbuf_mempool_copy_chain == mp)
      ut_txv_recovery_ctx->recovery_live_pool_frees++;
  }
  return mt_mempool_free(mp);
}

/* Seams: these calls in the st_tx_video_*.c files hit the mocks. */
#define mt_mempool_free ut_txv_pool_free
#define mt_rtcp_tx_create ut_txv_rtcp_tx_create
#define mt_rte_free ut_txv_rte_free
#define mt_mempool_create_by_socket ut_txv_mempool_create_by_socket
#define mt_rtcp_tx_free ut_txv_rtcp_tx_free
#define mt_rtcp_tx_buffer_reset ut_txv_rtcp_tx_buffer_reset
#define mt_rxq_get ut_txv_rxq_get
#define mt_rxq_put ut_txv_rxq_put
#define mt_rxq_burst ut_txv_rxq_burst
#define mt_get_tsc ut_txv_tsc_time_fn
#define mt_txq_get ut_txv_txq_get
#define mt_txq_burst_busy ut_txv_txq_burst_busy
#define mt_txq_reclaim ut_txv_txq_reclaim
#define mt_sleep_us ut_txv_sleep_us
#define mt_ptp_wait_stable ut_txv_ptp_wait_stable
#define mt_wait_tsc_stable ut_txv_wait_tsc_stable
#define mt_txq_flush ut_txv_txq_flush
#define mt_txq_recovery_flush ut_txv_txq_recovery_flush
#define mt_txq_done_cleanup ut_txv_txq_done_cleanup
#define mt_txq_fatal_error ut_txv_txq_fatal_error
#define mt_txq_put ut_txv_txq_put
#define mt_txq_set_tx_bps ut_txv_txq_set_tx_bps
#include "st2110/st_tx_video_api.c"
#include "st2110/st_tx_video_build.c"
#undef rte_mbuf_refcnt_update
#include "st2110/st_tx_video_pacing.c"
#include "st2110/st_tx_video_session.c"
#include "st2110/st_tx_video_stats.c"
#undef rte_pktmbuf_free_bulk
#undef mt_txq_set_tx_bps
#undef mt_mempool_free
#undef mt_txq_put
#undef mt_txq_fatal_error
#undef mt_txq_done_cleanup
#undef mt_txq_recovery_flush
#undef mt_txq_flush
#undef mt_wait_tsc_stable
#undef mt_ptp_wait_stable
#undef mt_sleep_us
#undef mt_txq_burst_busy
#undef mt_txq_reclaim
#undef mt_txq_get
#undef mt_rxq_burst
#undef mt_rxq_put
#undef mt_rxq_get
#undef mt_rtcp_tx_buffer_reset
#undef mt_mempool_create_by_socket
#undef mt_rte_free
#undef mt_rtcp_tx_free
#undef mt_rtcp_tx_create
#undef rte_pktmbuf_free
#undef mt_build_pad
#undef rte_ring_free
#undef rte_ring_create
#undef st_frame_trans_uinit
#undef mt_rte_zmalloc_socket
#define mt_txq_burst ut_txv_txq_burst
static uint16_t ut_txv_txq_burst(struct mt_txq_entry* entry, struct rte_mbuf** tx_pkts,
                                 uint16_t nb_pkts) {
  struct ut_txv_ctx* ctx = ut_txv_active_burst_ctx;
  if (!ctx) return 0;
  ctx->burst_calls++;
  if (ctx->pipe_on) {
    int leg = entry == &ctx->pipe_queue[MTL_SESSION_PORT_R] ? MTL_SESSION_PORT_R
                                                            : MTL_SESSION_PORT_P;
    if (ctx->pipe_refuse[leg]) { /* a socket holds nothing of what it took */
      ut_txr_done_cleanup(ctx->pipe_ring[leg], 0, ctx->mock_tsc_ns);
      entry->refused = ctx->pipe_refuse_err[leg];
      return 0;
    }
    uint64_t done[ST_SESSION_MAX_BULK];
    uint64_t grid_tsc = ctx->mock_tsc_ns - ctx->mock_ptp_ns;
    uint16_t tx = ut_txr_xmit_done(ctx->pipe_ring[leg], tx_pkts,
                                   RTE_MIN(nb_pkts, (uint16_t)RTE_DIM(done)),
                                   ctx->mock_tsc_ns, done);
    if (tx < nb_pkts && !ctx->pipe_first_burst_fail)
      ctx->pipe_first_burst_fail = ctx->pipe_step;
    for (uint16_t i = 0; i < tx; i++) {
      ctx->pipe_last_ptp[leg] = st_tx_mbuf_get_ptp(tx_pkts[i]);
      const struct st_frame_trans* frame = st_tx_mbuf_get_priv(tx_pkts[i]);
      if (frame && frame->idx < UT_TXV_PIPE_FRAMES_MAX)
        ctx->pipe_taken[frame->idx][leg]++;
      if (st_tx_mbuf_get_idx(tx_pkts[i]) == 0) {
        struct st_rfc4175_video_hdr* hdr =
            rte_pktmbuf_mtod(tx_pkts[i], struct st_rfc4175_video_hdr*);
        uint32_t rtp = ntohl(hdr->rtp.base.tmstamp);
        if (ctx->pipe_rtp_seen[leg] && (int32_t)(rtp - ctx->pipe_last_rtp[leg]) <= 0)
          ctx->pipe_rtp_repeats[leg]++;
        ctx->pipe_rtp_seen[leg] = true;
        ctx->pipe_last_rtp[leg] = rtp;
      }
      if (done[i] == UT_TXR_HUNG) continue;
      int64_t late = (int64_t)(done[i] - (st_tx_mbuf_get_ptp(tx_pkts[i]) + grid_tsc));
      ctx->pipe_max_late_ns[leg] = RTE_MAX(ctx->pipe_max_late_ns[leg], late);
    }
    ctx->pipe_accepted[leg] += tx;
    return tx;
  }
  for (uint16_t i = 0; i < nb_pkts; i++) {
    if (ctx->burst_packets_count < RTE_DIM(ctx->burst_packets))
      ctx->burst_packets[ctx->burst_packets_count++] = tx_pkts[i];
  }
  return nb_pkts;
}
/* the mbufs the transmitter freed since ut_txv_run_be_dummy() began, and its reads of
 * their index after that */
static struct rte_mbuf* ut_txv_freed[ST_SESSION_MAX_BULK];
static unsigned int ut_txv_freed_n, ut_txv_freed_reads;
static void ut_txv_pktmbuf_free_bulk(struct rte_mbuf** mbufs, unsigned int count) {
  for (unsigned int i = 0; i < count && ut_txv_freed_n < RTE_DIM(ut_txv_freed); i++)
    ut_txv_freed[ut_txv_freed_n++] = mbufs[i];
  rte_pktmbuf_free_bulk(mbufs, count);
}
static uint32_t ut_txv_mbuf_get_idx(struct rte_mbuf* mbuf) {
  for (unsigned int i = 0; i < ut_txv_freed_n; i++)
    if (ut_txv_freed[i] == mbuf) ut_txv_freed_reads++;
  return st_tx_mbuf_get_idx(mbuf);
}
#define rte_pktmbuf_free_bulk ut_txv_pktmbuf_free_bulk
#define st_tx_mbuf_get_idx ut_txv_mbuf_get_idx
#include "st2110/st_video_transmitter.c"
#undef st_tx_mbuf_get_idx
#undef rte_pktmbuf_free_bulk
#undef mt_txq_burst
#undef mt_get_tsc
static int ut_admin_cancel_einprogress;
static int ut_admin_cancel_calls;
static int ut_admin_alarm_cancel(rte_eal_alarm_callback cb_fn, void* cb_arg) {
  ut_admin_cancel_calls++;
  if (ut_admin_cancel_einprogress > 0) {
    ut_admin_cancel_einprogress--;
    return -EINPROGRESS;
  }
  return rte_eal_alarm_cancel(cb_fn, cb_arg);
}
/* ut_admin_video_migrate_replaced(): the scheduler pick between the admin's scan and its
 * move, where a free and a create replace the session it picked in its slot */
static struct mtl_sch_impl* ut_admin_to_sch;
static enum ut_admin_replace ut_admin_replace_how;
static struct st_tx_video_session_impl* ut_admin_tx_swap;
static struct st_rx_video_session_impl* ut_admin_rx_swap;
static struct mtl_sch_impl* ut_admin_sch_get_by_socket(struct mtl_main_impl* impl,
                                                       int quota_mbs,
                                                       enum mt_sch_type type,
                                                       mt_sch_mask_t mask, int socket) {
  struct mtl_sch_impl* from = mt_sch_instance(impl, 0);
  struct st_tx_video_session_impl* tx_s = from->tx_video_mgr.sessions[0];
  struct st_rx_video_session_impl* rx_s = from->rx_video_mgr.sessions[0];

  if (!ut_admin_to_sch) return mt_sch_get_by_socket(impl, quota_mbs, type, mask, socket);
  switch (ut_admin_replace_how) {
    case UT_ADMIN_REPLACE_OTHER:
      if (ut_admin_tx_swap) from->tx_video_mgr.sessions[0] = ut_admin_tx_swap;
      if (ut_admin_rx_swap) from->rx_video_mgr.sessions[0] = ut_admin_rx_swap;
      break;
    case UT_ADMIN_REPLACE_NO_HANDLE:
      if (tx_s) tx_s->st20_handle = NULL;
      if (rx_s) rx_s->st20_handle = NULL;
      break;
    case UT_ADMIN_REPLACE_OTHER_QUOTA:
      if (tx_s) tx_s->st20_handle->quota_mbs++;
      if (rx_s) rx_s->st20_handle->quota_mbs++;
      break;
    case UT_ADMIN_REPLACE_NO_MIGRATE:
      if (rx_s) rx_s->ops.flags |= ST20_RX_FLAG_DISABLE_MIGRATE;
      break;
    case UT_ADMIN_REPLACE_NONE:
      break;
  }
  ut_admin_to_sch->data_quota_mbs_total += quota_mbs;
  rte_atomic32_inc(&ut_admin_to_sch->ref_cnt);
  return ut_admin_to_sch;
}
#define rte_eal_alarm_cancel ut_admin_alarm_cancel
#define mt_sch_get_by_socket ut_admin_sch_get_by_socket
#include "mt_admin.c"
#undef mt_sch_get_by_socket
#undef rte_eal_alarm_cancel

static void ut_txv_tx_path_uinit(struct ut_txv_ctx* ctx);

/* tvs_tasklet_handler() with each build_burst resolved, as tv_attach() does, from the
 * format fields the harness set */
static int ut_txv_tasklet_handler(struct st_tx_video_sessions_mgr* mgr) {
  for (int i = 0; i < mgr->max_idx; i++)
    if (mgr->sessions[i]) tv_select_build_burst(mgr->sessions[i]);
  return tvs_tasklet_handler(mgr);
}

/* sets a port's pacing way as tv_init_pacing() leaves it, its stamping rule with it */
static void ut_txv_set_way(struct st_tx_video_session_impl* s, int port,
                           enum st21_tx_pacing_way way) {
  s->pacing_way[port] = way;
  tv_init_stamp_all(s);
}

/* ── init (delegates to common) ───────────────────────────────────────── */

int ut_txv_init(void) {
  return ut_eal_init();
}

/* ── context create / destroy ─────────────────────────────────────────── */

ut_txv_ctx* ut_txv_create(void) {
  ut_txv_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ut_txv_ptp_wait_ret = 0;
  ctx->visit_slice_lines = -1;
  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.user_para.priv = &ctx->impl; /* see ut_txv_tsc_time_fn() */
  ctx->impl.tsc_hz = rte_get_tsc_hz();
  ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn = ut_txv_ptp_time_fn;
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0); /* the gets wait on it */
  sch->parent = &ctx->impl;
  sch->qs_seen = UINT64_MAX; /* no scheduler thread runs the harness tasklets */
  ctx->mgr.parent = &ctx->impl;
  ctx->mgr.max_idx = 1;
  rte_spinlock_init(&ctx->mgr.mutex[0]);
  mt_sch_dp_slot_init(&ctx->mgr.dp_slot);
  for (int i = 0; i < MT_MAX_SCH_NUM; i++)
    mt_sch_dp_slot_init(&mt_sch_instance(&ctx->impl, i)->tx_video_mgr.dp_slot);

  struct st_tx_video_session_impl* s = &ctx->session;
  s->impl = &ctx->impl;
  s->mgr = &ctx->mgr;
  tv_session_bind(s, 0);
  tv_init_stamp_all(s); /* the pacing ways of a new session, none RL */
  s->active = true;
  ut_txv_set_frame_time(ctx, NS_PER_MS); /* round number for simple math */
  s->pacing.max_onward_epochs = 3;
  s->fps_tm.sampling_clock_rate = ST10_VIDEO_SAMPLING_RATE_90K;
  s->ops.get_next_frame = ut_txv_get_next_frame;
  s->ops.notify_frame_done = ut_txv_notify_frame_done;
  s->ops.notify_frame_late = ut_txv_notify_frame_late;
  s->ops.priv = ctx;
  ctx->mgr.sessions[0] = s;

  return ctx;
}

void ut_txv_destroy(ut_txv_ctx* ctx) {
  if (!ctx) return;
  if (ut_txv_rtcp_reset_counts == ctx->rtcp_resets) ut_txv_rtcp_reset_counts = NULL;
  if (ctx->recovery_owned_pools) {
    ut_txv_recovery_release_mbufs(ctx);
    tv_mempool_free(&ctx->session);
  }

  if (ctx->ext_frame_ready) {
    ut_txv_tx_path_uinit(ctx);
    ctx->session.st20_frames = NULL;
  }
  ut_txv_release_hdr_mbuf(ctx);
  /* by name, so a pool the session only borrowed and cleared is still reclaimed */
  if (ctx->hdr_pool_name[0]) {
    struct rte_mempool* pool = rte_mempool_lookup(ctx->hdr_pool_name);
    if (pool) rte_mempool_free(pool);
    ctx->session.mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  }
  if (ctx->recovery_owns_pools) tv_mempool_free(&ctx->session);
  free(ctx);
}

/* ── pacing setup ─────────────────────────────────────────────────────── */

void ut_txv_set_frame_time(ut_txv_ctx* ctx, uint32_t frame_time_ns) {
  ctx->session.pacing.frame_time = frame_time_ns;
  ctx->session.fps_tm.mul = NS_PER_S;
  ctx->session.fps_tm.den = (int)frame_time_ns;
}

void ut_txv_set_max_onward_epochs(ut_txv_ctx* ctx, uint32_t max_onward_epochs) {
  ctx->session.pacing.max_onward_epochs = max_onward_epochs;
}

void ut_txv_set_cur_epochs(ut_txv_ctx* ctx, uint64_t cur_epochs) {
  ctx->session.pacing.cur_epochs = cur_epochs;
}

void ut_txv_set_epoch_resync(ut_txv_ctx* ctx, bool resync) {
  ctx->session.pacing.epoch_resync = resync;
}

void ut_txv_set_tr_offset(ut_txv_ctx* ctx, long double tr_offset_ns) {
  ctx->session.pacing.tr_offset = tr_offset_ns;
}

void ut_txv_set_vrx(ut_txv_ctx* ctx, uint32_t vrx) {
  ctx->session.pacing.vrx = vrx;
}

void ut_txv_set_start_vrx(ut_txv_ctx* ctx, uint16_t start_vrx) {
  ctx->session.ops.start_vrx = start_vrx;
}

void ut_txv_set_trs(ut_txv_ctx* ctx, long double trs_ns) {
  ctx->session.pacing.trs = trs_ns;
  st_tx_video_pacing_sync(&ctx->session.pacing);
}

void ut_txv_set_warm_pkts(ut_txv_ctx* ctx, uint32_t warm_pkts) {
  ctx->session.pacing.warm_pkts = warm_pkts;
  st_tx_video_pacing_sync(&ctx->session.pacing);
}

void ut_txv_set_interlaced(ut_txv_ctx* ctx, bool enable) {
  ctx->session.ops.interlaced = enable;
}

void ut_txv_set_st22_rtp_level(ut_txv_ctx* ctx, bool enable) {
  ctx->session.s_type = enable ? MT_ST22_HANDLE_TX_VIDEO : MT_HANDLE_TX_VIDEO;
}

void ut_txv_set_second_field(ut_txv_ctx* ctx, bool second_field) {
  ctx->session.second_field = second_field;
}

void ut_txv_set_sampling_clock_rate(ut_txv_ctx* ctx, uint32_t sampling_rate) {
  ctx->session.fps_tm.sampling_clock_rate = sampling_rate;
}

void ut_txv_set_ptp_time_cursor(ut_txv_ctx* ctx, uint64_t tai_ns) {
  ctx->session.pacing.ptp_time_cursor = tai_ns;
}

void ut_txv_set_exact_user_pacing(ut_txv_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST20_TX_FLAG_EXACT_USER_PACING;
  else
    ctx->session.ops.flags &= ~ST20_TX_FLAG_EXACT_USER_PACING;
}

void ut_txv_set_user_pacing(ut_txv_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST20_TX_FLAG_USER_PACING;
  else
    ctx->session.ops.flags &= ~ST20_TX_FLAG_USER_PACING;
}

void ut_txv_set_user_timestamp(ut_txv_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST20_TX_FLAG_USER_TIMESTAMP;
  else
    ctx->session.ops.flags &= ~ST20_TX_FLAG_USER_TIMESTAMP;
}

void ut_txv_set_rtp_timestamp_epoch(ut_txv_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH;
  else
    ctx->session.ops.flags &= ~ST20_TX_FLAG_RTP_TIMESTAMP_EPOCH;
}

void ut_txv_set_rtp_timestamp_delta_us(ut_txv_ctx* ctx, int32_t delta_us) {
  ctx->session.ops.rtp_timestamp_delta_us = delta_us;
  ctx->session.pacing.rtp_delta_ns = (uint64_t)delta_us * NS_PER_US;
}

void ut_txv_set_mock_ptp_time(ut_txv_ctx* ctx, uint64_t ptp_ns) {
  ctx->mock_ptp_ns = ptp_ns;
}

void ut_txv_set_mock_tsc_time(ut_txv_ctx* ctx, uint64_t tsc_ns) {
  ctx->mock_tsc_ns = tsc_ns;
}

/* ── code under test ──────────────────────────────────────────────────── */

uint64_t ut_txv_calc_frame_count_since_epoch(ut_txv_ctx* ctx, uint64_t cur_tai,
                                             uint64_t required_tai) {
  return tv_frame_count_since_epoch(&ctx->session, cur_tai, required_tai);
}

int ut_txv_sync_pacing(ut_txv_ctx* ctx, uint64_t required_tai) {
  return tv_pacing_sync(&ctx->impl, &ctx->session, required_tai, /*second_field=*/false);
}

uint64_t ut_txv_pacing_required_tai(ut_txv_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                    uint64_t timestamp) {
  return tv_pacing_required_tai(&ctx->session, tfmt, timestamp);
}

/* Header mempool and TX ring on a session port, as tv_mempool_init()/tv_init_hw() would.
 * Shared by every driver below that lets the production builders run. */
static int ut_txv_tx_leg_init(struct ut_txv_ctx* ctx, int port, unsigned int cache_size) {
  static unsigned int path_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  char ring_name[RTE_RING_NAMESIZE];

  snprintf(pool_name, sizeof(pool_name), "ut_txv_pool_%u", path_idx);
  snprintf(ring_name, sizeof(ring_name), "ut_txv_ring_%u", path_idx++);
  s->mbuf_mempool_hdr[port] =
      rte_pktmbuf_pool_create(pool_name, 32, cache_size, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
  s->ring[port] = ut_ring_create(ring_name, 32);
  if (!s->mbuf_mempool_hdr[port] || !s->ring[port]) return -1;
  return 0;
}

static void ut_txv_tx_leg_uinit(struct ut_txv_ctx* ctx, int port) {
  struct st_tx_video_session_impl* s = &ctx->session;

  if (s->ring[port]) {
    ut_ring_drain(s->ring[port]);
    rte_ring_free(s->ring[port]);
    s->ring[port] = NULL;
  }
  rte_mempool_free(s->mbuf_mempool_hdr[port]);
  s->mbuf_mempool_hdr[port] = NULL;
}

static int ut_txv_tx_path_init(struct ut_txv_ctx* ctx) {
  return ut_txv_tx_leg_init(ctx, MTL_SESSION_PORT_P, 0);
}

static void ut_txv_tx_path_uinit(struct ut_txv_ctx* ctx) {
  ut_txv_tx_leg_uinit(ctx, MTL_SESSION_PORT_P);
}

/* One frame of total_pkts 4-byte packets, sent one per bulk, with no chain mbufs. */
static void ut_txv_frame_setup(struct ut_txv_ctx* ctx, struct st_frame_trans* frame,
                               uint8_t* data, int total_pkts) {
  struct st_tx_video_session_impl* s = &ctx->session;

  frame->addr = data;
  frame->idx = 0;
  frame->priv = s;
  s->st20_frames = frame;
  s->st20_frames_cnt = 1;
  s->st20_frame_size = UT_TXV_FRAME_SIZE;
  s->st20_fb_size = UT_TXV_FRAME_SIZE;
  s->st20_linesize = UT_TXV_FRAME_SIZE;
  s->st20_bytes_in_line = UT_TXV_FRAME_SIZE;
  s->st20_pkts_in_line = 1;
  s->st20_pkt_len = UT_TXV_FRAME_SIZE;
  s->st20_total_pkts = total_pkts;
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  s->st20_pg.size = UT_TXV_FRAME_SIZE;
  s->st20_pg.coverage = 2;
  s->bulk = 1;
  s->tx_no_chain = true;
  s->ops.num_port = 1;
  s->ops.type = ST20_TYPE_FRAME_LEVEL;
  s->ops.packing = ST20_PACKING_GPM_SL;
  s->ops.width = 2;
  s->ops.height = 1;
}

int ut_txv_run_frame_tasklet(ut_txv_ctx* ctx, enum st10_timestamp_fmt tfmt,
                             uint64_t timestamp, uint64_t* packet_tsc,
                             uint64_t* packet_ptp) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frame = {0};
  struct rte_mbuf* packet = NULL;
  uint8_t frame_data[UT_TXV_FRAME_SIZE] = {0};
  int ret = -1;

  if (ut_txv_tx_path_init(ctx) < 0) goto out;

  ut_txv_frame_setup(ctx, &frame, frame_data, 1);
  ctx->app_tfmt = tfmt;
  ctx->app_timestamp = timestamp;
  ctx->get_next_frame_calls = 0;
  ctx->notify_frame_done_calls = 0;

  ut_txv_tasklet_handler(&ctx->mgr);
  ctx->frame_status = s->st20_frame_stat;
  ctx->frame_refcnt = rte_atomic32_read(&frame.refcnt);
  if (rte_ring_sc_dequeue(s->ring[MTL_SESSION_PORT_P], (void**)&packet) < 0) goto out;
  *packet_tsc = st_tx_mbuf_get_tsc(packet);
  *packet_ptp = st_tx_mbuf_get_ptp(packet);
  ret = 0;

out:
  rte_pktmbuf_free(packet);
  ut_txv_tx_path_uinit(ctx);
  s->st20_frames = NULL;
  return ret;
}

/* an rtcp pkt as a receiver sends it: eth/ipv4/udp and a NACK of pkt 0 */
static struct rte_mbuf* ut_txv_rtcp_pkt(enum ut_txv_rtcp_pkt kind) {
  struct rte_mbuf* m = rte_pktmbuf_alloc(ut_pool());
  size_t rtcp_len = sizeof(struct mt_rtcp_hdr) + sizeof(struct mt_rtcp_fci);
  size_t len = kind == UT_TXV_RTCP_RUNT ? sizeof(struct mt_udp_hdr) - 1
                                        : sizeof(struct mt_udp_hdr) + rtcp_len;
  uint8_t* data = m ? (uint8_t*)rte_pktmbuf_append(m, len) : NULL;

  if (!data) {
    rte_pktmbuf_free(m);
    return NULL;
  }
  memset(data, 0, len);
  if (kind == UT_TXV_RTCP_RUNT) return m;
  struct mt_udp_hdr* hdr = (struct mt_udp_hdr*)data;
  hdr->ipv4.version_ihl = RTE_IPV4_VHL_DEF + (kind == UT_TXV_RTCP_IP_OPTIONS ? 1 : 0);
  hdr->udp.dgram_len = htons(sizeof(struct rte_udp_hdr) + rtcp_len);
  struct mt_rtcp_hdr* rtcp = (struct mt_rtcp_hdr*)&hdr[1];
  rtcp->flags = 0x80;
  rtcp->ptype = MT_RTCP_PTYPE_NACK;
  rtcp->len = htons(rtcp_len / 4 - 1);
  memcpy(rtcp->name, "IMTL", 4);
  rtcp->fci[0].start = htons(0);
  rtcp->fci[0].follow = htons(0);
  return m;
}

int ut_txv_run_rtcp_visit(ut_txv_ctx* ctx, enum ut_txv_rtcp_pkt kind, bool rtcp,
                          struct ut_txv_rtcp_visit_out* out) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frame = {0};
  uint8_t frame_data[UT_TXV_FRAME_SIZE] = {0};
  struct mt_rtcp_tx rtcp_tx;
  struct rte_mempool* pool = ut_pool();
  int ret = -1;

  memset(out, 0, sizeof(*out));
  memset(&rtcp_tx, 0, sizeof(rtcp_tx));
  rtcp_tx.active = true;
  (void)snprintf(rtcp_tx.name, sizeof(rtcp_tx.name), "ut_txv_rtcp");
  /* nothing sent yet: every nack asks for more than the ring holds */
  rtcp_tx.mbuf_ring = mt_u64_fifo_init(16, SOCKET_ID_ANY);
  if (!rtcp_tx.mbuf_ring || ut_txv_tx_path_init(ctx) < 0) goto out;
  ut_txv_frame_setup(ctx, &frame, frame_data, 1);
  if (rtcp) s->ops.flags |= ST20_TX_FLAG_ENABLE_RTCP;
  s->rtcp_q[MTL_SESSION_PORT_P] = (struct mt_rxq_entry*)&ctx->rtcp_rx_cnt;
  s->rtcp_tx[MTL_SESSION_PORT_P] = &rtcp_tx;
  unsigned int avail = rte_mempool_avail_count(pool);
  ctx->rtcp_rx_cnt = 0;
  if (kind != UT_TXV_RTCP_NONE) {
    ctx->rtcp_rx_pkts[0] = ut_txv_rtcp_pkt(kind);
    if (!ctx->rtcp_rx_pkts[0]) goto out;
    ctx->rtcp_rx_cnt = 1;
  }
  ctx->rtcp_polls = 0;
  ctx->get_next_frame_calls = 0;
  ut_txv_rtcp_visit_ctx = ctx;
  ut_txv_tasklet_handler(&ctx->mgr);
  ut_txv_rtcp_visit_ctx = NULL;
  out->polls = ctx->rtcp_polls;
  out->next_calls_at_poll = ctx->rtcp_next_calls_at_poll;
  out->next_calls = ctx->get_next_frame_calls;
  out->nack_received = rtcp_tx.stat_nack_received;
  out->retransmit_fail = rtcp_tx.stat_rtp_retransmit_fail;
  out->drop_invalid = rtcp_tx.stat_nack_drop_invalid;
  /* the pkts a visit did not read are still the queue's */
  out->rx_pkts_freed = rte_mempool_avail_count(pool) + ctx->rtcp_rx_cnt == avail;
  ret = 0;

out:
  ut_txv_rtcp_visit_ctx = NULL;
  if (ctx->rtcp_rx_cnt) rte_pktmbuf_free_bulk(ctx->rtcp_rx_pkts, ctx->rtcp_rx_cnt);
  ctx->rtcp_rx_cnt = 0;
  s->ops.flags &= ~ST20_TX_FLAG_ENABLE_RTCP;
  s->rtcp_q[MTL_SESSION_PORT_P] = NULL;
  s->rtcp_tx[MTL_SESSION_PORT_P] = NULL;
  ut_ring_drain(s->ring[MTL_SESSION_PORT_P]);
  ut_txv_tx_path_uinit(ctx);
  s->st20_frames = NULL;
  if (rtcp_tx.mbuf_ring) mt_u64_fifo_uinit(rtcp_tx.mbuf_ring);
  return ret;
}

static int ut_txv_mark_stamps(struct rte_mempool* pool, uint64_t stamp) {
  struct rte_mbuf* mbufs[pool->size];

  if (rte_pktmbuf_alloc_bulk(pool, mbufs, pool->size) < 0) return -ENOMEM;
  for (unsigned int i = 0; i < pool->size; i++) {
    st_tx_mbuf_set_tsc(mbufs[i], stamp);
    st_tx_mbuf_set_ptp(mbufs[i], stamp);
  }
  rte_pktmbuf_free_bulk(mbufs, pool->size);
  return 0;
}

int ut_txv_run_frame_stamps(ut_txv_ctx* ctx, const enum st21_tx_pacing_way* ways,
                            int num_port, unsigned int bulk, int total_pkts,
                            uint64_t build_ns, struct ut_txv_stamps* stamps) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frame = {0};
  uint8_t frame_data[UT_TXV_STAMP_PKTS * UT_TXV_FRAME_SIZE] = {0};
  int builds = (total_pkts + (int)bulk - 1) / (int)bulk;
  int pkts = builds * (int)bulk;
  int ret = -1;

  if (pkts > UT_TXV_STAMP_PKTS) return -EINVAL;
  for (int port = 0; port < num_port; port++) {
    if (ut_txv_tx_leg_init(ctx, port, 0) < 0) goto out;
    if (ut_txv_mark_stamps(s->mbuf_mempool_hdr[port], UT_TXV_NO_STAMP) < 0) goto out;
  }
  ut_txv_frame_setup(ctx, &frame, frame_data, total_pkts);
  s->st20_frame_size = (size_t)total_pkts * UT_TXV_FRAME_SIZE;
  s->st20_fb_size = s->st20_frame_size;
  s->ops.height = total_pkts;
  s->ops.num_port = num_port;
  for (int port = 0; ways && port < MTL_SESSION_PORT_MAX; port++)
    ut_txv_set_way(s, port, ways[port]);
  s->bulk = bulk;
  ctx->app_tfmt = ST10_TIMESTAMP_FMT_TAI;
  ctx->app_timestamp = 0;

  for (int b = 0; b < builds; b++) {
    ut_txv_tasklet_handler(&ctx->mgr);
    ctx->mock_tsc_ns += build_ns;
  }
  if (s->st20_frame_stat != ST21_TX_STAT_WAIT_FRAME) goto out;
  for (int port = 0; port < num_port; port++) {
    if (rte_ring_count(s->ring[port]) != (unsigned int)pkts) goto out;
    for (int i = 0; i < pkts; i++) {
      struct rte_mbuf* pkt;
      if (rte_ring_sc_dequeue(s->ring[port], (void**)&pkt) < 0) goto out;
      stamps->tsc[port][i] = st_tx_mbuf_get_tsc(pkt);
      stamps->ptp[port][i] = st_tx_mbuf_get_ptp(pkt);
      rte_pktmbuf_free(pkt);
    }
  }
  ret = pkts;

out:
  for (int port = 0; port < num_port; port++) ut_txv_tx_leg_uinit(ctx, port);
  s->st20_frames = NULL;
  return ret;
}

mtl_iova_t ut_txv_frame_offset_iova(ut_txv_ctx* ctx, mtl_iova_t iova,
                                    const mtl_iova_t* page_iova, uint16_t pages,
                                    size_t offset) {
  uint8_t va[UT_TXV_IOVA_PAGES_MAX * UT_TXV_IOVA_PAGE_LEN];
  struct st_page_info page_table[UT_TXV_IOVA_PAGES_MAX];
  struct st_frame_trans frame = {
      .addr = va, .iova = iova, .page_table = page_table, .page_table_len = pages};

  if (pages > UT_TXV_IOVA_PAGES_MAX) return MTL_BAD_IOVA;
  for (uint16_t i = 0; i < pages; i++) {
    page_table[i].iova = page_iova[i];
    page_table[i].addr = va + (size_t)i * UT_TXV_IOVA_PAGE_LEN;
    page_table[i].len = UT_TXV_IOVA_PAGE_LEN;
  }
  return tv_frame_get_offset_iova(&ctx->session, &frame, offset);
}

static int ut_txv_visit_lines_ready(void* priv, uint16_t frame_idx,
                                    struct st20_tx_slice_meta* meta) {
  struct ut_txv_ctx* ctx = priv;
  (void)frame_idx;
  meta->lines_ready = ctx->visit_slice_lines;
  ctx->mock_tsc_ns += ctx->lines_ns;
  return 0;
}

void ut_txv_set_visit_slice_lines(ut_txv_ctx* ctx, int lines) {
  ctx->visit_slice_lines = lines;
}

void ut_txv_set_visit_lag_ns(ut_txv_ctx* ctx, uint64_t lag_ns) {
  ctx->visit_lag_ns = lag_ns;
}

void ut_txv_set_visit_lines_ns(ut_txv_ctx* ctx, uint64_t lines_ns) {
  ctx->lines_ns = lines_ns;
}

int64_t ut_txv_run_frame_visit(ut_txv_ctx* ctx, int pkt_idx, int64_t ahead_ns) {
  return ut_txv_run_frame_visit_cursor(ctx, pkt_idx, ctx->mock_tsc_ns + ahead_ns);
}

int64_t ut_txv_run_frame_visit_cursor(ut_txv_ctx* ctx, int pkt_idx,
                                      long double cursor_ns) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frame = {0};
  uint8_t frame_data[2 * UT_TXV_FRAME_SIZE] = {0};

  if (ut_txv_tx_path_init(ctx) < 0) return 0;
  ut_txv_frame_setup(ctx, &frame, frame_data, 2);
  if (ctx->visit_slice_lines >= 0) {
    s->ops.type = ST20_TYPE_SLICE_LEVEL;
    s->ops.query_frame_lines_ready = ut_txv_visit_lines_ready;
    s->st20_frame_lines_ready = 0;
  }
  rte_atomic32_set(&frame.refcnt, 1);
  s->st20_frame_stat = ST21_TX_STAT_SENDING_PKTS;
  s->st20_pkt_idx = pkt_idx;
  s->pacing.tsc_time_cursor = cursor_ns;
  ctx->mgr.visit_tsc = ctx->mock_tsc_ns - ctx->visit_lag_ns; /* the transmitter call's */
  ut_txv_tasklet_handler(&ctx->mgr);
  ut_txv_tx_path_uinit(ctx);
  s->st20_frames = NULL;
  return s->lead_min_ns;
}

/* Queues one app packet for tv_build_rtp_burst() on a one-packet RTP-level frame. */
static int ut_txv_rtp_setup(struct ut_txv_ctx* ctx, bool second_field, bool tx_no_chain) {
  static unsigned int test_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  char ring_name[RTE_RING_NAMESIZE];

  snprintf(ring_name, sizeof(ring_name), "ut_txv_app_ring_%u", test_idx++);
  s->packet_ring = ut_ring_create(ring_name, 32);
  if (!s->packet_ring) return -1;

  struct rte_mbuf* app_pkt = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  if (!app_pkt) return -1;
  /* st20_tx_put_mbuf() leaves room for MTL's own mt_udp_hdr in the no-chain case; in
   * the chain case MTL prepends a header mbuf, so the app packet starts at the RTP
   * header */
  size_t hdr_offset = tx_no_chain ? sizeof(struct mt_udp_hdr) : 0;
  size_t app_pkt_len = hdr_offset + sizeof(struct st20_rfc4175_rtp_hdr);
  uint8_t* app_data = rte_pktmbuf_mtod(app_pkt, uint8_t*);
  memset(app_data, 0, app_pkt_len);
  app_pkt->data_len = app_pkt_len;
  app_pkt->pkt_len = app_pkt_len;
  struct st20_rfc4175_rtp_hdr* rfc4175 =
      (struct st20_rfc4175_rtp_hdr*)(app_data + hdr_offset);
  rfc4175->row_number = htons(second_field ? ST20_SECOND_FIELD : 0);
  /* the builders only treat a packet as the start of a new frame, and so only read
   * the parity, when its RTP timestamp differs from the last one sent */
  rfc4175->base.tmstamp = s->st20_rtp_time + 1;
  if (rte_ring_sp_enqueue(s->packet_ring, app_pkt) < 0) {
    rte_pktmbuf_free(app_pkt);
    return -1;
  }

  s->bulk = 4; /* production's default */
  s->tx_no_chain = tx_no_chain;
  s->ops.num_port = 1;
  s->ops.type = ST20_TYPE_RTP_LEVEL;
  s->ops.notify_rtp_done = ut_txv_notify_rtp_done;
  /* a one-packet frame, so tv_build_rtp_burst() consumes the single app packet queued
   * above and pads the rest of the burst with dummies */
  s->st20_total_pkts = 1;
  s->st20_pkt_idx = 0;
  return 0;
}

static void ut_txv_rtp_teardown(struct ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;

  if (!s->packet_ring) return;
  ut_ring_drain(s->packet_ring);
  rte_ring_free(s->packet_ring);
  s->packet_ring = NULL;
}

bool ut_txv_rtp_link_drain(ut_txv_ctx* ctx, bool down) {
  struct st_tx_video_session_impl* s = &ctx->session;
  bool drain = true;

  if (ut_txv_tx_path_init(ctx) < 0 || ut_txv_rtp_setup(ctx, false, true) < 0) goto out;
  ut_txv_set_link_down(ctx, MTL_PORT_P, down);
  s->tx_link_resync = 1 << MTL_SESSION_PORT_P;
  ut_txv_tasklet_handler(&ctx->mgr);
  ut_txv_advance(ctx, ST_TX_VIDEO_RECLAIM_NS);
  ut_txv_tasklet_handler(&ctx->mgr);
  drain = s->tx_link_drain;
out:
  ut_txv_rtp_teardown(ctx);
  ut_txv_tx_path_uinit(ctx);
  return drain;
}

bool ut_txv_rtp_link_flap(ut_txv_ctx* ctx, uint16_t framebuff_cnt) {
  struct st_tx_video_session_impl* s = &ctx->session;
  bool drain = true;

  if (ut_txv_tx_path_init(ctx) < 0 || ut_txv_rtp_setup(ctx, false, true) < 0) goto out;
  s->st20_frames_cnt = framebuff_cnt;
  ut_txv_set_link_down(ctx, MTL_PORT_P, true);
  s->tx_link_resync = 1 << MTL_SESSION_PORT_P;
  ut_txv_tasklet_handler(&ctx->mgr);
  ut_txv_advance(ctx, ST_TX_VIDEO_RECLAIM_NS);
  ut_txv_tasklet_handler(&ctx->mgr);
  ut_txv_set_link_down(ctx, MTL_PORT_P, false);
  ut_txv_advance(ctx, ST_TX_VIDEO_RECLAIM_NS);
  ut_txv_tasklet_handler(&ctx->mgr);
  drain = s->tx_link_drain;
out:
  s->st20_frames_cnt = 0;
  ut_txv_rtp_teardown(ctx);
  ut_txv_tx_path_uinit(ctx);
  return drain;
}

static int ut_txv_rtp_enqueue(struct st_tx_video_session_impl* s, uint32_t tmstamp_ho,
                              int count) {
  size_t hdr_offset = s->tx_no_chain ? sizeof(struct mt_udp_hdr) : 0;
  size_t app_pkt_len = hdr_offset + sizeof(struct st20_rfc4175_rtp_hdr);

  for (int i = 0; i < count; i++) {
    struct rte_mbuf* pkt = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
    if (!pkt) return -ENOMEM;
    uint8_t* data = rte_pktmbuf_mtod(pkt, uint8_t*);
    memset(data, 0, app_pkt_len);
    pkt->data_len = app_pkt_len;
    pkt->pkt_len = app_pkt_len;
    struct st_rfc3550_rtp_hdr* rtp = (struct st_rfc3550_rtp_hdr*)(data + hdr_offset);
    rtp->tmstamp = htonl(tmstamp_ho);
    if (rte_ring_sp_enqueue(s->packet_ring, pkt) < 0) {
      rte_pktmbuf_free(pkt);
      return -ENOSPC;
    }
  }
  return 0;
}

int ut_txv_rtp_resync_mid_frame(ut_txv_ctx* ctx, bool tx_no_chain,
                                struct ut_txv_rtp_resync_result* out) {
  static unsigned int test_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  char ring_name[RTE_RING_NAMESIZE];
  const uint32_t old_ts = 1000;
  const uint32_t new_ts = 2500;
  int ret = -1;

  memset(out, 0, sizeof(*out));
  if (ut_txv_tx_path_init(ctx) < 0) goto out;
  snprintf(ring_name, sizeof(ring_name), "ut_txv_rtp_resync_%u", test_idx++);
  s->packet_ring = ut_ring_create(ring_name, 32);
  if (!s->packet_ring) goto out;

  s->bulk = 4;
  s->tx_no_chain = tx_no_chain;
  s->ops.num_port = 1;
  s->ops.type = ST20_TYPE_RTP_LEVEL;
  s->ops.flags |= ST20_TX_FLAG_USER_TIMESTAMP;
  s->ops.notify_rtp_done = ut_txv_notify_rtp_done;
  s->st20_total_pkts = 8;
  s->st20_pkt_idx = 0;
  s->st20_rtp_time = UINT32_MAX;

  /* Frame 1 first half: establishes st20_rtp_time = htonl(old_ts) and pacing cursor */
  ut_txv_set_mock_ptp_time(ctx, 1000000000ULL);
  ut_txv_set_mock_tsc_time(ctx, 1000000000ULL);
  if (ut_txv_rtp_enqueue(s, old_ts, 4) < 0) goto out;
  ut_txv_tasklet_handler(&ctx->mgr);
  ut_ring_drain(s->ring[MTL_SESSION_PORT_P]);

  /* Link down 300 ms later, mid-frame */
  ut_txv_advance(ctx, 300000000ULL);
  out->resync_tsc = ctx->mock_tsc_ns;
  s->tx_link_resync = 1 << MTL_SESSION_PORT_P;
  ut_txv_tasklet_handler(&ctx->mgr);

  /* App pushes tail of frame 1 (old_ts) followed by start of frame 2 (new_ts) */
  if (ut_txv_rtp_enqueue(s, old_ts, 4) < 0) goto out;
  if (ut_txv_rtp_enqueue(s, new_ts, 4) < 0) goto out;

  bool saw_first = false;
  for (int step = 0; step < 16; step++) {
    ut_txv_tasklet_handler(&ctx->mgr);
    struct rte_mbuf* pkt;
    while (rte_ring_sc_dequeue(s->ring[MTL_SESSION_PORT_P], (void**)&pkt) == 0) {
      uint32_t idx = st_tx_mbuf_get_idx(pkt);
      if (idx != ST_TX_DUMMY_PKT_IDX) {
        struct rte_mbuf* rtp_seg = tx_no_chain ? pkt : pkt->next;
        size_t off = tx_no_chain ? sizeof(struct mt_udp_hdr) : 0;
        uint32_t ts = ntohl(
            rte_pktmbuf_mtod_offset(rtp_seg, struct st_rfc3550_rtp_hdr*, off)->tmstamp);
        if (!saw_first) {
          out->first_pkt_idx = idx;
          out->first_pkt_tsc = st_tx_mbuf_get_tsc(pkt);
          saw_first = true;
        }
        if (ts == old_ts)
          out->old_frame_pkts++;
        else if (ts == new_ts)
          out->new_frame_pkts++;
      }
      rte_pktmbuf_free(pkt);
    }
  }
  out->pool_clean =
      rte_mempool_in_use_count(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]) == 0;
  ret = 0;

out:
  ut_txv_rtp_teardown(ctx);
  ut_txv_tx_path_uinit(ctx);
  return ret;
}

int ut_txv_rtp_resync_notifies_app(ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;
  int calls = -1;

  if (ut_txv_tx_path_init(ctx) < 0 || ut_txv_rtp_setup(ctx, false, true) < 0) goto out;
  ctx->notify_rtp_done_calls = 0;
  s->tx_link_resync = 1 << MTL_SESSION_PORT_P;
  ut_txv_tasklet_handler(&ctx->mgr);
  calls = ctx->notify_rtp_done_calls;
out:
  ut_txv_rtp_teardown(ctx);
  ut_txv_tx_path_uinit(ctx);
  return calls;
}

/* Drives the RTP-level builders (tv_build_rtp() when tx_no_chain, otherwise
 * tv_build_rtp_chain()) with one app packet whose st20_rfc4175_rtp_hdr names the
 * given field parity, so the F-bit extraction feeding tv_pacing_sync() runs for
 * real. Reports the epoch slot the session settled on. */
int ut_txv_run_rtp_tasklet(ut_txv_ctx* ctx, bool second_field, bool tx_no_chain,
                           uint64_t* epoch) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mbuf* built_pkt = NULL;
  int ret = -1;

  if (ut_txv_tx_path_init(ctx) < 0) goto out;
  if (ut_txv_rtp_setup(ctx, second_field, tx_no_chain) < 0) goto out;

  ut_txv_tasklet_handler(&ctx->mgr);
  /* a built packet on the TX ring is the proof the builder actually ran */
  if (rte_ring_sc_dequeue(s->ring[MTL_SESSION_PORT_P], (void**)&built_pkt) < 0) goto out;
  *epoch = s->pacing.cur_epochs;
  ret = 0;

out:
  rte_pktmbuf_free(built_pkt);
  ut_txv_rtp_teardown(ctx);
  ut_txv_tx_path_uinit(ctx);
  return ret;
}

static int ut_txv_rtp_put(struct ut_txv_ctx* ctx, const struct ut_txv_rtp_pkt* in) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st22_tx_video_session_handle_impl st22_handle = {
      .parent = &ctx->impl, .type = MT_ST22_HANDLE_TX_VIDEO, .impl = s};
  bool st22 = s->s_type == MT_ST22_HANDLE_TX_VIDEO;
  struct st20_rfc4175_rtp_hdr* rtp;
  uint16_t len = sizeof(*rtp);
  void* pkt;

  pkt = st22 ? st22_tx_get_mbuf(&st22_handle, (void**)&rtp)
             : st20_tx_get_mbuf(&ctx->handle, (void**)&rtp);
  if (!pkt) return -ENOMEM;
  memset(rtp, 0, len);
  rtp->base.tmstamp = htonl(in->rtp_ts);
  if (st22) {
    if (in->tai) return st22_tx_put_mbuf_tai(&st22_handle, pkt, len, in->tai);
    return st22_tx_put_mbuf(&st22_handle, pkt, len);
  }
  if (in->tai) return st20_tx_put_mbuf_tai(&ctx->handle, pkt, len, in->tai);
  return st20_tx_put_mbuf(&ctx->handle, pkt, len);
}

static uint32_t ut_txv_rtp_sent_ts(struct st_tx_video_session_impl* s,
                                   struct rte_mbuf* pkt) {
  struct st_rfc3550_rtp_hdr* rtp =
      s->tx_no_chain ? rte_pktmbuf_mtod_offset(pkt, struct st_rfc3550_rtp_hdr*,
                                               sizeof(struct mt_udp_hdr))
                     : rte_pktmbuf_mtod(pkt->next, struct st_rfc3550_rtp_hdr*);
  return ntohl(rtp->tmstamp);
}

static int ut_txv_rtp_collect(struct st_tx_video_session_impl* s, int port,
                              struct ut_txv_rtp_sent* sent) {
  int built = 0;

  for (struct rte_mbuf* pkt; rte_ring_sc_dequeue(s->ring[port], (void**)&pkt) == 0;
       built++) {
    sent[built].ptp = st_tx_mbuf_get_ptp(pkt);
    sent[built].tsc = st_tx_mbuf_get_tsc(pkt);
    sent[built].rtp_ts = ut_txv_rtp_sent_ts(s, pkt);
    rte_pktmbuf_free(pkt);
  }
  return built;
}

int ut_txv_run_rtp_pkts(ut_txv_ctx* ctx, bool tx_no_chain,
                        const struct ut_txv_rtp_pkt* pkts, int nb_pkts,
                        struct ut_txv_rtp_sent* sent, struct ut_txv_rtp_sent* sent_r) {
  static unsigned int pool_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  int num_port = sent_r ? 2 : 1;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  int ret = -1;

  if (nb_pkts > UT_TXV_RTP_PKTS_MAX) return -EINVAL;
  /* cached like production's, as a bulk of 1 has tv_build_rtp_burst() allocate 0 mbufs,
   * which an uncached pool fails */
  for (int port = 0; port < num_port; port++)
    if (ut_txv_tx_leg_init(ctx, port, 8) < 0) goto out;
  if (!tx_no_chain) {
    snprintf(pool_name, sizeof(pool_name), "ut_txv_rtp_chain_%u", pool_idx++);
    s->mbuf_mempool_chain = rte_pktmbuf_pool_create(
        pool_name, 32, 8, 0, RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
    if (!s->mbuf_mempool_chain) goto out;
  }
  ctx->handle.parent = &ctx->impl;
  ctx->handle.type = MT_HANDLE_TX_VIDEO;
  ctx->handle.impl = s;
  s->socket_id = (int)rte_socket_id();
  s->tx_no_chain = tx_no_chain;
  s->bulk = 1; /* one pkt a call, so the eof dummy padding never runs with a TAI */
  s->ops.num_port = num_port;
  s->ops.type = ST20_TYPE_RTP_LEVEL;
  s->ops.notify_rtp_done = ut_txv_notify_rtp_done;
  s->ops.rtp_ring_size = 2 * UT_TXV_RTP_PKTS_MAX; /* a power of 2 that holds them all */
  s->rtp_pkt_max_size = sizeof(struct st20_rfc4175_rtp_hdr);
  s->st20_total_pkts = UT_TXV_RTP_PKTS_MAX;
  s->st20_pkt_idx = 0;
  if (tv_init_packet_ring(&ctx->mgr, s) < 0) goto out;

  for (int i = 0; i < nb_pkts; i++)
    if (ut_txv_rtp_put(ctx, &pkts[i]) < 0) goto out;
  for (int i = 0; i < nb_pkts; i++) {
    ut_txv_tasklet_handler(&ctx->mgr);
    if (rte_ring_count(s->ring[MTL_SESSION_PORT_P]) != (unsigned int)i + 1) break;
    sent[i].epoch = s->pacing.cur_epochs;
    if (sent_r) sent_r[i].epoch = s->pacing.cur_epochs;
  }
  ret = ut_txv_rtp_collect(s, MTL_SESSION_PORT_P, sent);
  if (sent_r && ut_txv_rtp_collect(s, MTL_SESSION_PORT_R, sent_r) != ret) ret = -EIO;

out:
  ut_txv_rtp_teardown(ctx);
  for (int port = 0; port < num_port; port++) ut_txv_tx_leg_uinit(ctx, port);
  rte_mempool_free(s->mbuf_mempool_chain);
  s->mbuf_mempool_chain = NULL;
  return ret;
}

static int ut_txv_st22_frame_setup(struct ut_txv_ctx* ctx, struct st_frame_trans* frame,
                                   enum st10_timestamp_fmt tfmt, uint64_t timestamp) {
  static unsigned int test_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  char ring_name[RTE_RING_NAMESIZE];

  snprintf(ring_name, sizeof(ring_name), "ut_txv_st22_ring_%u", test_idx++);
  s->ring[MTL_SESSION_PORT_P] = ut_ring_create(ring_name, 32);
  if (!s->ring[MTL_SESSION_PORT_P]) return -1;

  frame->idx = 0;
  frame->priv = s;
  frame->sh_cur = &frame->sh_info[0];
  s->st20_frames = frame;
  s->st20_frames_cnt = 1;
  /* codestream_size == pkt_len makes tv_build_st22_burst() compute exactly one
   * total packet; its "not > allowed" / "not zero" size checks both pass. */
  s->st20_pkt_len = 4;
  s->st22_codestream_size = 4;
  /* Required for tv_build_st22_burst() to enter its "start a new frame" branch at
   * all -- ut_txv_ctx is calloc'd, and ST21_TX_STAT_WAIT_FRAME is not the
   * zero value of enum st21_tx_frame_status (ST21_TX_STAT_UNKNOWN is). */
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  s->ops.num_port = 1;
  memset(&ctx->st22_info, 0, sizeof(ctx->st22_info));
  ctx->st22_info.get_next_frame = ut_txv_st22_get_next_frame;
  s->st22_info = &ctx->st22_info;
  ctx->app_tfmt = tfmt;
  ctx->app_timestamp = timestamp;
  return 0;
}

static void ut_txv_st22_frame_teardown(struct ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->st22_info = NULL;
  ut_ring_drain(s->ring[MTL_SESSION_PORT_P]);
  rte_ring_free(s->ring[MTL_SESSION_PORT_P]);
  s->ring[MTL_SESSION_PORT_P] = NULL;
  s->st20_frames = NULL;
}

/* Drives exactly as much of tv_build_st22_burst() as the frame->tx_st22_meta.timestamp
 * / .rtp_timestamp assignment needs: tv_select_build_burst() picks
 * tv_build_st22_burst() purely because s->st22_info is non-NULL (no ops.type check),
 * and that function returns MTL_TASKLET_HAS_PENDING right after the metadata
 * assignment, before touching any mempool or building a packet -- so the only
 * prerequisite here is a non-full ring for its rte_ring_full() guard. */
int ut_txv_run_st22_next_frame_step(ut_txv_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                    uint64_t timestamp, uint64_t* frame_timestamp,
                                    uint32_t* frame_rtp_timestamp) {
  struct st_frame_trans frame = {0};
  int ret = -1;

  if (ut_txv_st22_frame_setup(ctx, &frame, tfmt, timestamp) < 0) goto out;

  ut_txv_tasklet_handler(&ctx->mgr);
  *frame_timestamp = frame.tx_st22_meta.timestamp;
  *frame_rtp_timestamp = frame.tx_st22_meta.rtp_timestamp;
  ret = 0;

out:
  ut_txv_st22_frame_teardown(ctx);
  return ret;
}

int ut_txv_run_frame_begin(ut_txv_ctx* ctx, bool st22, enum ut_txv_begin_app app,
                           int visits, struct ut_txv_begin_out* out) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frames[2] = {0};
  struct st_frame_trans* frame = &frames[0];
  uint8_t frame_data[UT_TXV_FRAME_SIZE] = {0};
  uint8_t user_meta[8];
  int ret = -1;

  memset(out, 0, sizeof(*out));
  if (st22) {
    if (ut_txv_st22_frame_setup(ctx, frame, ST10_TIMESTAMP_FMT_TAI, 0) < 0) goto out;
    ctx->st22_info.notify_frame_done = ut_txv_st22_notify_frame_done;
    if (app == UT_TXV_BEGIN_BAD_META)
      ctx->app_codestream_size = s->st22_codestream_size + 1;
  } else {
    if (ut_txv_tx_path_init(ctx) < 0) goto out;
    ut_txv_frame_setup(ctx, frame, frame_data, 1);
    frame->user_meta = user_meta;
    frame->user_meta_buffer_size = sizeof(user_meta);
    ctx->app_user_meta_size = app == UT_TXV_BEGIN_BAD_META ? sizeof(user_meta) + 1 : 4;
  }
  /* a free frame past the session's frames, which a missing bound check would take */
  frames[1] = frames[0];
  frames[1].idx = 1;
  s->ops.interlaced = true;
  s->stat_user_busy_first = true; /* as tv_attach() sets it */
  ctx->app_busy = app == UT_TXV_BEGIN_BUSY;
  if (app == UT_TXV_BEGIN_IN_USE) rte_atomic32_set(&frame->refcnt, 1);
  if (app == UT_TXV_BEGIN_BAD_IDX) ctx->app_frame_idx = s->st20_frames_cnt;
  ctx->get_next_frame_calls = 0;
  ctx->notify_frame_done_calls = 0;

  for (int v = 0; v < visits; v++) out->visit_ret = ut_txv_tasklet_handler(&ctx->mgr);
  out->ret_code = s->stat_build_ret_code;
  out->sending = s->st20_frame_stat == ST21_TX_STAT_SENDING_PKTS;
  out->refcnt = rte_atomic32_read(&frame->refcnt);
  out->past_refcnt = rte_atomic32_read(&frames[1].refcnt);
  out->next_calls = ctx->get_next_frame_calls;
  out->done_calls = ctx->notify_frame_done_calls;
  out->done_idx = ctx->notify_frame_done_idx;
  out->done_status = ctx->notify_frame_done_status;
  out->user_busy = s->port_user_stats.stat_user_busy;
  out->user_meta_cnt = s->port_user_stats.stat_user_meta_cnt;
  out->first_field = s->port_user_stats.stat_interlace_first_field;
  out->second_field = s->port_user_stats.stat_interlace_second_field;
  out->max_next_frame_us = s->stat_max_next_frame_us;
  ret = 0;

out:
  ctx->app_busy = false;
  ctx->app_frame_idx = 0;
  ctx->app_user_meta_size = 0;
  ctx->app_codestream_size = 0;
  s->ops.interlaced = false;
  if (st22) {
    ut_txv_st22_frame_teardown(ctx);
  } else {
    ut_txv_tx_path_uinit(ctx);
    s->st20_frames = NULL;
  }
  return ret;
}

static int ut_txv_peer_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                      struct st20_tx_frame_meta* meta) {
  struct ut_txv_ctx* ctx = priv;
  (void)next_frame_idx;
  (void)meta;
  ctx->peer_get_next_frame_calls++;
  return -EBUSY;
}

static struct st_tx_video_session_impl* ut_txv_peer_create(struct ut_txv_ctx* ctx,
                                                           int idx, bool active) {
  static unsigned int test_idx;
  struct st_tx_video_session_impl* peer = calloc(1, sizeof(*peer));
  char ring_name[RTE_RING_NAMESIZE];

  if (!peer) return NULL;
  snprintf(ring_name, sizeof(ring_name), "ut_txv_peer_ring_%u", test_idx++);
  peer->ring[MTL_SESSION_PORT_P] = ut_ring_create(ring_name, 32);
  if (!peer->ring[MTL_SESSION_PORT_P]) {
    free(peer);
    return NULL;
  }
  peer->impl = &ctx->impl;
  peer->mgr = &ctx->mgr;
  peer->idx = idx;
  peer->active = active;
  peer->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  peer->ops.type = ST20_TYPE_FRAME_LEVEL;
  peer->ops.num_port = 1;
  tv_init_stamp_all(peer);
  peer->ops.get_next_frame = ut_txv_peer_get_next_frame;
  peer->ops.priv = ctx;
  peer->fps_tm = ctx->session.fps_tm;
  peer->pacing.frame_time = ctx->session.pacing.frame_time;
  return peer;
}

static void ut_txv_peer_free(struct st_tx_video_session_impl* peer) {
  if (!peer) return;
  rte_ring_free(peer->ring[MTL_SESSION_PORT_P]);
  free(peer);
}

int ut_txv_run_tasklet_slots(ut_txv_ctx* ctx, enum ut_txv_work work,
                             const enum ut_txv_slot* slots, int nb_slots) {
  struct st_tx_video_sessions_mgr* mgr = &ctx->mgr;
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frame = {0};
  uint8_t frame_data[UT_TXV_FRAME_SIZE] = {0};
  int ret = -1;

  if (nb_slots > ST_SCH_MAX_TX_VIDEO_SESSIONS) return -1;
  if (work == UT_TXV_WORK_ST22) {
    if (ut_txv_st22_frame_setup(ctx, &frame, ST10_TIMESTAMP_FMT_TAI, 0) < 0) goto out;
  } else {
    if (ut_txv_tx_path_init(ctx) < 0) goto out;
    if (work == UT_TXV_WORK_RTP) {
      if (ut_txv_rtp_setup(ctx, false, true) < 0) goto out;
    } else {
      /* two packets, so the one built leaves the frame unfinished */
      ut_txv_frame_setup(ctx, &frame, frame_data, 2);
      ctx->app_busy = (work == UT_TXV_WORK_NONE);
    }
  }

  mgr->sessions[0] = NULL;
  for (int i = 0; i < nb_slots; i++) {
    rte_spinlock_init(&mgr->mutex[i]);
    if (slots[i] == UT_TXV_SLOT_SELF) {
      s->idx = i;
      mgr->sessions[i] = s;
    } else if (slots[i] != UT_TXV_SLOT_EMPTY) {
      mgr->sessions[i] = ut_txv_peer_create(ctx, i, slots[i] == UT_TXV_SLOT_IDLE);
      if (!mgr->sessions[i]) goto out;
    }
  }
  mgr->max_idx = nb_slots;
  ctx->peer_get_next_frame_calls = 0;
  ret = ut_txv_tasklet_handler(mgr);

out:
  for (int i = 0; i < nb_slots; i++) {
    if (mgr->sessions[i] != s) ut_txv_peer_free(mgr->sessions[i]);
    mgr->sessions[i] = NULL;
  }
  s->idx = 0;
  mgr->sessions[0] = s;
  mgr->max_idx = 1;
  ctx->app_busy = false;
  if (work == UT_TXV_WORK_ST22) {
    ut_txv_st22_frame_teardown(ctx);
  } else {
    ut_txv_rtp_teardown(ctx);
    ut_txv_tx_path_uinit(ctx);
    s->st20_frames = NULL;
  }
  return ret;
}

int ut_txv_zc_setup(ut_txv_ctx* ctx, bool tx_reclaim, int num_port) {
  struct st_tx_video_session_impl* s = &ctx->session;

  if (ut_txv_tx_path_init(ctx) < 0) return -ENOMEM;
  ut_txv_frame_setup(ctx, &ctx->zc_frames[0], ctx->zc_data[0], 1);
  s->reclaim.enabled = tx_reclaim;
  /* the R leg reclaims too; frames are built on the P leg alone */
  s->ops.num_port = num_port;
  for (int p = 0; p < num_port; p++) {
    s->queue[p] = &ctx->zc_queues[p];
    s->port_maps[p] = (enum mtl_port)p;
    s->last_burst_succ_time_tsc[p] = ctx->mock_tsc_ns;
  }
  s->tx_hang_detect_time_thresh = UINT64_MAX;
  for (int i = 1; i < UT_TXV_ZC_FRAMES; i++) {
    ctx->zc_frames[i].addr = ctx->zc_data[i];
    ctx->zc_frames[i].idx = i;
    ctx->zc_frames[i].priv = s;
  }
  s->st20_frames_cnt = UT_TXV_ZC_FRAMES;
  ctx->get_next_frame_calls = 0;
  ctx->notify_frame_done_calls = 0;
  return 0;
}

void ut_txv_zc_teardown(ut_txv_ctx* ctx) {
  ut_txv_tx_path_uinit(ctx);
  ctx->session.st20_frames = NULL;
  for (int p = 0; p < MTL_SESSION_PORT_MAX; p++) ctx->session.queue[p] = NULL;
}

void ut_txv_zc_set_nic_refs(ut_txv_ctx* ctx, int frame, int refs) {
  rte_atomic32_set(&ctx->zc_frames[frame].refcnt, refs);
}

void ut_txv_zc_set_link_held(ut_txv_ctx* ctx, int frame) {
  ctx->zc_frames[frame].link_held = true;
}

void ut_txv_zc_nic_sent(ut_txv_ctx* ctx, int frame) {
  ctx->nic_sent_frames |= 1u << frame;
}

void ut_txv_zc_set_app(ut_txv_ctx* ctx, int frame, bool busy) {
  ctx->app_frame_idx = frame;
  ctx->app_busy = busy;
}

void ut_txv_zc_set_last_built(ut_txv_ctx* ctx, int frame) {
  ctx->session.st20_frame_idx = frame;
}

bool ut_txv_zc_frames_out(ut_txv_ctx* ctx) {
  ut_txv_reclaim_ctx = ctx;
  bool out = tv_frames_out(&ctx->impl, &ctx->session);
  ut_txv_reclaim_ctx = NULL;
  return out;
}

void ut_txv_zc_run(ut_txv_ctx* ctx) {
  ut_txv_reclaim_ctx = ctx;
  ut_txv_tasklet_handler(&ctx->mgr);
  ut_txv_reclaim_ctx = NULL;
}

int ut_txv_zc_reclaim_calls(const ut_txv_ctx* ctx) {
  return ctx->reclaim_calls;
}

int ut_txv_zc_leg_reclaims(const ut_txv_ctx* ctx, int leg) {
  return ctx->leg_reclaims[leg];
}

void ut_txv_zc_set_hang_ns(ut_txv_ctx* ctx, uint64_t hang_ns) {
  ctx->session.tx_hang_detect_time_thresh = hang_ns;
}

void ut_txv_zc_leg_burst_now(ut_txv_ctx* ctx, int leg) {
  ctx->session.last_burst_succ_time_tsc[leg] = ctx->mock_tsc_ns;
}

void ut_txv_set_link_down(ut_txv_ctx* ctx, int port, bool down) {
  rte_atomic32_set(&ctx->impl.inf[port].link_down, down);
}

void ut_txv_set_rtcp_legs(ut_txv_ctx* ctx) {
  ut_txv_rtcp_reset_counts = ctx->rtcp_resets;
  for (int i = 0; i < ctx->session.ops.num_port; i++)
    ctx->session.rtcp_tx[i] = (struct mt_rtcp_tx*)&ctx->rtcp_resets[i];
}

int ut_txv_rtcp_resets(const ut_txv_ctx* ctx, int leg) {
  return ctx->rtcp_resets[leg];
}

void ut_txv_link_resync(ut_txv_ctx* ctx) {
  tv_link_resync(&ctx->impl, &ctx->session);
}

bool ut_txv_zc_take_recovery(ut_txv_ctx* ctx, int leg) {
  bool pending = ctx->session.tx_queue_recovery_pending[leg];
  ctx->session.tx_queue_recovery_pending[leg] = false;
  return pending;
}

void ut_txv_zc_set_next_frame_due(ut_txv_ctx* ctx, uint64_t tsc_ns) {
  ctx->session.pacing.tsc_time_frame_start = tsc_ns;
}

unsigned int ut_txv_zc_built_pkts(const ut_txv_ctx* ctx) {
  return rte_ring_count(ctx->session.ring[MTL_SESSION_PORT_P]);
}

uint64_t ut_txv_reclaim_interval_ns(void) {
  return ST_TX_VIDEO_RECLAIM_NS;
}

int ut_txv_peer_get_next_frame_calls(const ut_txv_ctx* ctx) {
  return ctx->peer_get_next_frame_calls;
}

static void ut_txv_lock_probe_record(struct ut_txv_ctx* ctx) {
  ctx->lock_probe_runs++;
  ctx->lock_probe_locked = rte_spinlock_is_locked(&ctx->mgr.mutex[0]);
  ctx->lock_probe_slot = atomic_load(&ctx->mgr.dp_slot.idx);
}

static int ut_txv_lock_probe_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                            struct st20_tx_frame_meta* meta) {
  *next_frame_idx = 0;
  (void)meta;
  ut_txv_lock_probe_record(priv);
  return -EBUSY;
}

static int ut_txv_lock_probe_pacing(struct mtl_main_impl* impl,
                                    struct st_tx_video_session_impl* s,
                                    enum mtl_session_port s_port) {
  (void)impl;
  (void)s_port;
  ut_txv_lock_probe_record(s->ops.priv);
  return MTL_TASKLET_ALL_DONE;
}

int ut_txv_run_tasklet_lock_probe(ut_txv_ctx* ctx, enum ut_txv_tasklet tasklet,
                                  bool hold_lock, bool* locked_in_run,
                                  bool* locked_after) {
  struct st_tx_video_sessions_mgr* mgr = &ctx->mgr;
  struct st_video_transmitter_impl trs = {.parent = &ctx->impl, .mgr = mgr};
  struct st_tx_video_session_impl* peer = ut_txv_peer_create(ctx, 0, true);

  if (!peer) return -ENOMEM;
  peer->ops.get_next_frame = ut_txv_lock_probe_get_next_frame;
  peer->queue[MTL_SESSION_PORT_P] = &ctx->zc_queues[MTL_SESSION_PORT_P];
  peer->pacing_burst[MTL_SESSION_PORT_P] = ut_txv_lock_probe_pacing;
  mgr->sessions[0] = peer;
  ctx->lock_probe_runs = 0;
  ctx->lock_probe_locked = false;
  ctx->lock_probe_slot = -2;
  if (hold_lock) rte_spinlock_lock(&mgr->mutex[0]);

  if (tasklet == UT_TXV_TASKLET_BUILDER)
    ut_txv_tasklet_handler(mgr);
  else
    video_trs_tasklet_handler(&trs);

  *locked_in_run = ctx->lock_probe_locked;
  *locked_after = rte_spinlock_is_locked(&mgr->mutex[0]);
  if (*locked_after) rte_spinlock_unlock(&mgr->mutex[0]);
  mgr->sessions[0] = &ctx->session;
  ut_txv_peer_free(peer);
  return ctx->lock_probe_runs;
}

struct ut_txv_fake_sch {
  struct mtl_sch_impl* sch;
  rte_spinlock_t* lock;
  uint64_t token; /* qs_token before the call */
  atomic_bool stop;
  int waits;
  int unlocked_waits; /* begun without the session lock held */
  /* when set, the first wait finds the session migrated there meanwhile */
  struct ut_txv_ctx* migrate_ctx;
  struct st_tx_video_sessions_mgr* migrate_to;
};

#define UT_TXV_MIGRATED_IDX (3)

/* What tx_video_migrate_to() does to the session, onto slot 3 of to. */
static void ut_txv_migrate(struct ut_txv_ctx* ctx, struct st_tx_video_sessions_mgr* to) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->mgr->sessions[s->idx] = NULL;
  st_tx_video_session_migrate(to, s, UT_TXV_MIGRATED_IDX);
  to->sessions[UT_TXV_MIGRATED_IDX] = s;
  to->max_idx = UT_TXV_MIGRATED_IDX + 1;
}

/* A scheduler in a pass, which ends the pass once a wait on it began. */
static void* ut_txv_fake_sch_thread(void* arg) {
  struct ut_txv_fake_sch* f = arg;
  uint64_t seen = f->token;

  while (!atomic_load(&f->stop)) {
    uint64_t token = atomic_load(&f->sch->qs_token);
    if (token == seen) {
      rte_pause();
      continue;
    }
    f->waits += (int)(token - seen);
    if (!rte_spinlock_is_locked(f->lock)) f->unlocked_waits++;
    if (f->migrate_to) ut_txv_migrate(f->migrate_ctx, f->migrate_to);
    f->migrate_to = NULL;
    seen = token;
    atomic_store(&f->sch->qs_seen, token);
  }
  return NULL;
}

static st20_tx_handle ut_txv_session_handle(struct ut_txv_ctx* ctx,
                                            struct st_tx_video_session_impl* s) {
  ctx->handle.parent = &ctx->impl;
  ctx->handle.type = MT_HANDLE_TX_VIDEO;
  ctx->handle.impl = s;
  ctx->handle.sch = mt_sch_instance(&ctx->impl, 0);
  return &ctx->handle;
}

/* The stats, update and free calls act on s, the gets on mgr's slot idx. */
static int ut_txv_control_call_on(struct ut_txv_ctx* ctx,
                                  struct st_tx_video_session_impl* s,
                                  struct st_tx_video_sessions_mgr* mgr, int idx,
                                  enum ut_txv_control call) {
  struct st_tx_dest_info dst = {.dip_addr[MTL_SESSION_PORT_P] = {239, 0, 0, 1}};
  int ret;

  ut_txv_session_handle(ctx, s);
  ctx->handle.sch->tx_video_mgr.parent =
      &ctx->impl; /* a free past its guard updates it */
  /* as ut_txv_update_dst(): the source MAC then comes from inf->k_mac_addr */
  ctx->impl.inf[MTL_PORT_P].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
  s->ops.num_port = 1;
  s->ops.flags |= ST20_TX_FLAG_USER_P_MAC;

  switch (call) {
    case UT_TXV_GET:
      ret = tx_video_session_get(mgr, idx) ? 0 : -EIO;
      break;
    case UT_TXV_GET_TIMEOUT:
      ret = tx_video_session_get_timeout(mgr, idx, US_PER_S) ? 0 : -EIO;
      break;
    case UT_TXV_GET_EMPTY:
      ret = tx_video_session_get_empty(mgr, idx) ? 0 : -EIO;
      break;
    case UT_TXV_STATS_GET:
      return st20_tx_get_session_stats(&ctx->handle, &ctx->control_stats);
    case UT_TXV_STATS_RESET:
      return st20_tx_reset_session_stats(&ctx->handle);
    case UT_TXV_UPDATE_DST:
      return st20_tx_update_destination(&ctx->handle, &dst);
    default: {
      /* rte memory, as a free that passes its guard releases the handle */
      struct st_tx_video_session_handle_impl* h =
          mt_rte_zmalloc_socket(sizeof(*h), SOCKET_ID_ANY);
      if (!h) return -ENOMEM;
      h->parent = &ctx->impl;
      h->type = MT_HANDLE_TX_VIDEO;
      h->impl = s;
      h->sch = ctx->handle.sch;
      ret = st20_tx_free(h);
      if (ret) mt_rte_free(h);
      return ret;
    }
  }
  if (!ret) tx_video_session_put(mgr, idx);
  return ret;
}

static int ut_txv_control_call(struct ut_txv_ctx* ctx,
                               struct st_tx_video_sessions_mgr* mgr, int idx,
                               enum ut_txv_control call) {
  return ut_txv_control_call_on(ctx, &ctx->session, mgr, idx, call);
}

static int ut_txv_run_on_fake_sch(struct ut_txv_ctx* ctx,
                                  struct st_tx_video_sessions_mgr* mgr, int idx,
                                  enum ut_txv_control call, bool* locked_at_wait,
                                  struct st_tx_video_sessions_mgr* migrate_to) {
  struct mtl_sch_impl* sch = mt_sch_instance(mgr->parent, mgr->idx);
  struct ut_txv_fake_sch f = {
      .sch = sch, .lock = &mgr->mutex[idx], .migrate_ctx = ctx, .migrate_to = migrate_to};
  pthread_t thread;

  f.token = atomic_load(&sch->qs_token);
  atomic_store(&sch->qs_seen, f.token);
  atomic_store(&mgr->dp_slot.idx, idx); /* its pass is on the slot */
  int ret = -pthread_create(&thread, NULL, ut_txv_fake_sch_thread, &f);
  if (!ret) {
    ret = ut_txv_control_call(ctx, mgr, idx, call);
    atomic_store(&f.stop, true);
    pthread_join(thread, NULL);
  }
  atomic_store(&mgr->dp_slot.idx, -1);
  atomic_store(&sch->qs_seen, UINT64_MAX);
  *locked_at_wait = !f.unlocked_waits;
  return ret < 0 ? ret : f.waits;
}

int ut_txv_run_control(ut_txv_ctx* ctx, enum ut_txv_control call, bool* locked_at_wait) {
  int idx = call == UT_TXV_GET_EMPTY ? 1 : 0;

  rte_spinlock_init(&ctx->mgr.mutex[idx]);
  return ut_txv_run_on_fake_sch(ctx, &ctx->mgr, idx, call, locked_at_wait, NULL);
}

/* A manager of scheduler 1, offline, for the session to migrate into. */
static struct st_tx_video_sessions_mgr* ut_txv_migration_target(struct ut_txv_ctx* ctx) {
  struct st_tx_video_sessions_mgr* to = calloc(1, sizeof(*to));
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 1);

  if (!to) return NULL;
  sch->parent = &ctx->impl;
  sch->qs_seen = UINT64_MAX;
  to->parent = &ctx->impl;
  to->idx = 1;
  mt_sch_dp_slot_init(&to->dp_slot);
  rte_spinlock_init(&to->mutex[UT_TXV_MIGRATED_IDX]);
  return to;
}

static void ut_txv_migration_undo(struct ut_txv_ctx* ctx,
                                  struct st_tx_video_sessions_mgr* to) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->mgr = &ctx->mgr;
  s->idx = 0;
  ctx->mgr.sessions[0] = s;
  free(to);
}

int ut_txv_run_control_after_migration(ut_txv_ctx* ctx, enum ut_txv_control call,
                                       bool* locked_at_wait) {
  struct st_tx_video_sessions_mgr* to = ut_txv_migration_target(ctx);
  if (!to) return -ENOMEM;

  ut_txv_migrate(ctx, to);
  int ret =
      ut_txv_run_on_fake_sch(ctx, to, UT_TXV_MIGRATED_IDX, call, locked_at_wait, NULL);
  ut_txv_migration_undo(ctx, to);
  return ret;
}

int ut_txv_run_control_racing_migration(ut_txv_ctx* ctx, enum ut_txv_control call) {
  struct st_tx_video_sessions_mgr* to = ut_txv_migration_target(ctx);
  bool locked_at_wait;
  if (!to) return -ENOMEM;

  rte_spinlock_init(&ctx->mgr.mutex[0]);
  int ret = ut_txv_run_on_fake_sch(ctx, &ctx->mgr, 0, call, &locked_at_wait, to);
  ut_txv_migration_undo(ctx, to);
  return ret < 0 ? ret : 0;
}

struct ut_txv_migrator {
  struct ut_txv_ctx* ctx;
  struct st_tx_video_sessions_mgr* to;
  atomic_bool locked;
  atomic_bool reader_started;
};

/* As tx_video_migrate_to(): moves the session while it holds the old slot. */
static void* ut_txv_migrator_thread(void* arg) {
  struct ut_txv_migrator* m = arg;
  rte_spinlock_t* old_lock = &m->ctx->mgr.mutex[0];
  uint64_t deadline = rte_get_tsc_cycles() + rte_get_tsc_hz();

  rte_spinlock_lock(old_lock);
  atomic_store(&m->locked, true);
  while (!atomic_load(&m->reader_started) && rte_get_tsc_cycles() < deadline) rte_pause();
  /* time for the reader to block on the old slot; a later one reads the new slot */
  rte_delay_us_block(1000);
  ut_txv_migrate(m->ctx, m->to);
  rte_spinlock_unlock(old_lock);
  return NULL;
}

int ut_txv_run_control_blocked_by_migration(ut_txv_ctx* ctx, enum ut_txv_control call) {
  struct ut_txv_migrator m = {.ctx = ctx, .to = ut_txv_migration_target(ctx)};
  pthread_t thread;
  if (!m.to) return -ENOMEM;

  rte_spinlock_init(&ctx->mgr.mutex[0]);
  int ret = -pthread_create(&thread, NULL, ut_txv_migrator_thread, &m);
  if (!ret) {
    while (!atomic_load(&m.locked)) rte_pause();
    atomic_store(&m.reader_started, true);
    ret = ut_txv_control_call(ctx, &ctx->mgr, 0, call);
    pthread_join(thread, NULL);
  }
  ut_txv_migration_undo(ctx, m.to);
  return ret;
}

struct ut_txv_writer {
  struct st_tx_video_sessions_mgr* mgr;
};

static void* ut_txv_writer_thread(void* arg) {
  struct ut_txv_writer* w = arg;

  if (tx_video_session_get(w->mgr, 0)) tx_video_session_put(w->mgr, 0);
  return NULL;
}

struct ut_txv_watchdog {
  struct mtl_sch_impl* sch;
  atomic_bool done;
  atomic_bool fired;
};

/* Ends a wait that has no timeout after 1 s, so the case fails instead of hanging. */
static void* ut_txv_watchdog_thread(void* arg) {
  struct ut_txv_watchdog* w = arg;
  uint64_t end = rte_get_tsc_cycles() + rte_get_tsc_hz();

  while (!atomic_load(&w->done) && rte_get_tsc_cycles() < end) rte_pause();
  if (!atomic_load(&w->done)) {
    atomic_store(&w->fired, true);
    atomic_store(&w->sch->qs_seen, UINT64_MAX);
  }
  return NULL;
}

int ut_txv_run_control_in_callback(ut_txv_ctx* ctx, enum ut_txv_control call, bool held) {
  struct st_tx_video_sessions_mgr* mgr = &ctx->mgr;
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0);
  struct ut_txv_writer writer = {.mgr = mgr};
  struct ut_txv_watchdog w = {.sch = sch};
  pthread_t writer_thread, watchdog_thread;
  int ret = 0;

  sch->t_pid = rte_gettid(); /* the caller plays the scheduler thread, mid-pass */
  uint64_t token = atomic_load(&sch->qs_token);
  atomic_store(&sch->qs_seen, token);
  atomic_store(&mgr->dp_slot.idx, 0); /* its pass is in the session's callback */
  if (held) {
    ret = -pthread_create(&writer_thread, NULL, ut_txv_writer_thread, &writer);
    if (ret) goto out;
    /* the writer holds the lock once it waits for the pass */
    uint64_t deadline = rte_get_tsc_cycles() + rte_get_tsc_hz();
    while (atomic_load(&sch->qs_token) == token && rte_get_tsc_cycles() < deadline)
      rte_pause();
    if (atomic_load(&sch->qs_token) == token) ret = -ETIMEDOUT;
  }

  if (!ret) ret = -pthread_create(&watchdog_thread, NULL, ut_txv_watchdog_thread, &w);
  if (!ret) {
    ret = ut_txv_control_call(ctx, mgr, 0, call);
    atomic_store(&w.done, true);
    pthread_join(watchdog_thread, NULL);
    if (atomic_load(&w.fired)) ret = -ETIMEDOUT;
  }
  atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token)); /* the pass ends */
  if (held) pthread_join(writer_thread, NULL);
out:
  sch->t_pid = 0;
  atomic_store(&mgr->dp_slot.idx, -1);
  atomic_store(&sch->qs_seen, UINT64_MAX);
  return ret;
}

bool ut_txv_get_timeout_on_endless_pass(ut_txv_ctx* ctx, int timeout_us,
                                        bool* locked_after) {
  struct st_tx_video_sessions_mgr* mgr = &ctx->mgr;
  struct ut_txv_watchdog w = {.sch = mt_sch_instance(&ctx->impl, 0)};
  pthread_t thread;
  bool got = true;

  atomic_store(&w.sch->qs_seen, atomic_load(&w.sch->qs_token));
  atomic_store(&mgr->dp_slot.idx, 0); /* the endless pass is on the session */
  if (!pthread_create(&thread, NULL, ut_txv_watchdog_thread, &w)) {
    got = tx_video_session_get_timeout(mgr, 0, timeout_us) != NULL;
    atomic_store(&w.done, true);
    pthread_join(thread, NULL);
  }
  atomic_store(&mgr->dp_slot.idx, -1);
  *locked_after = rte_spinlock_is_locked(&mgr->mutex[0]);
  if (*locked_after) tx_video_session_put(mgr, 0);
  atomic_store(&w.sch->qs_seen, UINT64_MAX);
  return got;
}

struct ut_txv_app_mutex_deadlock {
  struct ut_txv_ctx* ctx;
  pthread_mutex_t app_mutex;
  int timeout_ms;
  atomic_bool callback_entered;
  atomic_bool call_done;
  atomic_bool watchdog_fired;
};

static int ut_txv_app_mutex_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                           struct st20_tx_frame_meta* meta) {
  struct ut_txv_app_mutex_deadlock* d = priv;
  *next_frame_idx = 0; /* unused: the callback returns -EBUSY */
  (void)meta;

  atomic_store(&d->callback_entered, true);
  pthread_mutex_lock(&d->app_mutex);
  pthread_mutex_unlock(&d->app_mutex);
  return -EBUSY;
}

static void* ut_txv_app_mutex_scheduler(void* arg) {
  struct ut_txv_app_mutex_deadlock* d = arg;
  struct mtl_sch_impl* sch = mt_sch_instance(&d->ctx->impl, 0);

  ut_txv_tasklet_handler(&d->ctx->mgr);
  atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token));
  return NULL;
}

static void* ut_txv_app_mutex_watchdog(void* arg) {
  struct ut_txv_app_mutex_deadlock* d = arg;
  struct mtl_sch_impl* sch = mt_sch_instance(&d->ctx->impl, 0);
  uint64_t timeout_cycles = (uint64_t)d->timeout_ms * rte_get_tsc_hz() / 1000;
  uint64_t deadline = rte_get_tsc_cycles() + timeout_cycles;

  while (!atomic_load(&d->call_done) && rte_get_tsc_cycles() < deadline) rte_pause();
  if (!atomic_load(&d->call_done)) {
    atomic_store(&d->watchdog_fired, true);
    atomic_store(&sch->qs_seen, UINT64_MAX);
  }
  return NULL;
}

static bool ut_txv_peer_callback_cycle_completes(ut_txv_ctx* ctx,
                                                 enum ut_txv_control call,
                                                 int timeout_ms) {
  struct st_tx_video_sessions_mgr* mgr = &ctx->mgr;
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0);
  struct ut_txv_app_mutex_deadlock d = {.ctx = ctx, .timeout_ms = timeout_ms};
  struct st_tx_video_session_impl* peer = ut_txv_peer_create(ctx, 1, true);
  pthread_t scheduler_thread, watchdog_thread;
  bool scheduler_started = false, watchdog_started = false;
  bool active = ctx->session.active;
  int ret = 0;

  if (!peer || timeout_ms <= 0) {
    ut_txv_peer_free(peer);
    return false;
  }
  peer->ops.get_next_frame = ut_txv_app_mutex_get_next_frame;
  peer->ops.priv = &d;
  rte_spinlock_init(&mgr->mutex[1]);
  rte_spinlock_init(&mgr->mutex[2]);
  mgr->sessions[1] = peer;
  mgr->max_idx = 2;
  ctx->session.active = false;
  pthread_mutex_init(&d.app_mutex, NULL);
  pthread_mutex_lock(&d.app_mutex);
  atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token));

  ret = pthread_create(&scheduler_thread, NULL, ut_txv_app_mutex_scheduler, &d);
  scheduler_started = !ret;
  uint64_t deadline =
      rte_get_tsc_cycles() + (uint64_t)timeout_ms * rte_get_tsc_hz() / 1000;
  while (scheduler_started && !atomic_load(&d.callback_entered) &&
         rte_get_tsc_cycles() < deadline)
    rte_pause();
  if (!atomic_load(&d.callback_entered)) ret = ETIMEDOUT;

  if (!ret) ret = pthread_create(&watchdog_thread, NULL, ut_txv_app_mutex_watchdog, &d);
  watchdog_started = !ret;
  /* GET_EMPTY needs an empty slot: the session is on 0, the peer on 1 */
  if (!ret) ret = ut_txv_control_call(ctx, mgr, call == UT_TXV_GET_EMPTY ? 2 : 0, call);
  atomic_store(&d.call_done, true);
  pthread_mutex_unlock(&d.app_mutex);

  if (watchdog_started) pthread_join(watchdog_thread, NULL);
  if (scheduler_started) pthread_join(scheduler_thread, NULL);
  pthread_mutex_destroy(&d.app_mutex);
  atomic_store(&sch->qs_seen, UINT64_MAX);
  ctx->session.active = active;
  mgr->sessions[1] = NULL;
  mgr->max_idx = 1;
  ut_txv_peer_free(peer);
  return !ret && !atomic_load(&d.watchdog_fired);
}

bool ut_txv_control_with_peer_callback_completes(ut_txv_ctx* ctx,
                                                 enum ut_txv_control call,
                                                 int timeout_ms) {
  return ut_txv_peer_callback_cycle_completes(ctx, call, timeout_ms);
}

struct ut_txv_cross_scheduler_deadlock;

struct ut_txv_cross_scheduler_callback {
  struct ut_txv_cross_scheduler_deadlock* deadlock;
  int scheduler;
};

struct ut_txv_cross_scheduler_deadlock {
  struct ut_txv_ctx* ctx;
  struct st_tx_video_sessions_mgr* mgr[2];
  struct ut_txv_cross_scheduler_callback callback[2];
  int timeout_ms;
  int call_ret[2];
  atomic_int callbacks_entered;
  atomic_bool abort;
  atomic_bool scheduler_done[2];
  atomic_bool watchdog_fired;
};

static int ut_txv_cross_scheduler_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                                 struct st20_tx_frame_meta* meta) {
  struct ut_txv_cross_scheduler_callback* callback = priv;
  struct ut_txv_cross_scheduler_deadlock* d = callback->deadlock;
  int scheduler = callback->scheduler;
  *next_frame_idx = 0; /* unused: the callback returns -EBUSY */
  (void)meta;

  atomic_fetch_add(&d->callbacks_entered, 1);
  while (atomic_load(&d->callbacks_entered) < 2 && !atomic_load(&d->abort)) rte_pause();
  if (!atomic_load(&d->abort)) {
    struct st_tx_video_sessions_mgr* target = d->mgr[1 - scheduler];
    d->call_ret[scheduler] = tx_video_session_get(target, 1) ? 0 : -EIO;
    if (!d->call_ret[scheduler]) tx_video_session_put(target, 1);
  }
  return -EBUSY;
}

static void* ut_txv_cross_scheduler_thread(void* arg) {
  struct ut_txv_cross_scheduler_callback* callback = arg;
  struct ut_txv_cross_scheduler_deadlock* d = callback->deadlock;
  int scheduler = callback->scheduler;
  struct mtl_sch_impl* sch = mt_sch_instance(&d->ctx->impl, scheduler);

  sch->t_pid = rte_gettid();
  ut_txv_tasklet_handler(d->mgr[scheduler]);
  atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token));
  atomic_store(&d->scheduler_done[scheduler], true);
  return NULL;
}

static void* ut_txv_cross_scheduler_watchdog(void* arg) {
  struct ut_txv_cross_scheduler_deadlock* d = arg;
  uint64_t timeout_cycles = (uint64_t)d->timeout_ms * rte_get_tsc_hz() / 1000;
  uint64_t deadline = rte_get_tsc_cycles() + timeout_cycles;

  while ((!atomic_load(&d->scheduler_done[0]) || !atomic_load(&d->scheduler_done[1])) &&
         rte_get_tsc_cycles() < deadline)
    rte_pause();
  if (!atomic_load(&d->scheduler_done[0]) || !atomic_load(&d->scheduler_done[1])) {
    atomic_store(&d->watchdog_fired, true);
    atomic_store(&d->abort, true);
    for (int i = 0; i < 2; i++)
      atomic_store(&mt_sch_instance(&d->ctx->impl, i)->qs_seen, UINT64_MAX);
  }
  return NULL;
}

bool ut_txv_cross_scheduler_gets_complete(ut_txv_ctx* ctx, int timeout_ms) {
  struct ut_txv_cross_scheduler_deadlock d = {.ctx = ctx, .timeout_ms = timeout_ms};
  struct st_tx_video_sessions_mgr second_mgr = {.parent = &ctx->impl, .idx = 1};
  struct st_tx_video_session_impl* sessions[2][2] = {{NULL}};
  pthread_t scheduler_thread[2], watchdog_thread;
  bool scheduler_started[2] = {false};
  bool watchdog_started = false;
  int ret = 0;

  if (timeout_ms <= 0) return false;
  mt_sch_dp_slot_init(&second_mgr.dp_slot);
  d.mgr[0] = &ctx->mgr;
  d.mgr[1] = &second_mgr;
  for (int scheduler = 0; scheduler < 2; scheduler++) {
    struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, scheduler);
    sch->parent = &ctx->impl;
    atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token));
    d.callback[scheduler].deadlock = &d;
    d.callback[scheduler].scheduler = scheduler;
    d.call_ret[scheduler] = -ECANCELED;
    for (int slot = 0; slot < 2; slot++) {
      rte_spinlock_init(&d.mgr[scheduler]->mutex[slot]);
      sessions[scheduler][slot] = ut_txv_peer_create(ctx, slot, true);
      if (!sessions[scheduler][slot]) ret = -ENOMEM;
      if (ret) break;
      sessions[scheduler][slot]->mgr = d.mgr[scheduler];
      sessions[scheduler][slot]->idx = slot;
      d.mgr[scheduler]->sessions[slot] = sessions[scheduler][slot];
    }
    d.mgr[scheduler]->max_idx = 2;
    if (ret) break;
    sessions[scheduler][0]->ops.get_next_frame = ut_txv_cross_scheduler_get_next_frame;
    sessions[scheduler][0]->ops.priv = &d.callback[scheduler];
  }

  ctx->mgr.sessions[0] = sessions[0][0];
  if (!ret)
    ret = pthread_create(&watchdog_thread, NULL, ut_txv_cross_scheduler_watchdog, &d);
  watchdog_started = !ret;
  for (int i = 0; i < 2 && !ret; i++) {
    ret = pthread_create(&scheduler_thread[i], NULL, ut_txv_cross_scheduler_thread,
                         &d.callback[i]);
    scheduler_started[i] = !ret;
  }
  if (ret) atomic_store(&d.abort, true);

  for (int i = 0; i < 2; i++)
    if (scheduler_started[i]) pthread_join(scheduler_thread[i], NULL);
  if (watchdog_started) pthread_join(watchdog_thread, NULL);
  for (int scheduler = 0; scheduler < 2; scheduler++) {
    struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, scheduler);
    sch->t_pid = 0;
    atomic_store(&sch->qs_seen, UINT64_MAX);
    for (int slot = 0; slot < 2; slot++) {
      d.mgr[scheduler]->sessions[slot] = NULL;
      ut_txv_peer_free(sessions[scheduler][slot]);
    }
  }
  ctx->mgr.sessions[0] = &ctx->session;
  ctx->mgr.max_idx = 1;
  return !ret && !atomic_load(&d.watchdog_fired) && !d.call_ret[0] && !d.call_ret[1];
}

struct ut_txv_migration_deadlock {
  struct ut_txv_ctx* ctx;
  struct mtl_sch_impl* source_sch;
  struct mtl_sch_impl* destination_sch;
  int timeout_ms;
  int call_ret;
  int main_cpu;
  atomic_bool callback_entered;
  atomic_bool abort;
  atomic_bool migration_done;
  atomic_bool watchdog_fired;
};

static int ut_txv_migration_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                           struct st20_tx_frame_meta* meta) {
  struct ut_txv_migration_deadlock* d = priv;
  struct st_tx_video_sessions_mgr* source_mgr = &d->source_sch->tx_video_mgr;
  *next_frame_idx = 0; /* unused: the callback returns -EBUSY */
  (void)meta;

  atomic_store(&d->callback_entered, true);
  while (!rte_spinlock_is_locked(&source_mgr->mutex[0]) && !atomic_load(&d->abort))
    rte_pause();
  if (!atomic_load(&d->abort)) {
    /* the migration empties the slot before its put lets this get through */
    struct st_tx_video_session_impl* s = tx_video_session_get(source_mgr, 0);
    if (s) tx_video_session_put(source_mgr, 0);
    d->call_ret = s ? -EEXIST : 0;
  }
  return -EBUSY;
}

/* Off the caller's CPU, which the EAL pinned every thread to: on it the callback could
 * not run while the migration spins, holding the source slot. */
static void ut_txv_migration_leave_cpu(int cpu) {
  int cpus[CPU_SETSIZE];
  int n = ut_cpus_allowed(cpus, CPU_SETSIZE);
  cpu_set_t set;

  CPU_ZERO(&set);
  for (int i = 0; i < n; i++)
    if (cpus[i] != cpu) CPU_SET(cpus[i], &set);
  if (CPU_COUNT(&set)) pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}

static void* ut_txv_migration_destination_scheduler(void* arg) {
  struct ut_txv_migration_deadlock* d = arg;
  struct mtl_sch_impl* sch = d->destination_sch;

  ut_txv_migration_leave_cpu(d->main_cpu);
  sch->t_pid = rte_gettid();
  ut_txv_tasklet_handler(&sch->tx_video_mgr);
  atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token));
  return NULL;
}

static void* ut_txv_migration_watchdog(void* arg) {
  struct ut_txv_migration_deadlock* d = arg;
  uint64_t timeout_cycles = (uint64_t)d->timeout_ms * rte_get_tsc_hz() / 1000;
  uint64_t deadline = rte_get_tsc_cycles() + timeout_cycles;

  while (!atomic_load(&d->migration_done) && rte_get_tsc_cycles() < deadline) rte_pause();
  if (!atomic_load(&d->migration_done)) {
    atomic_store(&d->watchdog_fired, true);
    atomic_store(&d->abort, true);
    atomic_store(&d->destination_sch->qs_seen, UINT64_MAX);
  }
  return NULL;
}

/* 1 if it completed with the callback's get in it, 0 if not, -1 if the callback missed
 * the migration */
static int ut_txv_migration_attempt(ut_txv_ctx* ctx, int timeout_ms) {
  struct mtl_sch_impl* source_sch = mt_sch_instance(&ctx->impl, 0);
  struct mtl_sch_impl* destination_sch = mt_sch_instance(&ctx->impl, 1);
  struct st_tx_video_sessions_mgr* source_mgr = &source_sch->tx_video_mgr;
  struct st_tx_video_sessions_mgr* destination_mgr = &destination_sch->tx_video_mgr;
  struct st_tx_video_session_impl* callback_session = ut_txv_peer_create(ctx, 1, true);
  struct st_tx_video_session_handle_impl* old_handle = ctx->session.st20_handle;
  bool old_active = ctx->session.active;
  struct ut_txv_migration_deadlock d = {
      .ctx = ctx,
      .source_sch = source_sch,
      .destination_sch = destination_sch,
      .timeout_ms = timeout_ms,
      .call_ret = -ECANCELED,
      .main_cpu = sched_getcpu(),
  };
  pthread_t scheduler_thread, watchdog_thread;
  bool scheduler_started = false, watchdog_started = false;
  int ret = 0;

  if (!callback_session || timeout_ms <= 0) {
    ut_txv_peer_free(callback_session);
    return 0;
  }
  source_sch->parent = &ctx->impl;
  destination_sch->parent = &ctx->impl;
  source_mgr->parent = &ctx->impl;
  source_mgr->idx = 0;
  destination_mgr->parent = &ctx->impl;
  destination_mgr->idx = 1;
  mt_pthread_mutex_init(&source_sch->tx_video_mgr_mutex, NULL);
  mt_pthread_mutex_init(&destination_sch->tx_video_mgr_mutex, NULL);
  rte_spinlock_init(&source_mgr->mutex[0]);
  rte_spinlock_init(&destination_mgr->mutex[0]);
  rte_spinlock_init(&destination_mgr->mutex[1]);
  source_mgr->sessions[0] = &ctx->session;
  source_mgr->max_idx = 1;
  destination_mgr->sessions[0] = NULL;
  destination_mgr->sessions[1] = callback_session;
  destination_mgr->max_idx = 2;
  ctx->session.mgr = source_mgr;
  ctx->session.idx = 0;
  ctx->session.active = false;
  ctx->session.st20_handle = &ctx->handle;
  callback_session->mgr = destination_mgr;
  callback_session->ops.get_next_frame = ut_txv_migration_get_next_frame;
  callback_session->ops.priv = &d;
  atomic_store(&source_sch->qs_seen, UINT64_MAX);
  atomic_store(&destination_sch->qs_seen, atomic_load(&destination_sch->qs_token));

  ret =
      pthread_create(&scheduler_thread, NULL, ut_txv_migration_destination_scheduler, &d);
  scheduler_started = !ret;
  uint64_t deadline =
      rte_get_tsc_cycles() + (uint64_t)timeout_ms * rte_get_tsc_hz() / 1000;
  while (scheduler_started && !atomic_load(&d.callback_entered) &&
         rte_get_tsc_cycles() < deadline)
    rte_pause();
  if (!atomic_load(&d.callback_entered)) ret = ETIMEDOUT;
  if (!ret) ret = pthread_create(&watchdog_thread, NULL, ut_txv_migration_watchdog, &d);
  watchdog_started = !ret;
  if (!ret)
    ret = tx_video_migrate_to(&ctx->session, 0, ctx->handle.quota_mbs, source_sch,
                              destination_sch);
  atomic_store(&d.migration_done, true);
  atomic_store(&d.abort, true);

  if (watchdog_started) pthread_join(watchdog_thread, NULL);
  if (scheduler_started) pthread_join(scheduler_thread, NULL);
  source_sch->t_pid = 0;
  destination_sch->t_pid = 0;
  atomic_store(&source_sch->qs_seen, UINT64_MAX);
  atomic_store(&destination_sch->qs_seen, UINT64_MAX);
  source_mgr->sessions[0] = NULL;
  destination_mgr->sessions[0] = NULL;
  destination_mgr->sessions[1] = NULL;
  ctx->session.mgr = &ctx->mgr;
  ctx->session.idx = 0;
  ctx->session.active = old_active;
  ctx->session.st20_handle = old_handle;
  ctx->mgr.sessions[0] = &ctx->session;
  mt_pthread_mutex_destroy(&source_sch->tx_video_mgr_mutex);
  mt_pthread_mutex_destroy(&destination_sch->tx_video_mgr_mutex);
  ut_txv_peer_free(callback_session);
  if (ret || atomic_load(&d.watchdog_fired)) return 0;
  if (d.call_ret == -ECANCELED) return -1;
  return !d.call_ret;
}

bool ut_txv_migration_with_destination_callback_completes(ut_txv_ctx* ctx,
                                                          int timeout_ms) {
  int ret = -1;

  for (int i = 0; i < 5 && ret < 0; i++) ret = ut_txv_migration_attempt(ctx, timeout_ms);
  return ret > 0;
}

int ut_txv_run_transmitter_boundary(ut_txv_ctx* ctx, enum ut_txv_pacing_way way,
                                    uint64_t delta_ns, int* bursts_before_target,
                                    int* bursts_at_target) {
  static unsigned int test_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mbuf* packet = NULL;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  char ring_name[RTE_RING_NAMESIZE];
  const uint64_t now = NS_PER_MS / 2;
  int ret = -1;

  snprintf(pool_name, sizeof(pool_name), "ut_txv_trs_pool_%u", test_idx);
  snprintf(ring_name, sizeof(ring_name), "ut_txv_trs_ring_%u", test_idx++);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] =
      rte_pktmbuf_pool_create(pool_name, 32, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
  s->ring[MTL_SESSION_PORT_P] = ut_ring_create(ring_name, 32);
  if (!s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] || !s->ring[MTL_SESSION_PORT_P]) goto out;
  packet = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  if (!packet) goto out;
  packet->pkt_len = 64;
  st_tx_mbuf_set_idx(packet, 0);
  st_tx_mbuf_set_tsc(packet, now + delta_ns);
  st_tx_mbuf_set_ptp(packet, now + delta_ns);
  if (rte_ring_sp_enqueue(s->ring[MTL_SESSION_PORT_P], packet) < 0) goto out;
  packet = NULL;

  s->bulk = 1;
  s->ops.num_port = 1;
  s->queue[MTL_SESSION_PORT_P] = (struct mt_txq_entry*)ctx;
  ut_txv_set_way(s, MTL_SESSION_PORT_P, (enum st21_tx_pacing_way)way);
  s->pacing.warm_pkts = 0;
  s->pacing.trs = NS_PER_US;
  st_tx_video_pacing_sync(&s->pacing);
  s->last_burst_succ_time_tsc[MTL_SESSION_PORT_P] = now;
  s->tx_hang_detect_time_thresh = UINT64_MAX;
  ctx->mock_tsc_ns = now;
  ctx->mock_ptp_ns = now;
  ctx->burst_calls = 0;
  ctx->burst_packets_count = 0;
  ut_txv_active_burst_ctx = ctx;
  st_video_trs_select_pacing_burst(s, MTL_SESSION_PORT_P);
  s->pacing_burst[MTL_SESSION_PORT_P](&ctx->impl, s, MTL_SESSION_PORT_P);
  *bursts_before_target = ctx->burst_calls;

  ctx->mock_tsc_ns = now + delta_ns;
  ctx->mock_ptp_ns = now + delta_ns;
  s->pacing_burst[MTL_SESSION_PORT_P](&ctx->impl, s, MTL_SESSION_PORT_P);
  *bursts_at_target = ctx->burst_calls;
  ret = 0;

out:
  ut_txv_active_burst_ctx = NULL;
  rte_pktmbuf_free(packet);
  for (unsigned int i = 0; i < ctx->burst_packets_count; i++)
    rte_pktmbuf_free(ctx->burst_packets[i]);
  ctx->burst_packets_count = 0;
  if (s->ring[MTL_SESSION_PORT_P]) {
    ut_ring_drain(s->ring[MTL_SESSION_PORT_P]);
    rte_ring_free(s->ring[MTL_SESSION_PORT_P]);
  }
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  s->ring[MTL_SESSION_PORT_P] = NULL;
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  s->queue[MTL_SESSION_PORT_P] = NULL;
  s->trs_target_tsc[MTL_SESSION_PORT_P] = 0;
  s->trs_inflight_num[MTL_SESSION_PORT_P] = 0;
  return ret;
}

int ut_txv_run_frame_rl_late_ports(ut_txv_ctx* ctx, uint32_t late_pkt,
                                   const uint64_t* late_ns) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frame = {0};
  uint8_t* frame_data = calloc((size_t)late_pkt + 1, UT_TXV_FRAME_SIZE);
  uint64_t flagged = s->stat_rl.vrx_frames;
  int num_port = ctx->r_budget ? 2 : 1;
  int ret = -1;

  if (!frame_data) return -ENOMEM;

  for (int port = 0; port < num_port; port++)
    if (ut_txv_tx_leg_init(ctx, port, 0) < 0) goto out;
  if (ctx->stale_stamps &&
      ut_txv_mark_stamps(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P], ctx->stale_stamp) < 0)
    goto out;
  ut_txv_frame_setup(ctx, &frame, frame_data, (int)late_pkt + 1);
  s->ops.num_port = num_port;
  if (ctx->r_budget) {
    ut_txv_set_way(s, MTL_SESSION_PORT_R, ST21_TX_PACING_WAY_RL);
    s->rl_plan[MTL_SESSION_PORT_R].vrx_budget_ns = ctx->r_budget;
  }
  ctx->app_tfmt = ST10_TIMESTAMP_FMT_TAI;
  ctx->app_timestamp = 0;
  s->tx_hang_detect_time_thresh = UINT64_MAX;
  ctx->burst_packets_count = 0;
  for (int port = 0; port < num_port; port++) {
    s->rl_plan[port].armed = false;
    s->queue[port] = (struct mt_txq_entry*)ctx;
    st_video_trs_select_pacing_burst(s, port);
  }
  /* each pkt is built when it is due, the late one late: the NIC paces the rest */
  for (uint32_t i = 0; i <= late_pkt; i++) {
    ut_txv_tasklet_handler(&ctx->mgr);
    for (int port = 0; port < num_port; port++) {
      if (rte_ring_count(s->ring[port]) != 1) goto out;
      ctx->mock_tsc_ns = (uint64_t)(s->pacing.tsc_time_frame_start + i * s->pacing.trs) +
                         (i == late_pkt ? late_ns[port] : 0);
      ut_txv_active_burst_ctx = ctx;
      s->pacing_burst[port](&ctx->impl, s, port);
      ut_txv_active_burst_ctx = NULL;
    }
  }
  if (ctx->burst_packets_count == (late_pkt + 1) * (uint32_t)num_port)
    ret = (int)(s->stat_rl.vrx_frames - flagged);

out:
  ut_txv_active_burst_ctx = NULL;
  for (unsigned int i = 0; i < ctx->burst_packets_count; i++)
    rte_pktmbuf_free(ctx->burst_packets[i]);
  ctx->burst_packets_count = 0;
  for (int port = 0; port < num_port; port++) {
    ut_txv_tx_leg_uinit(ctx, port);
    s->queue[port] = NULL;
    s->trs_target_tsc[port] = 0;
    s->trs_inflight_num[port] = 0;
  }
  s->st20_frames = NULL;
  free(frame_data);
  return ret;
}

int ut_txv_run_frame_rl_late(ut_txv_ctx* ctx, uint32_t late_pkt, uint64_t late_ns) {
  const uint64_t late[MTL_SESSION_PORT_MAX] = {late_ns, 0};

  return ut_txv_run_frame_rl_late_ports(ctx, late_pkt, late);
}

void ut_txv_set_stale_stamps(ut_txv_ctx* ctx, uint64_t stamp) {
  ctx->stale_stamps = true;
  ctx->stale_stamp = stamp;
}

int ut_txv_run_be_dummy(ut_txv_ctx* ctx, uint32_t* freed_reads) {
  static unsigned int test_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  char ring_name[RTE_RING_NAMESIZE];
  struct rte_mbuf* dummy = NULL;
  int ret = -1;

  snprintf(pool_name, sizeof(pool_name), "ut_txv_be_pool_%u", test_idx);
  snprintf(ring_name, sizeof(ring_name), "ut_txv_be_ring_%u", test_idx++);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] =
      rte_pktmbuf_pool_create(pool_name, 32, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  s->ring[MTL_SESSION_PORT_P] = ut_ring_create(ring_name, 32);
  if (!s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] || !s->ring[MTL_SESSION_PORT_P]) goto out;
  dummy = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  if (!dummy) goto out;
  st_tx_mbuf_set_idx(dummy, ST_TX_DUMMY_PKT_IDX);
  if (rte_ring_sp_enqueue(s->ring[MTL_SESSION_PORT_P], dummy) < 0) goto out;
  dummy = NULL;

  s->ops.num_port = 1;
  s->queue[MTL_SESSION_PORT_P] = (struct mt_txq_entry*)ctx;
  ut_txv_set_way(s, MTL_SESSION_PORT_P, ST21_TX_PACING_WAY_BE);
  s->tx_hang_detect_time_thresh = UINT64_MAX;
  ut_txv_active_burst_ctx = ctx;
  ut_txv_freed_n = 0;
  ut_txv_freed_reads = 0;
  st_video_trs_select_pacing_burst(s, MTL_SESSION_PORT_P);
  s->pacing_burst[MTL_SESSION_PORT_P](&ctx->impl, s, MTL_SESSION_PORT_P);
  *freed_reads = ut_txv_freed_reads;
  ret = ut_txv_freed_n ? 0 : -1;

out:
  ut_txv_active_burst_ctx = NULL;
  ut_txv_freed_n = 0;
  rte_pktmbuf_free(dummy);
  if (s->ring[MTL_SESSION_PORT_P]) {
    ut_ring_drain(s->ring[MTL_SESSION_PORT_P]);
    rte_ring_free(s->ring[MTL_SESSION_PORT_P]);
    s->ring[MTL_SESSION_PORT_P] = NULL;
  }
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  s->queue[MTL_SESSION_PORT_P] = NULL;
  return ret;
}

int ut_txv_run_launch_time(ut_txv_ctx* ctx, uint64_t target_ptp, uint64_t* launch_time,
                           bool* launch_flag) {
  static unsigned int test_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  struct mt_interface* inf =
      mt_if(&ctx->impl, mt_port_logic2phy(s->port_maps, MTL_SESSION_PORT_P));
  struct rte_mbuf* packet = NULL;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  char ring_name[RTE_RING_NAMESIZE];
  uint64_t flag = 0;
  int offset, ret = -1;

  if (rte_mbuf_dyn_tx_timestamp_register(&offset, &flag) < 0) return -1;
  inf->tx_dynfield_offset = offset;
  inf->tx_launch_time_flag = flag;
  (void)snprintf(pool_name, sizeof(pool_name), "ut_txv_lt_pool_%u", test_idx);
  (void)snprintf(ring_name, sizeof(ring_name), "ut_txv_lt_ring_%u", test_idx++);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] =
      rte_pktmbuf_pool_create(pool_name, 32, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  s->ring[MTL_SESSION_PORT_P] = ut_ring_create(ring_name, 32);
  if (!s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] || !s->ring[MTL_SESSION_PORT_P]) goto out;
  packet = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  if (!packet) goto out;
  packet->pkt_len = 64;
  st_tx_mbuf_set_idx(packet, 1);
  st_tx_mbuf_set_ptp(packet, target_ptp);
  if (rte_ring_sp_enqueue(s->ring[MTL_SESSION_PORT_P], packet) < 0) goto out;
  packet = NULL;

  s->bulk = 1;
  s->ops.num_port = 1;
  s->queue[MTL_SESSION_PORT_P] = (struct mt_txq_entry*)ctx;
  ut_txv_set_way(s, MTL_SESSION_PORT_P, ST21_TX_PACING_WAY_TSN);
  s->tx_hang_detect_time_thresh = UINT64_MAX;
  ctx->burst_calls = 0;
  ctx->burst_packets_count = 0;
  ut_txv_active_burst_ctx = ctx;
  st_video_trs_select_pacing_burst(s, MTL_SESSION_PORT_P);
  s->pacing_burst[MTL_SESSION_PORT_P](&ctx->impl, s, MTL_SESSION_PORT_P);
  if (ctx->burst_packets_count != 1) goto out;
  *launch_time = *RTE_MBUF_DYNFIELD(ctx->burst_packets[0], offset, uint64_t*);
  *launch_flag = (ctx->burst_packets[0]->ol_flags & flag) != 0;
  ret = 0;

out:
  ut_txv_active_burst_ctx = NULL;
  rte_pktmbuf_free(packet);
  for (unsigned int i = 0; i < ctx->burst_packets_count; i++)
    rte_pktmbuf_free(ctx->burst_packets[i]);
  ctx->burst_packets_count = 0;
  if (s->ring[MTL_SESSION_PORT_P]) {
    ut_ring_drain(s->ring[MTL_SESSION_PORT_P]);
    rte_ring_free(s->ring[MTL_SESSION_PORT_P]);
  }
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  s->ring[MTL_SESSION_PORT_P] = NULL;
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = NULL;
  s->queue[MTL_SESSION_PORT_P] = NULL;
  inf->tx_dynfield_offset = 0;
  inf->tx_launch_time_flag = 0;
  return ret;
}

int ut_txv_run_init_hw_rl_lookup(ut_txv_ctx* ctx, enum mtl_port phy_port,
                                 uint64_t trained_bps, enum mtl_port* queue_port,
                                 uint64_t* queue_bps) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->ops.num_port = 1;
  s->port_maps[MTL_SESSION_PORT_P] = phy_port;
  s->st20_pkt_size = 1200;
  s->st20_total_pkts = 100;
  s->fps_tm.mul = 60;
  s->fps_tm.den = 1;
  if (mt_pacing_train_bps_result_add(&ctx->impl, phy_port, tv_rl_bps(s), trained_bps) < 0)
    return -1;

  ctx->txq_get_calls = 0;
  tv_init_hw(&ctx->impl, &ctx->mgr, s);
  if (ctx->txq_get_calls != 1) return -1;
  *queue_port = ctx->txq_get_port;
  *queue_bps = ctx->txq_get_bytes_per_sec;
  return 0;
}

static const struct rte_ether_addr ut_txv_dst_mac[MTL_SESSION_PORT_MAX];

void ut_txv_set_random_src_port(ut_txv_ctx* ctx, bool enable) {
  if (enable)
    ctx->impl.user_para.flags |= MTL_FLAG_RANDOM_SRC_PORT;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_RANDOM_SRC_PORT;
}

int ut_txv_update_dst(ut_txv_ctx* ctx, uint16_t udp_src_port, uint16_t created_src_port,
                      uint16_t new_udp_port, uint16_t* hdr_src_port,
                      uint16_t* hdr_dst_port) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_tx_dest_info dst = {.dip_addr[MTL_SESSION_PORT_P] = {239, 0, 0, 1},
                                .udp_port[MTL_SESSION_PORT_P] = new_udp_port};

  /* the source MAC then comes from inf->k_mac_addr instead of an ethdev */
  ctx->impl.inf[MTL_PORT_P].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
  s->ops.num_port = 1;
  s->ops.flags |= ST20_TX_FLAG_USER_P_MAC;
  s->ops.udp_src_port[MTL_SESSION_PORT_P] = udp_src_port;
  s->st20_src_port[MTL_SESSION_PORT_P] = created_src_port;
  if (tv_update_dst(&ctx->impl, s, &dst, ut_txv_dst_mac) < 0) return -1;
  *hdr_src_port = ntohs(s->s_hdr[MTL_SESSION_PORT_P].udp.src_port);
  *hdr_dst_port = ntohs(s->s_hdr[MTL_SESSION_PORT_P].udp.dst_port);
  return 0;
}

uint64_t ut_txv_update_rtp_time_stamp(ut_txv_ctx* ctx, enum st10_timestamp_fmt tfmt,
                                      uint64_t timestamp) {
  return tv_pacing_rtp_stamp(&ctx->session, tfmt, timestamp);
}

int ut_txv_init_pacing(ut_txv_ctx* ctx, uint32_t height, bool interlaced,
                       enum st_fps fps) {
  struct st_tx_video_session_impl* s = &ctx->session;

  if (st_get_fps_timing(fps, &s->fps_tm) < 0) return -EINVAL;
  s->ops.height = height;
  s->ops.fps = fps;
  s->ops.interlaced = interlaced;
  s->ops.num_port = 1;
  /* TSC pacing skips tv_pacing_train(), so no NIC queue is needed, and
   * st_video_trs_select_pacing_burst() is then only a function-pointer switch */
  ut_txv_set_way(s, MTL_SESSION_PORT_P, ST21_TX_PACING_WAY_TSC);
  /* only used as a divisor for pacing->trs / pad_interval */
  s->st20_total_pkts = 1;
  tv_init_pacing(&ctx->impl, s);
  return tv_select_pacing_bursts(s);
}

/* the bytes/s tv_init_hw() asks mt_txq_get() for on port, as the session alone uses it */
static uint64_t ut_txv_init_hw_bps(struct ut_txv_ctx* ctx, enum mtl_port port) {
  struct st_tx_video_session_impl* s = &ctx->session;
  int num_port = s->ops.num_port;
  enum mtl_port port_p = s->port_maps[MTL_SESSION_PORT_P];

  s->ops.num_port = 1;
  s->port_maps[MTL_SESSION_PORT_P] = port;
  ctx->txq_get_calls = 0;
  tv_init_hw(&ctx->impl, &ctx->mgr, s);
  s->ops.num_port = num_port;
  s->port_maps[MTL_SESSION_PORT_P] = port_p;
  return ctx->txq_get_calls == 1 ? ctx->txq_get_bytes_per_sec : 0;
}

int ut_txv_init_rl_pacing(ut_txv_ctx* ctx, int num_port, uint16_t user_pad_interval,
                          bool static_pad, const float* trained_pad_interval, bool wide) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st20_packet_group_info* tail = &s->st20_pkt_info[ST20_PKT_TYPE_FRAME_TAIL];
  uint32_t width = ctx->rl_width ? ctx->rl_width : 1920;
  uint32_t height = ctx->rl_height ? ctx->rl_height : 1080;
  uint32_t lines = ctx->rl_interlaced ? height / 2 : height;
  uint32_t extra = 0;

  if (st_get_fps_timing(ctx->rl_fps, &s->fps_tm) < 0) return -EINVAL;
  s->ops.fmt = ctx->rl_layout ? ctx->rl_fmt : ST20_FMT_YUV_422_10BIT;
  s->ops.width = width;
  s->ops.height = height;
  s->ops.fps = ctx->rl_fps;
  s->ops.packing = ctx->rl_layout ? ctx->rl_packing : ST20_PACKING_GPM;
  s->ops.interlaced = ctx->rl_interlaced;
  s->ops.num_port = num_port;
  s->ops.pad_interval = user_pad_interval;
  if (static_pad) s->ops.flags |= ST20_TX_FLAG_ENABLE_STATIC_PAD_P;
  s->ops.pacing = wide ? ST21_PACING_WIDE : ST21_PACING_NARROW;
  if (ctx->rl_layout) {
    if (st20_get_pgroup(s->ops.fmt, &s->st20_pg) < 0) return -EINVAL;
    ctx->impl.pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;
    s->st20_frame_size = (size_t)width * lines * s->st20_pg.size / s->st20_pg.coverage;
    if (tv_init_pkt(&ctx->impl, s, &s->ops, NULL) < 0) return -EINVAL;
    goto laid_out;
  }
  /* tv_init_pkt()'s GPM: 480 pixels a 1200-byte pkt, a field's lines when interlaced */
  s->st20_total_pkts = (int)((width * lines + 479) / 480);
  s->st20_pkt_len = 1200;
  s->st20_pkt_size = 1262;
  s->st20_bytes_in_line = (int)(width * 5 / 2);
  s->st20_frame_size = (size_t)s->st20_bytes_in_line * lines;
  /* as tv_init_pkt(): a frame that is not whole pkts ends in a FRAME_TAIL */
  if (s->st20_frame_size % s->st20_pkt_len) {
    tail->number = 1;
    tail->size =
        s->st20_frame_size % s->st20_pkt_len + sizeof(struct st_rfc4175_video_hdr);
  }
  /* the pkts crossing a line end, 480 at 1280x720 */
  for (int i = 0; i < s->st20_total_pkts; i++)
    if (tv_pacing_train_pad_type(s, i) == ST20_PKT_TYPE_EXTRA) extra++;
  s->st20_pkt_info[ST20_PKT_TYPE_EXTRA].size =
      s->st20_pkt_size + sizeof(struct st20_rfc4175_extra_rtp_hdr);
  s->st20_pkt_info[ST20_PKT_TYPE_EXTRA].number = extra;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = s->st20_pkt_size;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].number =
      s->st20_total_pkts - extra - tail->number;
laid_out:
  /* tv_attach()'s */
  s->st21_vrx_narrow =
      RTE_MAX(8, s->st20_total_pkts / (27000 * ((double)s->fps_tm.den / s->fps_tm.mul)));
  s->st21_vrx_wide = 720;
  for (int i = 0; i < num_port; i++)
    ctx->rl_txq[i].bps =
        ctx->rl_bps_set[i] ? ctx->rl_bps[i] : ut_txv_init_hw_bps(ctx, (enum mtl_port)i);
  for (int i = 0; i < num_port; i++) {
    struct mt_interface* inf = &ctx->impl.inf[i];
    /* tags tv_init_pacing() only checks are there, as tv_init_hw() builds them */
    for (int j = 0; j < ST_TX_VIDEO_RL_TRIM_PAD_MAX && !ctx->no_trim_pads; j++)
      s->trim_pad[i][j] = (struct rte_mbuf*)&ctx->trim_pad_tag;
    if (!ctx->no_trim_pads) s->pre_arm_pad[i] = (struct rte_mbuf*)&ctx->trim_pad_tag;
    if (inf->drv_info.drv_type != MT_DRV_ICE) inf->drv_info.drv_type = MT_DRV_IAVF;
    inf->nb_tx_desc = ctx->rl_nb_tx_desc ? ctx->rl_nb_tx_desc : 512;
    s->port_maps[i] = (enum mtl_port)i;
    ut_txv_set_way(
        s, i,
        ctx->init_way ? (enum st21_tx_pacing_way)ctx->init_way : ST21_TX_PACING_WAY_RL);
    /* a pre-train result keeps tv_pacing_train() off the NIC; a port with 0 trains */
    if (trained_pad_interval && trained_pad_interval[i] > 0) {
      struct mt_pacing_pad_mix mix;
      tv_pacing_train_mix(s, &mix);
      mt_pacing_train_pad_result_add(&ctx->impl, (enum mtl_port)i, tv_rl_bps(s),
                                     ctx->rl_txq[i].bps, &mix, trained_pad_interval[i]);
    }
    ctx->rl_queue[i].txq = &ctx->rl_txq[i];
    s->queue[i] = &ctx->rl_queue[i];
  }
  s->bulk = tv_bulk(&ctx->impl, s); /* tv_attach()'s */
  int ret = tv_init_pacing(&ctx->impl, s);
  if (ret < 0) return ret;
  return tv_select_pacing_bursts(s);
}

int ut_txv_init_rl_pacing_bulk(ut_txv_ctx* ctx, bool spr_tuning, bool train_fails) {
  static const float trained[MTL_SESSION_PORT_MAX] = {164, 164};
  struct st_tx_video_session_impl* s = &ctx->session;

  ctx->impl.spr_tuning = spr_tuning;
  s->s_type = MT_HANDLE_TX_VIDEO;
  s->ops.type = ST20_TYPE_FRAME_LEVEL;
  s->ring_count = ST_TX_VIDEO_SESSIONS_RING_SIZE;
  if (train_fails) ut_txv_set_ptp_wait_ret(-ETIMEDOUT);
  return ut_txv_init_rl_pacing(ctx, 1, 0, false, train_fails ? NULL : trained, false);
}

static struct rte_mbuf* ut_txv_train_pad(uint16_t len) {
  struct rte_mbuf* pad = rte_pktmbuf_alloc(ut_pool());
  if (pad && !rte_pktmbuf_append(pad, len)) {
    rte_pktmbuf_free(pad);
    return NULL;
  }
  return pad;
}

/* tv_pacing_train() of the session the caller laid out, against the RL queue mock: a
 * NORMAL pad drains in pad_ns, any other by its bytes. Builds a pad for each pkt type the
 * frame has, as tv_init_hw() does. */
static int ut_txv_train_rl(ut_txv_ctx* ctx, uint16_t nb_tx_desc, long double pad_ns) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  int ret = 0;

  inf->drv_info.drv_type = MT_DRV_IAVF;
  inf->nb_tx_desc = nb_tx_desc;
  s->port_maps[MTL_SESSION_PORT_P] = MTL_PORT_P;
  ut_txv_set_way(s, MTL_SESSION_PORT_P, ST21_TX_PACING_WAY_RL);
  ctx->rl_txq[MTL_SESSION_PORT_P].bps = ut_txv_init_hw_bps(ctx, MTL_PORT_P);
  ctx->rl_queue[MTL_SESSION_PORT_P].txq = &ctx->rl_txq[MTL_SESSION_PORT_P];
  s->queue[MTL_SESSION_PORT_P] = &ctx->rl_queue[MTL_SESSION_PORT_P];
  for (int t = 0; t < ST20_PKT_TYPE_MAX; t++) {
    s->pad[MTL_SESSION_PORT_P][t] = NULL;
    if (!s->st20_pkt_info[t].number) continue;
    s->pad[MTL_SESSION_PORT_P][t] = ut_txv_train_pad(s->st20_pkt_info[t].size);
    if (!s->pad[MTL_SESSION_PORT_P][t]) ret = -ENOMEM;
  }
  ctx->train_pad_ns = pad_ns;
  ctx->train_normal_len = s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
  ctx->train_drain_end_ns = ctx->mock_tsc_ns;

  if (!ret) {
    ut_txv_train_ctx = ctx;
    if (ctx->train_init_pacing)
      ret = tv_init_pacing(&ctx->impl, s);
    else
      ret = tv_pacing_train(&ctx->impl, s, MTL_SESSION_PORT_P);
    ut_txv_train_ctx = NULL;
  }
  for (int t = 0; t < ST20_PKT_TYPE_MAX; t++) {
    rte_pktmbuf_free(s->pad[MTL_SESSION_PORT_P][t]);
    s->pad[MTL_SESSION_PORT_P][t] = NULL;
  }
  s->queue[MTL_SESSION_PORT_P] = NULL;
  return ret;
}

int ut_txv_train_rl_pacing(ut_txv_ctx* ctx, uint16_t nb_tx_desc, long double pad_ns,
                           bool bpm) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st20_packet_group_info* normal = &s->st20_pkt_info[ST20_PKT_TYPE_NORMAL];
  struct st20_packet_group_info* extra = &s->st20_pkt_info[ST20_PKT_TYPE_EXTRA];
  struct st20_packet_group_info* tail = &s->st20_pkt_info[ST20_PKT_TYPE_FRAME_TAIL];

  if (st_get_fps_timing(ST_FPS_P59_94, &s->fps_tm) < 0) return -EINVAL;
  s->ops.fmt = ST20_FMT_YUV_422_10BIT;
  s->ops.width = 1920;
  s->ops.height = 1080;
  s->ops.fps = ST_FPS_P59_94;
  s->ops.num_port = 1;
  s->st20_bytes_in_line = 4800;
  s->st20_frame_size = (size_t)4800 * 1080;
  if (bpm) { /* 1028 of the 4115 pkts cross a line end: EXTRA, 6 bytes longer; the
              * last holds the frame's last 360 bytes */
    s->ops.packing = ST20_PACKING_BPM;
    s->st20_total_pkts = 4115;
    s->st20_pkt_len = ST_VIDEO_BPM_SIZE;
    extra->number = 1028;
    tail->number = 1;
    tail->size = 360 + sizeof(struct st_rfc4175_video_hdr);
  } else { /* NORMAL pads only */
    s->ops.packing = ST20_PACKING_GPM_SL;
    s->st20_total_pkts = 4320;
    s->st20_pkts_in_line = 4;
    s->st20_pkt_len = 1200;
    extra->number = 0;
    tail->number = 0;
  }
  s->st20_pkt_size = s->st20_pkt_len + sizeof(struct st_rfc4175_video_hdr);
  normal->size = s->st20_pkt_size;
  normal->number = s->st20_total_pkts - extra->number - tail->number;
  extra->size = normal->size + sizeof(struct st20_rfc4175_extra_rtp_hdr);
  s->pacing.trs = (long double)s->fps_tm.den * NS_PER_S / s->fps_tm.mul * 1080 / 1125 /
                  s->st20_total_pkts;
  st_tx_video_pacing_sync(&s->pacing);
  return ut_txv_train_rl(ctx, nb_tx_desc, pad_ns);
}

static int ut_txv_init_frame_at(ut_txv_ctx* ctx, enum st20_packing packing,
                                enum st20_fmt fmt, uint32_t width, uint32_t height,
                                bool interlaced, enum st_fps fps) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st20_tx_ops* ops = &s->ops;
  uint32_t lines = interlaced ? height >> 1 : height;
  int ret;

  if (st_get_fps_timing(fps, &s->fps_tm) < 0) return -EINVAL;
  s->s_type = MT_HANDLE_TX_VIDEO;
  ops->type = ST20_TYPE_FRAME_LEVEL;
  ops->packing = packing;
  ops->fmt = fmt;
  ops->width = width;
  ops->height = height;
  ops->interlaced = interlaced;
  ops->fps = fps;
  ops->num_port = 1;
  if (st20_get_pgroup(fmt, &s->st20_pg) < 0) return -EINVAL;
  /* as mtl_init() and tv_attach() set them, a field's lines when interlaced */
  ctx->impl.pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;
  s->st20_linesize =
      (width * s->st20_pg.size + s->st20_pg.coverage - 1) / s->st20_pg.coverage;
  s->st20_frame_size = width * lines * s->st20_pg.size / s->st20_pg.coverage;
  ret = tv_init_pkt(&ctx->impl, s, ops, NULL);
  if (ret < 0) return ret;
  s->pacing.trs = (long double)s->fps_tm.den * NS_PER_S / s->fps_tm.mul * 1080 / 1125 /
                  s->st20_total_pkts;
  st_tx_video_pacing_sync(&s->pacing);
  return 0;
}

int ut_txv_init_frame(ut_txv_ctx* ctx, enum st20_packing packing, enum st20_fmt fmt,
                      uint32_t width, uint32_t height, bool interlaced) {
  return ut_txv_init_frame_at(ctx, packing, fmt, width, height, interlaced, ST_FPS_P25);
}

int ut_txv_mis_sized_pads(ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frame = {.addr = calloc(1, s->st20_frame_size)};
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(ut_pool());
  int mis_sized = 0;

  if (frame.addr && pkt) {
    s->st20_frames = &frame;
    s->st20_frame_idx = 0;
    for (s->st20_pkt_idx = 0; s->st20_pkt_idx < s->st20_total_pkts; s->st20_pkt_idx++) {
      tv_build_st20(s, pkt);
      if (pkt->data_len !=
          s->st20_pkt_info[tv_pacing_train_pad_type(s, s->st20_pkt_idx)].size)
        mis_sized++;
    }
    s->st20_frames = NULL;
  } else {
    mis_sized = -ENOMEM;
  }
  rte_pktmbuf_free(pkt);
  free(frame.addr);
  return mis_sized;
}

int ut_txv_train_rl_gpm_sl(ut_txv_ctx* ctx, enum st20_fmt fmt, uint32_t width,
                           uint32_t height, enum st_fps fps, long double pad_trs) {
  int ret =
      ut_txv_init_frame_at(ctx, ST20_PACKING_GPM_SL, fmt, width, height, false, fps);
  if (ret < 0) return ret;
  return ut_txv_train_rl(ctx, 512, ctx->session.pacing.trs * pad_trs);
}

long double ut_txv_gpm_sl_frame_ns(const ut_txv_ctx* ctx) {
  const struct st_tx_video_session_impl* s = &ctx->session;
  uint32_t hdr = sizeof(struct st_rfc4175_video_hdr);
  uint32_t pkts_in_line = s->st20_pkts_in_line;
  /* tv_build_st20() packs the line in pkts of st20_pkt_len, the last one the rest */
  uint32_t last = s->st20_bytes_in_line - (pkts_in_line - 1) * s->st20_pkt_len;
  uint32_t line = (pkts_in_line - 1) * (s->st20_pkt_len + hdr) + last + hdr;
  uint32_t lines = s->st20_total_pkts / pkts_in_line;
  long double pads = (long double)s->st20_total_pkts / s->pacing.pad_interval;

  /* the shaper drains a pkt by its bytes, video_trs_rl_send_bulk()'s pads are NORMAL */
  return ctx->train_pad_ns * ((long double)lines * line / ctx->train_normal_len + pads);
}

uint32_t ut_txv_line_tail_pkts(const ut_txv_ctx* ctx) {
  return ctx->session.st20_pkt_info[ST20_PKT_TYPE_LINE_TAIL].number;
}

uint32_t ut_txv_normal_pkts(const ut_txv_ctx* ctx) {
  return ctx->session.st20_pkt_info[ST20_PKT_TYPE_NORMAL].number;
}

uint16_t ut_txv_normal_size(const ut_txv_ctx* ctx) {
  return ctx->session.st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
}

float ut_txv_pad_interval(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.pad_interval;
}

void ut_txv_set_rtp_level(ut_txv_ctx* ctx, bool enable) {
  ctx->session.ops.type = enable ? ST20_TYPE_RTP_LEVEL : ST20_TYPE_FRAME_LEVEL;
}

int ut_txv_pad_result_add(ut_txv_ctx* ctx, uint64_t bps, uint64_t queue_bps,
                          uint64_t bytes, uint32_t normal, uint32_t pkts,
                          float pad_interval) {
  struct mt_pacing_pad_mix mix = {.bytes = bytes, .normal = normal, .pkts = pkts};
  return mt_pacing_train_pad_result_add(&ctx->impl, MTL_PORT_P, bps, queue_bps, &mix,
                                        pad_interval);
}

int ut_txv_pad_result_search(ut_txv_ctx* ctx, uint64_t bps, uint64_t queue_bps,
                             uint64_t bytes, uint32_t normal, uint32_t pkts,
                             float* pad_interval) {
  struct mt_pacing_pad_mix mix = {.bytes = bytes, .normal = normal, .pkts = pkts};
  return mt_pacing_train_pad_result_search(&ctx->impl, MTL_PORT_P, bps, queue_bps, &mix,
                                           pad_interval);
}

int ut_txv_add_trained_bps(ut_txv_ctx* ctx, uint64_t bps) {
  return mt_pacing_train_bps_result_add(&ctx->impl, MTL_PORT_P, tv_rl_bps(&ctx->session),
                                        bps);
}

uint64_t ut_txv_train_queued_ns(const ut_txv_ctx* ctx) {
  long double left = ctx->train_drain_end_ns - ctx->mock_tsc_ns;
  return left > 0 ? (uint64_t)left : 0;
}

uint64_t ut_txv_slept_ns(const ut_txv_ctx* ctx) {
  return ctx->slept_ns;
}

uint64_t ut_txv_rl_queue_bps(const ut_txv_ctx* ctx, int port) {
  return ctx->rl_txq[port].bps;
}

void ut_txv_set_train_rate_deferred(ut_txv_ctx* ctx, bool deferred) {
  ctx->train_rate_deferred = deferred;
}

void ut_txv_set_train_init_pacing(ut_txv_ctx* ctx, bool init_pacing) {
  ctx->train_init_pacing = init_pacing;
}

uint64_t ut_txv_queue_request_bps(ut_txv_ctx* ctx) {
  return ut_txv_init_hw_bps(ctx, MTL_PORT_P);
}

uint64_t ut_txv_session_rl_bps(ut_txv_ctx* ctx) {
  return tv_rl_bps(&ctx->session);
}

static void ut_txv_reclaim_session(ut_txv_ctx* ctx, const struct ut_txv_reclaim_case* c) {
  struct st_tx_video_session_impl* s = &ctx->session;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    ctx->impl.inf[i].tx_reclaim_rs_thresh = c->port_rs_thresh[i];
    s->port_maps[i] = (enum mtl_port)i;
    s->eth_has_chain[i] = !c->no_chain;
  }
  if (c->shared_txq)
    ctx->impl.user_para.flags |= MTL_FLAG_SHARED_TX_QUEUE;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_SHARED_TX_QUEUE;
  s->ops.type = c->rtp_level ? ST20_TYPE_RTP_LEVEL : ST20_TYPE_FRAME_LEVEL;
  s->ops.num_port = c->num_port;
  if (c->rtcp)
    s->ops.flags |= ST20_TX_FLAG_ENABLE_RTCP;
  else
    s->ops.flags &= ~ST20_TX_FLAG_ENABLE_RTCP;
  s->st20_total_pkts = c->total_pkts;
  s->st20_frames_cnt = c->frames_cnt;
  s->ring_count = ST_TX_VIDEO_SESSIONS_RING_SIZE;
}

bool ut_txv_tx_reclaims(ut_txv_ctx* ctx, const struct ut_txv_reclaim_case* c) {
  ut_txv_reclaim_session(ctx, c);
  return tv_tx_reclaims(&ctx->impl, &ctx->session);
}

void ut_txv_init_tx_chain(ut_txv_ctx* ctx, const struct ut_txv_reclaim_case* c,
                          uint16_t nb_tx_desc, bool* zero_copy, bool* tx_reclaim) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    ctx->impl.inf[i].nb_tx_desc = nb_tx_desc;
    ctx->impl.inf[i].tx_deep = nb_tx_desc == MT_DEV_TX_DESC_DEEP;
  }
  ut_txv_reclaim_session(ctx, c);
  tv_init_tx_chain(&ctx->impl, &ctx->session);
  *zero_copy = !ctx->session.tx_no_chain;
  *tx_reclaim = ctx->session.reclaim.enabled;
}

void ut_txv_set_no_trim_pads(ut_txv_ctx* ctx) {
  ctx->no_trim_pads = true;
}

int ut_txv_init_trim_pads(ut_txv_ctx* ctx, enum st21_tx_pacing_way way,
                          uint32_t normal_size, uint32_t lens[3]) {
  struct st_tx_video_session_impl* s = &ctx->session;
  int ret;

  /* mt_build_pad() takes the kernel mac of a non-DPDK port, no ethdev needed */
  ctx->impl.inf[MTL_PORT_P].drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD;
  ut_txv_set_way(s, MTL_SESSION_PORT_P, way);
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = normal_size;
  s->ops.num_port = 1;
  ret = tv_init_trim_pads(&ctx->impl, s, MTL_SESSION_PORT_P, MTL_PORT_P, ut_pool());
  for (int j = 0; j < ST_TX_VIDEO_RL_TRIM_PAD_MAX; j++) {
    struct rte_mbuf* pad = s->trim_pad[MTL_SESSION_PORT_P][j];
    lens[j] = pad ? pad->pkt_len : 0;
  }
  lens[2] = s->pre_arm_pad[MTL_SESSION_PORT_P]
                ? s->pre_arm_pad[MTL_SESSION_PORT_P]->pkt_len
                : 0;
  tv_uinit_hw(s);
  return ret;
}

void ut_txv_set_rl_format(ut_txv_ctx* ctx, uint32_t width, uint32_t height,
                          bool interlaced, enum st_fps fps) {
  ctx->rl_width = width;
  ctx->rl_height = height;
  ctx->rl_interlaced = interlaced;
  ctx->rl_fps = fps;
}

void ut_txv_set_rl_layout(ut_txv_ctx* ctx, enum st20_packing packing, enum st20_fmt fmt,
                          uint16_t nb_tx_desc) {
  ctx->rl_layout = true;
  ctx->rl_packing = packing;
  ctx->rl_fmt = fmt;
  ctx->rl_nb_tx_desc = nb_tx_desc;
}

void ut_txv_set_rl_queue_bps(ut_txv_ctx* ctx, int port, uint64_t bps) {
  ctx->rl_bps_set[port] = true;
  ctx->rl_bps[port] = bps;
}

void ut_txv_set_train_burst_trs(ut_txv_ctx* ctx, long double trs) {
  ctx->train_burst_trs = trs;
}

void ut_txv_set_ptp_wait_ret(int ret) {
  ut_txv_ptp_wait_ret = ret;
}

void ut_txv_set_ice_pf(ut_txv_ctx* ctx, int port, uint32_t rl_burst_size) {
  ctx->impl.inf[port].drv_info.drv_type = MT_DRV_ICE;
  ctx->impl.user_para.port_params[port].rl_burst_size = rl_burst_size;
}

long double ut_txv_pacing_trs(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.trs;
}

uint32_t ut_txv_pacing_warm_pkts(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.warm_pkts;
}

long double ut_txv_rl_drain(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].pad_ns;
}

long double ut_txv_rl_credit(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].bucket_ns;
}

long double ut_txv_rl_absorb(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].absorb_ns;
}

uint16_t ut_txv_rl_anchor_pads(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].anchor_pads;
}

int64_t ut_txv_rl_vrx_budget(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].vrx_budget_ns;
}

long double ut_txv_rl_refill(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].refill_ns;
}

void ut_txv_set_port_pacing(ut_txv_ctx* ctx, enum ut_txv_pacing_way way,
                            int64_t vrx_budget_ns) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->ops.num_port = 1;
  ut_txv_set_way(s, MTL_SESSION_PORT_P, (enum st21_tx_pacing_way)way);
  s->rl_plan[MTL_SESSION_PORT_P].vrx_budget_ns = vrx_budget_ns;
}

void ut_txv_set_redundant_budget(ut_txv_ctx* ctx, int64_t vrx_budget_ns) {
  ctx->r_budget = vrx_budget_ns;
}

void ut_txv_set_init_pacing_way(ut_txv_ctx* ctx, enum ut_txv_pacing_way way) {
  ctx->init_way = way;
}

void ut_txv_set_disable_bulk(ut_txv_ctx* ctx, bool enable) {
  if (enable)
    ctx->session.ops.flags |= ST20_TX_FLAG_DISABLE_BULK;
  else
    ctx->session.ops.flags &= ~ST20_TX_FLAG_DISABLE_BULK;
}

uint64_t ut_txv_trs_wire_tsc(const ut_txv_ctx* ctx, int port) {
  return ctx->session.trs_wire_tsc[port];
}

uint64_t ut_txv_rl_vrx_frames(const ut_txv_ctx* ctx) {
  return ctx->session.stat_rl.vrx_frames;
}

uint64_t ut_txv_rl_start_late(const ut_txv_ctx* ctx) {
  return ctx->session.stat_rl.start_late;
}

uint32_t ut_txv_pacing_vrx(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.vrx;
}

bool ut_txv_rl_armed(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].armed;
}

uint16_t ut_txv_rl_pad_size(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].pad_size;
}

int64_t ut_txv_rl_trim_pads(const ut_txv_ctx* ctx, int port) {
  return ctx->session.rl_plan[port].trim_pads;
}

uint64_t ut_txv_round_to_media_clk(uint64_t tai_ns, uint32_t sampling_rate) {
  return st_tai_round_to_media_clk_ns(tai_ns, sampling_rate);
}

int ut_txv_install_hdr_mempool(ut_txv_ctx* ctx) {
  static unsigned int pool_idx;

  snprintf(ctx->hdr_pool_name, sizeof(ctx->hdr_pool_name), "ut_txv_hdr_pool_%u",
           pool_idx++);
  ctx->session.mbuf_mempool_hdr[MTL_SESSION_PORT_P] =
      rte_pktmbuf_pool_create(ctx->hdr_pool_name, 32, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
  return ctx->session.mbuf_mempool_hdr[MTL_SESSION_PORT_P] ? 0 : -ENOMEM;
}

void ut_txv_set_tx_mono_pool(ut_txv_ctx* ctx, bool enable) {
  ctx->session.tx_mono_pool = enable;
}

void ut_txv_set_hdr_mempool_reuse_rx(ut_txv_ctx* ctx, bool enable) {
  ctx->session.mbuf_mempool_reuse_rx[MTL_SESSION_PORT_P] = enable;
}

bool ut_txv_hdr_mempool_alive(const ut_txv_ctx* ctx) {
  return rte_mempool_lookup(ctx->hdr_pool_name) != NULL;
}

int ut_txv_hold_hdr_mbuf(ut_txv_ctx* ctx) {
  if (ctx->held_hdr_mbuf) return -EEXIST;
  ctx->held_hdr_mbuf =
      rte_pktmbuf_alloc(ctx->session.mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  return ctx->held_hdr_mbuf ? 0 : -ENOMEM;
}

void ut_txv_release_hdr_mbuf(ut_txv_ctx* ctx) {
  if (!ctx->held_hdr_mbuf) return;
  rte_pktmbuf_free(ctx->held_hdr_mbuf);
  ctx->held_hdr_mbuf = NULL;
}

int ut_txv_mempool_free(ut_txv_ctx* ctx) {
  return tv_mempool_free(&ctx->session);
}

bool ut_txv_hdr_mempool_installed(const ut_txv_ctx* ctx) {
  return ctx->session.mbuf_mempool_hdr[MTL_SESSION_PORT_P] != NULL;
}

/* ── ext-frame completion (tv_frame_free_cb) ────────────────────────────
 */

static int ut_txv_ext_notify_frame_done(void* priv, uint16_t frame_idx,
                                        struct st20_tx_frame_meta* meta) {
  struct ut_txv_ctx* ctx = priv;
  struct st_tx_video_session_impl* s = &ctx->session;

  ut_txv_notify_frame_done(priv, frame_idx, meta);
  ctx->done_framebuffer = st20_tx_get_framebuffer(&ctx->handle, frame_idx);
  if (ctx->rearm_buf) {
    ctx->rearm_ret = ut_txv_set_ext_frame(ctx, frame_idx, ctx->rearm_buf);
    ctx->rearmed_framebuffer = st20_tx_get_framebuffer(&ctx->handle, frame_idx);
  }
  if (ctx->build_on_done) {
    ctx->build_on_done = false;
    ut_txv_tasklet_handler(&ctx->mgr);
    ctx->built_on_done = rte_ring_count(s->ring[MTL_SESSION_PORT_P]);
    const struct st20_tx_frame_meta* seen = &ctx->notify_frame_done_meta;
    ctx->done_meta_kept = meta->timestamp == seen->timestamp &&
                          meta->epoch == seen->epoch &&
                          meta->rtp_timestamp == seen->rtp_timestamp;
  }
  return 0;
}

int ut_txv_ext_frame_setup(ut_txv_ctx* ctx, void* buf) {
  struct st_tx_video_session_impl* s = &ctx->session;

  ctx->ext_frame_ready = true;
  if (ut_txv_tx_path_init(ctx) < 0) return -1;

  ctx->handle.parent = &ctx->impl;
  ctx->handle.type = MT_HANDLE_TX_VIDEO;
  ctx->handle.impl = s;
  s->st20_handle = &ctx->handle;
  ctx->ext_frame.priv = s;
  ctx->ext_frame.flags = ST_FT_FLAG_EXT;
  s->st20_frames = &ctx->ext_frame;
  s->st20_frames_cnt = 1;
  s->st20_frame_size = UT_TXV_FRAME_SIZE;
  s->st20_fb_size = UT_TXV_FRAME_SIZE;
  s->st20_linesize = UT_TXV_FRAME_SIZE;
  s->st20_bytes_in_line = UT_TXV_FRAME_SIZE;
  s->st20_pkts_in_line = 1;
  s->st20_pkt_len = UT_TXV_FRAME_SIZE;
  /* two packets with bulk 1, so a build started from notify_frame_done stays in flight */
  s->st20_total_pkts = 2;
  s->st20_pg.size = UT_TXV_FRAME_SIZE;
  s->st20_pg.coverage = 2;
  s->bulk = 1;
  s->tx_no_chain = true;
  s->ops.num_port = 1;
  s->ops.type = ST20_TYPE_FRAME_LEVEL;
  s->ops.packing = ST20_PACKING_GPM_SL;
  s->ops.width = 2;
  s->ops.height = 1;
  s->ops.notify_frame_done = ut_txv_ext_notify_frame_done;

  if (ut_txv_set_ext_frame(ctx, 0, buf) < 0) return -1;
  /* built and handed to the transmitter; the builder waits for the next frame */
  rte_atomic32_set(&ctx->ext_frame.refcnt, 1);
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  return 0;
}

int ut_txv_set_ext_frame(ut_txv_ctx* ctx, uint16_t idx, void* buf) {
  struct st20_ext_frame ext = {
      .buf_addr = buf,
      .buf_iova = (rte_iova_t)(uintptr_t)buf,
      .buf_len = UT_TXV_FRAME_SIZE,
  };
  return st20_tx_set_ext_frame(&ctx->handle, idx, &ext);
}

void ut_txv_ext_frame_complete(ut_txv_ctx* ctx) {
  struct st_frame_trans* frame = &ctx->ext_frame;
  tv_frame_free_cb(frame->addr, frame);
}

void ut_txv_set_rearm_on_done(ut_txv_ctx* ctx, void* buf) {
  ctx->rearm_buf = buf;
}

void ut_txv_set_build_on_done(ut_txv_ctx* ctx) {
  ctx->build_on_done = true;
}

int ut_txv_rearm_ret(const ut_txv_ctx* ctx) {
  return ctx->rearm_ret;
}

void* ut_txv_done_framebuffer(const ut_txv_ctx* ctx) {
  return ctx->done_framebuffer;
}

void* ut_txv_rearmed_framebuffer(const ut_txv_ctx* ctx) {
  return ctx->rearmed_framebuffer;
}

unsigned int ut_txv_built_on_done(const ut_txv_ctx* ctx) {
  return ctx->built_on_done;
}

bool ut_txv_done_meta_kept(const ut_txv_ctx* ctx) {
  return ctx->done_meta_kept;
}

void* ut_txv_framebuffer(const ut_txv_ctx* ctx) {
  return st20_tx_get_framebuffer((st20_tx_handle)&ctx->handle, 0);
}

mtl_iova_t ut_txv_ext_frame_iova(const ut_txv_ctx* ctx) {
  return ctx->ext_frame.iova;
}

/* ── accessors ─────────────────────────────────────────────────────────── */

uint64_t ut_txv_cur_epochs(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.cur_epochs;
}

long double ut_txv_pacing_tr_offset(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.tr_offset;
}

long double ut_txv_tsc_time_cursor(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.tsc_time_cursor;
}

long double ut_txv_ptp_time_cursor(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.ptp_time_cursor;
}

uint64_t ut_txv_tsc_time_frame_start(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.tsc_time_frame_start;
}

uint64_t ut_txv_stat_epoch_onward(const ut_txv_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_epoch_onward;
}

uint64_t ut_txv_stat_epoch_drop(const ut_txv_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_epoch_drop;
}

uint64_t ut_txv_stat_error_user_timestamp(const ut_txv_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_error_user_timestamp;
}

uint64_t ut_txv_stat_epoch_mismatch(const ut_txv_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_epoch_mismatch;
}

int ut_txv_notify_late_calls(const ut_txv_ctx* ctx) {
  return ctx->notify_late_calls;
}

uint64_t ut_txv_notify_late_last_delta(const ut_txv_ctx* ctx) {
  return ctx->notify_late_last_delta;
}

int ut_txv_get_next_frame_calls(const ut_txv_ctx* ctx) {
  return ctx->get_next_frame_calls;
}

int ut_txv_notify_frame_done_calls(const ut_txv_ctx* ctx) {
  return ctx->notify_frame_done_calls;
}

uint16_t ut_txv_notify_frame_done_idx(const ut_txv_ctx* ctx) {
  return ctx->notify_frame_done_idx;
}

uint64_t ut_txv_notify_frame_done_timestamp(const ut_txv_ctx* ctx) {
  return ctx->notify_frame_done_meta.timestamp;
}

uint64_t ut_txv_notify_frame_done_epoch(const ut_txv_ctx* ctx) {
  return ctx->notify_frame_done_meta.epoch;
}

bool ut_txv_notify_frame_done_second_field(const ut_txv_ctx* ctx) {
  return ctx->notify_frame_done_meta.second_field;
}

uint32_t ut_txv_notify_frame_done_rtp_timestamp(const ut_txv_ctx* ctx) {
  return ctx->notify_frame_done_meta.rtp_timestamp;
}

bool ut_txv_frame_is_waiting(const ut_txv_ctx* ctx) {
  return ctx->frame_status == ST21_TX_STAT_WAIT_FRAME;
}

int ut_txv_frame_refcnt(const ut_txv_ctx* ctx) {
  return ctx->frame_refcnt;
}

uint64_t ut_txv_stat_port_build(const ut_txv_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].build;
}

uint64_t ut_txv_stat_port_r_build(const ut_txv_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_R].build;
}

uint64_t ut_txv_stat_port_frames(const ut_txv_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].frames;
}

uint64_t ut_txv_stat_exceed_frame_time(const ut_txv_ctx* ctx) {
  return ctx->session.port_user_stats.common.stat_exceed_frame_time;
}

uint32_t ut_txv_rtp_time_stamp(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.rtp_time_stamp;
}

/* ── periodic stats dump ──────────────────────────────────────────────── */

static int ut_txv_stat_lines;
static int ut_txv_stat_locked_lines;
static char ut_txv_stat_first_line[512];
static char ut_txv_stat_error_line[512];
static int ut_txv_stat_errs;
static const char* ut_txv_stat_needle;
static int ut_txv_stat_needle_lines;

static void ut_txv_stat_log_printer(enum mtl_log_level level, const char* format, ...) {
  char line[512];
  va_list args;

  if (rte_spinlock_is_locked(&ut_txv_stat_ctx->mgr.mutex[0])) ut_txv_stat_locked_lines++;
  va_start(args, format);
  (void)vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  if (!ut_txv_stat_lines++)
    snprintf(ut_txv_stat_first_line, sizeof(ut_txv_stat_first_line), "%s", line);
  if (level == MTL_LOG_LEVEL_ERR && !ut_txv_stat_errs++)
    snprintf(ut_txv_stat_error_line, sizeof(ut_txv_stat_error_line), "%s", line);
  if (ut_txv_stat_needle && strstr(line, ut_txv_stat_needle)) ut_txv_stat_needle_lines++;
}

static void ut_txv_stat_capture(ut_txv_ctx* ctx) {
  ut_txv_stat_ctx = ctx;
  ut_txv_stat_lines = 0;
  ut_txv_stat_locked_lines = 0;
  ut_txv_stat_first_line[0] = '\0';
  ut_txv_stat_error_line[0] = '\0';
  ut_txv_stat_errs = 0;
  ut_txv_stat_locked_frees = 0;
  mtl_set_log_printer(ut_txv_stat_log_printer);
}

static void ut_txv_stat_release(void) {
  mtl_set_log_printer(NULL);
  ut_txv_stat_ctx = NULL;
}

int ut_txv_run_sessions_stat(ut_txv_ctx* ctx, int* locked_lines) {
  ut_txv_stat_capture(ctx);
  tv_sessions_stat(&ctx->mgr);
  ut_txv_stat_release();
  *locked_lines = ut_txv_stat_locked_lines;
  return ut_txv_stat_lines;
}

int ut_txv_stat_locked_pool_frees(void) {
  return ut_txv_stat_locked_frees;
}

int ut_txv_run_detach(ut_txv_ctx* ctx) {
  ut_txv_stat_capture(ctx);
  tv_detach(&ctx->mgr, &ctx->session);
  ut_txv_stat_release();
  return ut_txv_stat_errs;
}

void ut_txv_set_trs_released(ut_txv_ctx* ctx, int port, uint64_t visit) {
  ctx->session.trs_released[port] = visit;
}

uint64_t ut_txv_trs_released(const ut_txv_ctx* ctx, int port) {
  return ctx->session.trs_released[port];
}

void ut_txv_set_slot_refused(ut_txv_ctx* ctx, uint8_t ports) {
  atomic_store(&ctx->mgr.trs_refused[ctx->session.idx], ports);
}

int ut_txv_migrated_slot_refused(const ut_txv_ctx* ctx) {
  return ctx->migrated_refused;
}

int ut_txv_slot_refused(const ut_txv_ctx* ctx) {
  return atomic_load((_Atomic uint8_t*)&ctx->mgr.trs_refused[0]);
}

int ut_txv_run_migrate(ut_txv_ctx* ctx) {
  struct st_tx_video_sessions_mgr* to = ut_txv_migration_target(ctx);
  if (!to) return -ENOMEM;

  ut_txv_stat_capture(ctx);
  ut_txv_migrate(ctx, to);
  ut_txv_stat_release();
  ctx->migrated_refused = atomic_load(&to->trs_refused[UT_TXV_MIGRATED_IDX]);
  ut_txv_migration_undo(ctx, to);
  return ut_txv_stat_errs;
}

const char* ut_txv_stat_first_log_line(void) {
  return ut_txv_stat_first_line;
}

const char* ut_txv_stat_error_log_line(void) {
  return ut_txv_stat_error_line;
}

void ut_txv_set_rl_vrx(ut_txv_ctx* ctx, uint64_t frames, uint64_t pkt0,
                       uint64_t late_ns) {
  struct st_tx_video_rl_stat* rl = &ctx->session.stat_rl;

  rl->vrx_frames += frames;
  rl->vrx_pkt0 += pkt0;
  rl->vrx_late_max_ns = RTE_MAX(rl->vrx_late_max_ns, late_ns);
}

void ut_txv_set_rl_queue_behind(ut_txv_ctx* ctx, uint64_t frames, uint64_t pads) {
  ctx->session.stat_rl.pre_arm_behind += frames;
  ctx->session.stat_rl.pads_left_out += pads;
}

int ut_txv_stat_err_lines(void) {
  return ut_txv_stat_errs;
}

void ut_txv_set_sch_avg_loop_ns(ut_txv_ctx* ctx, uint64_t ns) {
  mt_sch_instance(&ctx->impl, ctx->mgr.idx)->avg_ns_per_loop = ns;
}

void ut_txv_set_lead_ns(ut_txv_ctx* ctx, int64_t lead_ns) {
  ctx->session.lead_min_ns = lead_ns;
}

void ut_txv_add_epoch_drop(ut_txv_ctx* ctx, uint64_t epochs) {
  ctx->session.port_user_stats.common.stat_epoch_drop += epochs;
}

int64_t ut_txv_lead_ns(ut_txv_ctx* ctx) {
  return ctx->session.lead_min_ns;
}

long double ut_txv_pacing_frame_time(const ut_txv_ctx* ctx) {
  return ctx->session.pacing.frame_time;
}

int ut_txv_total_pkts(const ut_txv_ctx* ctx) {
  return ctx->session.st20_total_pkts;
}

unsigned int ut_txv_bulk(const ut_txv_ctx* ctx) {
  return ctx->session.bulk;
}

void ut_txv_set_sch_allow_sleep(ut_txv_ctx* ctx, bool allow_sleep) {
  mt_sch_instance(&ctx->impl, ctx->mgr.idx)->allow_sleep = allow_sleep;
}

void ut_txv_set_mgr_neighbour(ut_txv_ctx* ctx, ut_txv_ctx* other) {
  rte_spinlock_init(&ctx->mgr.mutex[1]);
  ctx->mgr.sessions[1] = other ? &other->session : NULL;
  ctx->mgr.max_idx = other ? 2 : 1;
}

int ut_txv_stat_lines_with(ut_txv_ctx* ctx, const char* needle) {
  int locked_lines;

  ut_txv_stat_needle = needle;
  ut_txv_stat_needle_lines = 0;
  ut_txv_run_sessions_stat(ctx, &locked_lines);
  ut_txv_stat_needle = NULL;
  return ut_txv_stat_needle_lines;
}

void ut_txv_set_stat_link_down_drops(ut_txv_ctx* ctx, int pkts) {
  ctx->session.stat_pkts_link_down_drop = pkts;
}

void ut_txv_set_stat_port_frames(ut_txv_ctx* ctx, uint64_t frames) {
  ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].frames = frames;
}

uint64_t ut_txv_stat_snapshot_port_frames(const ut_txv_ctx* ctx) {
  return ctx->session.stat_snapshot.common.port[MTL_SESSION_PORT_P].frames;
}

bool ut_txv_pkts_capable_chain(ut_txv_ctx* ctx, uint16_t nb_tx_desc, int total_pkts,
                               uint16_t frames_cnt, bool rtcp) {
  struct st_tx_video_session_impl* s = &ctx->session;

  ctx->impl.inf[MTL_PORT_P].nb_tx_desc = nb_tx_desc;
  ctx->impl.inf[MTL_PORT_P].tx_deep = nb_tx_desc == MT_DEV_TX_DESC_DEEP;
  s->ops.type = ST20_TYPE_FRAME_LEVEL;
  s->ops.num_port = 1;
  s->port_maps[MTL_SESSION_PORT_P] = MTL_PORT_P;
  s->st20_total_pkts = total_pkts;
  s->st20_frames_cnt = frames_cnt;
  s->ring_count = ST_TX_VIDEO_SESSIONS_RING_SIZE;
  if (rtcp)
    s->ops.flags |= ST20_TX_FLAG_ENABLE_RTCP;
  else
    s->ops.flags &= ~ST20_TX_FLAG_ENABLE_RTCP;
  return tv_pkts_capable_chain(&ctx->impl, s);
}

static int ut_txv_rtcp_mempool_init(ut_txv_ctx* ctx, unsigned int* hdr_size,
                                    unsigned int* chain_size) {
  struct st_tx_video_session_impl* s = &ctx->session;
  int ret = tv_mempool_init(&ctx->impl, &ctx->mgr, s, false);

  if (ret < 0) return ret;
  *hdr_size = s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]->size;
  if (chain_size) *chain_size = s->mbuf_mempool_chain->size;
  return tv_mempool_free(s);
}

int ut_txv_rtcp_mempool_sizes(ut_txv_ctx* ctx, uint16_t nb_tx_desc,
                              uint16_t rtcp_buffer_size, unsigned int* hdr_size,
                              unsigned int* chain_size) {
  struct st_tx_video_session_impl* s = &ctx->session;

  ctx->impl.inf[MTL_PORT_P].nb_tx_desc = nb_tx_desc;
  ctx->impl.inf[MTL_PORT_P].tx_deep = nb_tx_desc == MT_DEV_TX_DESC_DEEP;
  s->ops.type = ST20_TYPE_FRAME_LEVEL;
  s->ops.num_port = 1;
  s->ops.flags |= ST20_TX_FLAG_ENABLE_RTCP;
  s->ops.rtcp.buffer_size = rtcp_buffer_size;
  s->port_maps[MTL_SESSION_PORT_P] = MTL_PORT_P;
  s->ring_count = ST_TX_VIDEO_SESSIONS_RING_SIZE;
  s->bulk = RTE_MIN(4, ST_SESSION_MAX_BULK);
  s->st20_pkt_size = 1262;
  s->socket_id = (int)rte_socket_id();
  return ut_txv_rtcp_mempool_init(ctx, hdr_size, chain_size);
}

int ut_txv_rtcp_recovery_mempool_sizes(ut_txv_ctx* ctx, uint16_t nb_tx_desc,
                                       uint16_t rtcp_buffer_size, unsigned int* hdr_size,
                                       uint16_t* rtcp_ring,
                                       unsigned int* recovery_hdr_size) {
  struct st_tx_video_session_impl* s = &ctx->session;
  int ret = ut_txv_rtcp_mempool_sizes(ctx, nb_tx_desc, rtcp_buffer_size, hdr_size, NULL);

  if (ret < 0) return ret;
  ret = tv_init_rtcp(&ctx->impl, &ctx->mgr, s);
  if (ret < 0) return ret;
  *rtcp_ring = ut_txv_rtcp_ring;
  ret = ut_txv_rtcp_mempool_init(ctx, recovery_hdr_size, NULL);
  tv_uinit_rtcp(s);
  return ret;
}

int ut_txv_recovery_setup(ut_txv_ctx* ctx, int num_port) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->ops.num_port = num_port;
  s->ops.type = ST20_TYPE_FRAME_LEVEL;
  s->ops.notify_event = ut_txv_notify_event;
  s->tx_mono_pool = true;
  s->tx_no_chain = true;
  s->active = true;
  /* a frame of 1080p GPM, for tv_rl_bps(), whose pkts are on their way */
  s->st20_pkt_size = 1262;
  s->st20_total_pkts = 4320;
  s->st20_frames = &ctx->recovery_frame;
  s->st20_frames_cnt = 1;
  s->st20_fb_size = UT_TXV_FRAME_SIZE;
  ctx->recovery_frame.priv = s;
  ctx->recovery_frame.addr = ctx->recovery_data;
  rte_atomic32_set(&ctx->recovery_frame.refcnt, 1);
  for (int p = 0; p < num_port; p++) {
    s->port_maps[p] = (enum mtl_port)p;
    /* tags: the mocks only compare them */
    ctx->impl.inf[p].tx_mbuf_pool = (struct rte_mempool*)&ctx->trim_pad_tag;
    s->pad[p][ST20_PKT_TYPE_NORMAL] = (struct rte_mbuf*)&ctx->trim_pad_tag;
    for (int q = 0; q < 2; q++) ctx->recovery_queue[p][q].txq = &ctx->recovery_txq[p][q];
    s->queue[p] = &ctx->recovery_queue[p][0];
    s->last_burst_succ_time_tsc[p] = ctx->mock_tsc_ns;
  }
  return 0;
}

int ut_txv_recovery_frame_refcnt(const ut_txv_ctx* ctx) {
  return rte_atomic32_read(&ctx->recovery_frame.refcnt);
}

bool ut_txv_recovery_session_dead(const ut_txv_ctx* ctx) {
  const struct st_tx_video_session_impl* s = &ctx->session;
  return !s->active && s->port_user_stats.common.stat_unrecoverable_error;
}

int ut_txv_recovery_fatal_events(const ut_txv_ctx* ctx) {
  return ctx->fatal_events;
}

int ut_txv_recovery_recovered_events(const ut_txv_ctx* ctx) {
  return ctx->recovery_events;
}

void ut_txv_recovery_set_queue_bps(ut_txv_ctx* ctx, int leg, uint64_t bps) {
  ctx->recovery_txq[leg][0].bps = bps;
}

void ut_txv_recovery_set_left_bps(ut_txv_ctx* ctx, int leg, uint64_t bps) {
  ctx->recovery_left_bps[leg] = bps;
}

void ut_txv_recovery_set_tsc_on_rl_port(ut_txv_ctx* ctx, int leg) {
  ctx->impl.inf[leg].tx_pacing_way = ST21_TX_PACING_WAY_RL;
  ctx->session.pacing_way[leg] = ST21_TX_PACING_WAY_TSC;
}

uint64_t ut_txv_recovery_queue_bps(const ut_txv_ctx* ctx, int leg) {
  const struct mt_txq_entry* queue = ctx->session.queue[leg];
  return queue && queue->txq ? queue->txq->bps : 0;
}

uint64_t ut_txv_txq_get_bps(const ut_txv_ctx* ctx) {
  return ctx->txq_get_bytes_per_sec;
}

void ut_txv_recovery_set_flush_ret(ut_txv_ctx* ctx, int leg, int ret) {
  ctx->recovery_flush_ret[leg] = ret;
}

static void ut_txv_count_recovery_warns(enum mtl_log_level level, const char* format,
                                        ...) {
  (void)format;
  if (level == MTL_LOG_LEVEL_WARNING) ut_txv_recovery_ctx->recovery_warns++;
}

void ut_txv_set_rl_tail(ut_txv_ctx* ctx, int leg, bool tail, long double drained) {
  ctx->session.trs_rl_tail[leg] = tail;
  ctx->session.trs_rl_drained[leg] = drained;
}

bool ut_txv_rl_tail(const ut_txv_ctx* ctx, int leg, long double* drained) {
  if (drained) *drained = ctx->session.trs_rl_drained[leg];
  return ctx->session.trs_rl_tail[leg];
}

int ut_txv_recovery_own_pools(ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->tx_mono_pool = false;
  s->socket_id = (int)rte_socket_id();
  for (int p = 0; p < s->ops.num_port; p++) ctx->impl.inf[p].nb_tx_desc = 256;
  ctx->recovery_owned_pools = true;
  int ret = tv_mempool_init(&ctx->impl, &ctx->mgr, s, false);
  if (ret < 0) return ret;
  ctx->recovery_null_pools = 0; /* only a recovery counts */
  snprintf(ctx->recovery_first_pool, sizeof(ctx->recovery_first_pool), "%s",
           s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]->name);
  return 0;
}

int ut_txv_recovery_hold_mbufs(ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;

  for (int p = 0; p < s->ops.num_port; p++) {
    if (ctx->recovery_held_cnt >= UT_TXV_RECOVERY_HOLD_MAX) return -ENOSPC;
    struct rte_mbuf* m = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[p]);
    if (!m) return -ENOMEM;
    ctx->recovery_held[ctx->recovery_held_cnt++] = m;
  }
  return 0;
}

void ut_txv_recovery_release_mbufs(ut_txv_ctx* ctx) {
  for (int i = 0; i < ctx->recovery_held_cnt; i++)
    rte_pktmbuf_free(ctx->recovery_held[i]);
  ctx->recovery_held_cnt = 0;
}

bool ut_txv_recovery_first_pool_alive(const ut_txv_ctx* ctx) {
  return rte_mempool_lookup(ctx->recovery_first_pool) != NULL;
}

bool ut_txv_recovery_pool_replaced(const ut_txv_ctx* ctx) {
  struct rte_mempool* pool = ctx->session.mbuf_mempool_hdr[MTL_SESSION_PORT_P];
  return pool && strcmp(pool->name, ctx->recovery_first_pool);
}

bool ut_txv_recovery_pools_set(const ut_txv_ctx* ctx) {
  const struct st_tx_video_session_impl* s = &ctx->session;
  for (int i = 0; i < s->ops.num_port; i++)
    if (!s->mbuf_mempool_hdr[i]) return false;
  return true;
}

int ut_txv_recovery_null_pools(const ut_txv_ctx* ctx) {
  return ctx->recovery_null_pools;
}

int ut_txv_recovery_live_pool_frees(const ut_txv_ctx* ctx) {
  return ctx->recovery_live_pool_frees;
}

void ut_txv_recovery_set_sh_info(ut_txv_ctx* ctx, uint16_t cur, int others) {
  struct st_frame_trans* frame = &ctx->recovery_frame;

  ctx->session.tx_no_chain = false;
  for (int i = 0; i < ut_txv_frame_sh_info_max(); i++) {
    frame->sh_info[i].free_cb = tv_frame_free_cb;
    frame->sh_info[i].fcb_opaque = frame;
    rte_mbuf_ext_refcnt_set(&frame->sh_info[i], i && i <= others ? 1 : 0);
  }
  frame->sh_cur = &frame->sh_info[0];
  rte_mbuf_ext_refcnt_set(&frame->sh_info[0], cur);
}

void ut_txv_recovery_set_direct_chain(ut_txv_ctx* ctx) {
  ctx->session.tx_direct_chain = true;
}

uint16_t ut_txv_recovery_sh_cur_count(const ut_txv_ctx* ctx) {
  return rte_mbuf_ext_refcnt_read(ctx->recovery_frame.sh_cur);
}

bool ut_txv_recovery_frame_retired(const ut_txv_ctx* ctx) {
  return ctx->recovery_frame.sh_cur != &ctx->recovery_frame.sh_info[0];
}

int ut_txv_frame_sh_info_max(void) {
  return (int)RTE_DIM(((struct st_frame_trans*)NULL)->sh_info);
}

int ut_txv_recovery_txq_gets(const ut_txv_ctx* ctx) {
  return ctx->txq_get_calls;
}

void ut_txv_recovery_fail_txq_get(ut_txv_ctx* ctx) {
  ctx->recovery_no_txq = true;
}

void ut_txv_recovery_fail_create(ut_txv_ctx* ctx, int nth) {
  ctx->recovery_create_fail = nth;
}

void ut_txv_recovery_set_ext_frame(ut_txv_ctx* ctx, void* buf, void* rearm_buf) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans* frame = &ctx->recovery_frame;

  s->ops.flags |= ST20_TX_FLAG_EXT_FRAME;
  frame->flags = ST_FT_FLAG_EXT;
  frame->addr = buf;
  frame->iova = (rte_iova_t)(uintptr_t)buf;
  frame->link_held = true;
  ctx->handle.parent = &ctx->impl;
  ctx->handle.type = MT_HANDLE_TX_VIDEO;
  ctx->handle.impl = s;
  ctx->rearm_buf = rearm_buf;
  ctx->rearm_ret = -ECANCELED;
  ctx->recovery_ext_check = true;
}

void ut_txv_recovery_set_link_held(ut_txv_ctx* ctx, uint8_t link_pins) {
  struct st_frame_trans* f = &ctx->recovery_frame;
  int cur = f->sh_cur ? (int)(f->sh_cur - f->sh_info) : 0;

  f->link_held = true;
  f->sh_pins[cur] = link_pins;
}

void ut_txv_link_release_held(ut_txv_ctx* ctx) {
  tv_link_release_held(&ctx->session);
}

uint8_t ut_txv_recovery_link_pins(const ut_txv_ctx* ctx) {
  const struct st_frame_trans* f = &ctx->recovery_frame;
  int cur = f->sh_cur ? (int)(f->sh_cur - f->sh_info) : 0;

  return f->sh_pins[cur];
}

bool ut_txv_recovery_link_held(const ut_txv_ctx* ctx) {
  return ctx->recovery_frame.link_held;
}

int ut_txv_recovery_done_refcnt(const ut_txv_ctx* ctx) {
  return ctx->recovery_done_refcnt;
}

void* ut_txv_recovery_done_addr(const ut_txv_ctx* ctx) {
  return ctx->recovery_done_addr;
}

void* ut_txv_recovery_done_saved_addr(const ut_txv_ctx* ctx) {
  return ctx->recovery_done_saved_addr;
}

bool ut_txv_recovery_done_link_held(const ut_txv_ctx* ctx) {
  return ctx->recovery_done_link_held;
}

static int ut_txv_recovery_count_pacing(struct mtl_main_impl* impl,
                                        struct st_tx_video_session_impl* s,
                                        enum mtl_session_port s_port) {
  struct ut_txv_ctx* ctx = (struct ut_txv_ctx*)impl;
  (void)s;
  (void)s_port;
  ctx->recovery_pacing_calls++;
  return MTL_TASKLET_ALL_DONE;
}

int ut_txv_recovery_run_transmitter(ut_txv_ctx* ctx, bool pending_p, bool pending_r) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_video_transmitter_impl trs = {.parent = &ctx->impl, .mgr = &ctx->mgr};

  ctx->recovery_pacing_calls = 0;
  s->tx_queue_recovery_pending[MTL_SESSION_PORT_P] = pending_p;
  s->tx_queue_recovery_pending[MTL_SESSION_PORT_R] = pending_r;
  for (int p = 0; p < s->ops.num_port; p++) {
    ut_txv_set_way(s, p, ST21_TX_PACING_WAY_TSC);
    s->pacing_burst[p] = ut_txv_recovery_count_pacing;
  }
  ut_txv_recovery_ctx = ctx;
  video_trs_tasklet_handler(&trs);
  video_trs_tasklet_handler(&trs);
  ut_txv_recovery_ctx = NULL;
  return ctx->recovery_pacing_calls;
}

int ut_txv_recover(ut_txv_ctx* ctx, int leg) {
  enum mtl_log_level level = mt_get_log_global_level();

  ut_txv_recovery_ctx = ctx;
  mt_set_log_global_level(MTL_LOG_LEVEL_WARNING);
  mtl_set_log_printer(ut_txv_count_recovery_warns);
  int ret = tv_queue_fatal_error(&ctx->impl, &ctx->session, leg);
  mtl_set_log_printer(NULL);
  mt_set_log_global_level(level);
  ut_txv_recovery_ctx = NULL;
  return ret;
}

int ut_txv_recovery_warns(const ut_txv_ctx* ctx) {
  return ctx->recovery_warns;
}

int ut_txv_recovery_flushes(const ut_txv_ctx* ctx, int leg) {
  return ctx->recovery_flushes[leg];
}

int ut_txv_recovery_fallback_flushes(const ut_txv_ctx* ctx, int leg) {
  return ctx->recovery_fallback_flushes[leg];
}

int ut_txv_recovery_done_cleanups(const ut_txv_ctx* ctx, int leg) {
  return ctx->recovery_done_cleanups[leg];
}

/* ── builder and transmitter over modeled NIC rings ───────────────────── */

static struct rte_mempool* ut_txv_pipe_pool(unsigned int n, uint16_t priv_size,
                                            uint16_t data_room) {
  static unsigned int pool_idx;
  char name[RTE_MEMPOOL_NAMESIZE];

  (void)snprintf(name, sizeof(name), "ut_txv_pipe_%u", pool_idx++);
  return rte_pktmbuf_pool_create(name, n, 0, priv_size, RTE_PKTMBUF_HEADROOM + data_room,
                                 (int)rte_socket_id());
}

static int ut_txv_pipe_hold(struct ut_txv_ctx* ctx, struct rte_mempool* pool,
                            unsigned int n) {
  for (unsigned int i = 0; i < n; i++) {
    if (ctx->pipe_held_cnt >= UT_TXV_PIPE_HOLD_MAX) return -ENOSPC;
    struct rte_mbuf* m = rte_pktmbuf_alloc(pool);
    if (!m) return -ENOMEM;
    ctx->pipe_held[ctx->pipe_held_cnt++] = m;
  }
  return 0;
}

static int ut_txv_pipe_pools(struct ut_txv_ctx* ctx, const struct ut_txv_pipe_case* c) {
  struct st_tx_video_session_impl* s = &ctx->session;
  uint16_t hdr_room = s->tx_no_chain ? s->st20_pkt_size
                                     : sizeof(struct st_rfc4175_video_hdr) +
                                           sizeof(struct st20_rfc4175_extra_rtp_hdr);

  if (!c->hdr_pool[MTL_SESSION_PORT_P])
    return tv_mempool_init(&ctx->impl, &ctx->mgr, s, false);
  for (int i = 0; i < c->num_port; i++) {
    s->mbuf_mempool_hdr[i] =
        ut_txv_pipe_pool(c->hdr_pool[i], sizeof(struct mt_muf_priv_data), hdr_room);
    if (!s->mbuf_mempool_hdr[i] ||
        ut_txv_pipe_hold(ctx, s->mbuf_mempool_hdr[i], c->hold) < 0)
      return -ENOMEM;
  }
  if (s->tx_no_chain) return 0;
  s->mbuf_mempool_chain = ut_txv_pipe_pool(c->chain_pool, 0, 0);
  if (!s->mbuf_mempool_chain || ut_txv_pipe_hold(ctx, s->mbuf_mempool_chain, c->hold) < 0)
    return -ENOMEM;
  if (!c->linesize_pad) return 0;
  s->mbuf_mempool_copy_chain = ut_txv_pipe_pool(c->copy_pool, 0, s->st20_pkt_len);
  if (!s->mbuf_mempool_copy_chain ||
      ut_txv_pipe_hold(ctx, s->mbuf_mempool_copy_chain, c->hold) < 0)
    return -ENOMEM;
  return 0;
}

static int ut_txv_pipe_lines_ready(void* priv, uint16_t frame_idx,
                                   struct st20_tx_slice_meta* meta) {
  struct ut_txv_ctx* ctx = priv;
  (void)frame_idx;
  meta->lines_ready = ctx->pipe_case.slice_lines;
  return 0;
}

void ut_txv_pipe_set_slice_lines(ut_txv_ctx* ctx, uint16_t lines) {
  ctx->pipe_case.slice_lines = lines;
}

int ut_txv_pipe_setup(ut_txv_ctx* ctx, const struct ut_txv_pipe_case* c) {
  static unsigned int ring_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st20_tx_ops* ops = &s->ops;
  char name[RTE_RING_NAMESIZE];

  ops->type = c->slice_lines ? ST20_TYPE_SLICE_LEVEL : ST20_TYPE_FRAME_LEVEL;
  ops->query_frame_lines_ready = ut_txv_pipe_lines_ready;
  ops->fmt = ST20_FMT_YUV_422_10BIT;
  ops->packing = ST20_PACKING_BPM;
  ops->width = c->width;
  ops->height = c->height;
  ops->fps = ST_FPS_P59_94;
  ops->num_port = c->num_port;
  ops->framebuff_cnt = c->frames_cnt;
  ops->notify_event = ut_txv_notify_event;
  if (c->ext) ops->flags |= ST20_TX_FLAG_EXT_FRAME;
  if (c->frames_cnt > UT_TXV_PIPE_FRAMES_MAX) return -EINVAL;
  ctx->pipe_case = *c;
  if (!ctx->pipe_case.wire_ns) ctx->pipe_case.wire_ns = 1;
  ut_txv_pipe_set_flag_delay(ctx, 0);
  if (st20_get_pgroup(ops->fmt, &s->st20_pg) < 0) return -EINVAL;
  if (st_get_fps_timing(ops->fps, &s->fps_tm) < 0) return -EINVAL;
  s->st20_linesize = ops->width * s->st20_pg.size / s->st20_pg.coverage;
  s->st20_frame_size = s->st20_linesize * ops->height;
  s->st20_linesize += c->linesize_pad;
  s->st20_fb_size = s->st20_linesize * ops->height;
  s->st20_frames_cnt = c->frames_cnt;
  if (tv_init_pkt(&ctx->impl, s, ops, NULL) < 0) return -EINVAL;
  s->st21_vrx_narrow = 8;
  s->bulk = RTE_MIN(4, ST_SESSION_MAX_BULK);
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  s->ring_count = ST_TX_VIDEO_SESSIONS_RING_SIZE;
  while (s->ring_count > (unsigned int)s->st20_total_pkts) s->ring_count /= 2;
  s->tx_no_chain = c->copy;
  s->socket_id = (int)rte_socket_id();
  s->tx_hang_detect_time_thresh = UINT64_MAX;
  ctx->impl.pkt_udp_suggest_max_size = MTL_UDP_MAX_BYTES;
  if (c->shared_txq) ctx->impl.user_para.flags |= MTL_FLAG_SHARED_TX_QUEUE;
  for (int i = 0; i < c->num_port; i++) {
    struct mt_interface* inf = &ctx->impl.inf[i];
    inf->nb_tx_desc = c->nb_tx_desc[i];
    inf->tx_deep = !c->user_nb_tx_desc && c->nb_tx_desc[i] == MT_DEV_TX_DESC_DEEP;
    inf->drv_info.drv_type =
        c->igc ? MT_DRV_IGC : (c->iavf ? MT_DRV_IAVF : MT_DRV_DEFAULT);
    inf->dev_info.default_txconf.tx_rs_thresh =
        c->zero_rs_thresh ? 0 : UT_TXV_PIPE_RS_THRESH;
    inf->ptp_get_time_fn = ut_txv_ptp_time_fn;
    s->port_maps[i] = (enum mtl_port)i;
    if (c->tsn) {
      ut_txv_set_way(s, i, ST21_TX_PACING_WAY_TSN);
      inf->tx_dynfield_offset = offsetof(struct rte_mbuf, dynfield1);
    } else {
      ut_txv_set_way(s, i, c->ptp ? ST21_TX_PACING_WAY_PTP : ST21_TX_PACING_WAY_TSC);
    }
    ctx->pipe_ring[i] = ut_txr_create((enum ut_txr_mode)c->ring_mode, c->nb_tx_desc[i],
                                      UT_TXV_PIPE_RS_THRESH, c->free_thresh,
                                      c->hung[i] ? UT_TXR_HUNG : ctx->pipe_case.wire_ns);
    (void)snprintf(name, sizeof(name), "ut_txv_pipe_%u", ring_idx++);
    s->ring[i] =
        rte_ring_create(name, s->ring_count, s->socket_id, RING_F_SP_ENQ | RING_F_SC_DEQ);
    if (!ctx->pipe_ring[i] || !s->ring[i]) return -ENOMEM;
    s->queue[i] = &ctx->pipe_queue[i];
    st_video_trs_select_pacing_burst(s, i);
  }
  s->tx_direct_chain = tv_tx_direct_chain(&ctx->impl, s);
  s->reclaim.enabled = c->reclaim;
  tv_init_pacing(&ctx->impl, s);
  if (tv_select_pacing_bursts(s) < 0) return -EINVAL;
  if (ut_txv_pipe_pools(ctx, c) < 0) return -ENOMEM;
  /* the pad a TX queue recovery flushes the other legs with */
  ctx->pipe_pad_pool = ut_txv_pipe_pool(c->num_port, 0, 0);
  if (!ctx->pipe_pad_pool) return -ENOMEM;
  for (int i = 0; i < c->num_port; i++) {
    s->pad[i][ST20_PKT_TYPE_NORMAL] = rte_pktmbuf_alloc(ctx->pipe_pad_pool);
    if (!s->pad[i][ST20_PKT_TYPE_NORMAL]) return -ENOMEM;
  }
  if (tv_frames_alloc(&ctx->impl, s) < 0) return -ENOMEM;
  for (int i = 0; c->ext && i < c->frames_cnt; i++) {
    if (i >= UT_TXV_PIPE_EXT_MAX) return -EINVAL;
    ctx->pipe_ext_buf[i] = rte_zmalloc("ut_txv_pipe_ext", s->st20_fb_size, 0);
    if (!ctx->pipe_ext_buf[i]) return -ENOMEM;
  }
  ctx->pipe_on = true;
  return 0;
}

void ut_txv_pipe_hang(ut_txv_ctx* ctx, int leg) {
  ut_txr_set_drain_ns(ctx->pipe_ring[leg], UT_TXR_HUNG);
}

static void ut_txv_pipe_note(struct ut_txv_ctx* ctx) {
  int code = -ctx->session.stat_build_ret_code;

  if (!ctx->pipe_first_alloc_fail &&
      (code == STI_FRAME_PKT_ALLOC_FAIL || code == STI_FRAME_PKT_ALLOC_CHAIN_FAIL ||
       code == STI_FRAME_PKT_ALLOC_R_FAIL ||
       ctx->session.port_user_stats.stat_pkts_chain_realloc_fail))
    ctx->pipe_first_alloc_fail = ctx->pipe_step;
}

static void ut_txv_pipe_frame_start(struct ut_txv_ctx* ctx) {
  const struct st_tx_video_pacing* pacing = &ctx->session.pacing;

  if (ctx->pipe_epoch_seen && pacing->cur_epochs <= ctx->pipe_last_epoch)
    ctx->pipe_epoch_repeats++;
  ctx->pipe_epoch_seen = true;
  ctx->pipe_last_epoch = pacing->cur_epochs;
  if (pacing->tsc_time_frame_start <= ctx->mock_tsc_ns) ctx->pipe_late_starts++;
}

/* what a free would find now; it holds the session's lock, so between two visits */
static void ut_txv_pipe_check_drained(struct ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;
  uint64_t want = ctx->pipe_frames_asked * s->st20_total_pkts;

  if (!ctx->pipe_drain_on) return;
  bool drained = tv_drained(s);
  s->ops.get_next_frame = ut_txv_get_next_frame; /* the session goes on */
  if (!drained) return;
  ctx->pipe_drain.drained++;
  for (int i = 0; i < s->ops.num_port; i++) {
    if (ctx->pipe_accepted[i] < want) ctx->pipe_drain.pkts_left++;
    if (ctx->pipe_case.tsn &&
        ut_txv_ptp_time_fn(&ctx->impl, s->port_maps[i]) < ctx->pipe_last_ptp[i])
      ctx->pipe_drain.before_launch++;
  }
}

void ut_txv_pipe_set_wire_ns(ut_txv_ctx* ctx, int leg, uint64_t ns) {
  ut_txr_set_drain_ns(ctx->pipe_ring[leg], ns);
}

void ut_txv_pipe_watch_drained(ut_txv_ctx* ctx) {
  ctx->pipe_drain_on = ctx->pipe_link_mode = true;
}

struct ut_tx_drain_watch ut_txv_pipe_drain_watch(const ut_txv_ctx* ctx) {
  return ctx->pipe_drain;
}

void ut_txv_set_ptp_offset(ut_txv_ctx* ctx, int port, int64_t offset_ns) {
  ctx->mock_ptp_offset_ns[port] = offset_ns;
}

void ut_txv_pipe_run(ut_txv_ctx* ctx, uint64_t duration_ns, uint64_t step_ns) {
  struct st_tx_video_session_impl* s = &ctx->session;
  uint64_t end = ctx->mock_tsc_ns + duration_ns;

  ut_txv_active_burst_ctx = ctx;
  while (ctx->mock_tsc_ns < end && !ctx->pipe_first_alloc_fail &&
         (!ctx->pipe_first_burst_fail || ctx->pipe_link_mode)) {
    ctx->pipe_step++;
    for (int i = 0; i < s->ops.num_port; i++) {
      if (!ctx->pipe_flag_at[i] || ctx->mock_tsc_ns < ctx->pipe_flag_at[i]) continue;
      ctx->pipe_flag_at[i] = 0;
      ut_txv_set_link_down(ctx, mt_port_logic2phy(s->port_maps, i),
                           ctx->pipe_flag_down[i]);
    }
    uint64_t asked = ctx->pipe_frames_asked;
    ut_txv_tasklet_handler(&ctx->mgr);
    if (ctx->pipe_frames_asked != asked) ut_txv_pipe_frame_start(ctx);
    ut_txv_pipe_note(ctx);
    ut_txv_pipe_check_drained(ctx);
    if (s->stat_build_ret_code == -STI_FRAME_APP_ERR_TX_FRAME) {
      ctx->pipe_first_frame_busy = ctx->pipe_step;
      break; /* the builder errs on each later try */
    }
    for (int i = 0; s->active && i < s->ops.num_port; i++) {
      if (s->tx_queue_recovery_pending[i]) {
        s->tx_queue_recovery_pending[i] = false;
        ctx->pipe_recoveries++;
        tv_queue_fatal_error(&ctx->impl, s, (enum mtl_session_port)i);
        continue;
      }
      s->pacing_burst[i](&ctx->impl, s, (enum mtl_session_port)i);
      ut_txv_pipe_check_drained(ctx);
    }
    ut_txv_advance(ctx, step_ns);
  }
  ut_txv_active_burst_ctx = NULL;
}

static struct mt_txq_entry* ut_txv_pipe_new_queue(struct ut_txv_ctx* ctx,
                                                  enum mtl_port port) {
  const struct ut_txv_pipe_case* c = &ctx->pipe_case;
  int leg = (int)port;

  if (ctx->pipe_dead_cnt >= UT_TXV_PIPE_DEAD_MAX) return NULL;
  struct ut_txr* r = ut_txr_create((enum ut_txr_mode)c->ring_mode, c->nb_tx_desc[leg],
                                   UT_TXV_PIPE_RS_THRESH, c->free_thresh, c->wire_ns);
  if (!r) return NULL;
  /* what the dead ring still holds never leaves */
  for (int i = 0; i < ctx->session.st20_frames_cnt; i++) {
    if (ut_txr_unsent_range(ctx->pipe_ring[leg], ctx->session.st20_frames[i].addr,
                            ctx->session.st20_fb_size, ctx->mock_tsc_ns))
      ctx->pipe_taken[i][leg] = 0;
  }
  ctx->pipe_dead[ctx->pipe_dead_cnt++] = ctx->pipe_ring[leg];
  ctx->pipe_ring[leg] = r;
  return &ctx->pipe_queue[leg];
}

/* the count on each sh_info of each frame but sh_cur */
static void ut_txv_pipe_sh_info_update(struct st_tx_video_session_impl* s, int16_t v) {
  for (uint16_t i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    for (int j = 0; j < ST_FT_SH_INFO_MAX; j++)
      if (&frame->sh_info[j] != frame->sh_cur)
        rte_mbuf_ext_refcnt_update(&frame->sh_info[j], v);
  }
}

void ut_txv_pipe_hold_sh_info(ut_txv_ctx* ctx) {
  ut_txv_pipe_sh_info_update(&ctx->session, 1);
  ctx->pipe_sh_info_held = true;
}

int ut_txv_pipe_teardown(ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;
  int ret;

  tv_frames_build_drop(s);
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    if (s->ring[i]) {
      ut_ring_drain(s->ring[i]);
      rte_ring_free(s->ring[i]);
      s->ring[i] = NULL;
    }
    if (s->inflight[i][0]) rte_pktmbuf_free_bulk(s->inflight[i], s->bulk);
    s->inflight[i][0] = NULL;
    for (unsigned int j = 0; j < s->trs_inflight_num[i]; j++)
      rte_pktmbuf_free(s->trs_inflight[i][s->trs_inflight_idx[i] + j]);
    s->trs_inflight_num[i] = 0;
    ut_txr_destroy(ctx->pipe_ring[i]);
    ctx->pipe_ring[i] = NULL;
    s->queue[i] = NULL;
    ut_txv_pipe_free_built(ctx, i, ctx->pipe_built_cnt[i] - ctx->pipe_built_freed[i]);
    rte_pktmbuf_free(s->pad[i][ST20_PKT_TYPE_NORMAL]);
    s->pad[i][ST20_PKT_TYPE_NORMAL] = NULL;
  }
  for (int i = 0; i < ctx->pipe_dead_cnt; i++) ut_txr_destroy(ctx->pipe_dead[i]);
  ctx->pipe_dead_cnt = 0;
  rte_mempool_free(ctx->pipe_pad_pool);
  ctx->pipe_pad_pool = NULL;
  for (int i = 0; i < ctx->pipe_held_cnt; i++) rte_pktmbuf_free(ctx->pipe_held[i]);
  ctx->pipe_held_cnt = 0;
  if (ctx->pipe_sh_info_held) ut_txv_pipe_sh_info_update(s, -1);
  ctx->pipe_sh_info_held = false;
  for (uint16_t i = 0; s->st20_frames && i < s->st20_frames_cnt; i++) {
    for (int j = 0; j < ST_FT_SH_INFO_MAX; j++)
      tv_frame_drop_slot_pins(&s->st20_frames[i], j, UINT8_MAX);
  }
  tv_frames_free(s);
  /* the array and frame buffers a ut_txv_pipe_free_frames() left to hung rings, freed now
   */
  if (ut_txv_frames_watch && !ut_txv_frames_watch_freed) {
    struct st_frame_trans* frames = ut_txv_frames_watch;
    for (int i = 0; i < ut_txv_frames_watch_cnt; i++) {
      if (frames[i].addr && (frames[i].flags & ST_FT_FLAG_RTE_MALLOC))
        mt_rte_free(frames[i].addr);
    }
    mt_rte_free(ut_txv_frames_watch);
  }
  ut_txv_frames_watch = NULL;
  ut_txv_frames_watch_cnt = 0;
  for (int i = 0; i < UT_TXV_PIPE_EXT_MAX; i++) {
    rte_free(ctx->pipe_ext_buf[i]);
    ctx->pipe_ext_buf[i] = NULL;
  }
  ret = tv_mempool_free(s);
  ctx->pipe_on = false;
  return ret;
}

static void ut_txv_pipe_flag(struct ut_txv_ctx* ctx, int leg, bool up) {
  ctx->pipe_link_mode = true;
  ctx->pipe_flag_down[leg] = !up;
  ctx->pipe_flag_at[leg] = ctx->mock_tsc_ns + ctx->pipe_flag_delay_ns;
  if (up) ctx->pipe_stale_at_up[leg] = ut_txr_in_use(ctx->pipe_ring[leg]);
}

void ut_txv_pipe_set_socket(ut_txv_ctx* ctx, int leg, bool refuse) {
  enum mtl_port port = mt_port_logic2phy(ctx->session.port_maps, leg);

  ctx->impl.user_para.pmd[port] = MTL_PMD_KERNEL_SOCKET;
  ctx->pipe_link_mode = true;
  ctx->pipe_refuse[leg] = refuse;
}

void ut_txv_pipe_refuse(ut_txv_ctx* ctx, int leg, int err) {
  ut_txv_pipe_set_socket(ctx, leg, err != 0);
  ctx->pipe_refuse_err[leg] = err;
}

int ut_txv_pipe_recovery_events(const ut_txv_ctx* ctx) {
  return ctx->recovery_events;
}

void ut_txv_pipe_set_link(ut_txv_ctx* ctx, int leg, bool up) {
  ut_txv_pipe_flag(ctx, leg, up);
  if (up)
    ut_txr_resume(ctx->pipe_ring[leg], ctx->pipe_case.wire_ns, ctx->mock_tsc_ns);
  else
    ut_txr_set_drain_ns(ctx->pipe_ring[leg], UT_TXR_HUNG);
}

uint64_t ut_txv_pipe_run_to_next_frame(ut_txv_ctx* ctx, uint64_t step_ns,
                                       uint64_t* pkt0_tsc) {
  uint64_t asked = ctx->pipe_frames_asked;

  while (ctx->pipe_frames_asked == asked) ut_txv_pipe_run(ctx, step_ns, step_ns);
  *pkt0_tsc = ctx->session.pacing.tsc_time_frame_start;
  return ctx->mock_tsc_ns;
}

void ut_txv_pipe_set_link_up_dead(ut_txv_ctx* ctx, int leg) {
  ut_txv_pipe_flag(ctx, leg, true);
}

void ut_txv_pipe_set_flag_delay(ut_txv_ctx* ctx, uint64_t ns) {
  ctx->pipe_flag_delay_ns = ns ? ns : (uint64_t)MT_ADMIN_LINK_POLL_US * NS_PER_US;
}

bool ut_txv_pipe_free_frames(ut_txv_ctx* ctx) {
  ut_txv_frames_watch = ctx->session.st20_frames;
  ut_txv_frames_watch_cnt = ctx->session.st20_frames_cnt;
  ut_txv_frames_watch_freed = false;
  tv_frames_free(&ctx->session);
  return ut_txv_frames_watch_freed;
}

int ut_txv_pipe_uinit_ring_holds_freed(ut_txv_ctx* ctx, int leg, bool* kept,
                                       bool* fatal_marked) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans* frames = s->st20_frames;
  void* addr[UT_TXV_PIPE_FRAMES_MAX];
  int n = RTE_MIN(s->st20_frames_cnt, UT_TXV_PIPE_FRAMES_MAX), held = 0;
  size_t len = s->st20_fb_size;

  for (int i = 0; i < n; i++) addr[i] = frames[i].addr;
  ctx->pipe_flush_ret[leg] = -EBUSY;
  ctx->pipe_queue_fatal[leg] = 0;
  ut_txv_active_burst_ctx = ctx;
  ut_txv_stop_ctx = ctx;
  tv_frames_build_drop(s);
  tv_frames_hold(s);
  st_tx_video_transmitter_state_cleanup(s);
  tv_uinit_hw(s);
  tv_frames_release(s);
  *kept = !ut_txv_pipe_free_frames(ctx);
  ut_txv_stop_ctx = NULL;
  ut_txv_active_burst_ctx = NULL;
  *fatal_marked = ctx->pipe_queue_fatal[leg] > 0;
  for (int i = 0; i < n; i++) {
    if (!(*kept && frames[i].addr))
      held += ut_txr_holds_range(ctx->pipe_ring[leg], addr[i], len);
  }
  return held;
}

int ut_txv_pipe_recoveries(const ut_txv_ctx* ctx) {
  return ctx->pipe_recoveries;
}

int ut_txv_pipe_fatal_events(const ut_txv_ctx* ctx) {
  return ctx->fatal_events;
}

int ut_txv_pipe_done_cleanups(const ut_txv_ctx* ctx, int leg) {
  return leg >= 0 && leg < MTL_SESSION_PORT_MAX ? ctx->pipe_done_cleanups[leg] : 0;
}

uint64_t ut_txv_pipe_link_release_tsc(const ut_txv_ctx* ctx) {
  return ctx->session.tx_link_release_tsc;
}

uint64_t ut_txv_pipe_now_ns(const ut_txv_ctx* ctx) {
  return ctx->mock_tsc_ns;
}

void ut_txv_pipe_mark(ut_txv_ctx* ctx) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    ctx->pipe_accepted[i] = 0;
    ctx->pipe_max_late_ns[i] = INT64_MIN;
  }
}

uint64_t ut_txv_pipe_accepted(const ut_txv_ctx* ctx, int leg) {
  return ctx->pipe_accepted[leg];
}

int64_t ut_txv_pipe_max_late_ns(const ut_txv_ctx* ctx, int leg) {
  return ctx->pipe_max_late_ns[leg];
}

bool ut_txv_pipe_direct_chain(const ut_txv_ctx* ctx) {
  return ctx->session.tx_direct_chain;
}

int ut_txv_pipe_done_while_held(const ut_txv_ctx* ctx) {
  return ctx->pipe_done_while_held;
}

int ut_txv_pipe_done_while_unsent(const ut_txv_ctx* ctx) {
  return ctx->pipe_done_while_unsent;
}

int ut_txv_pipe_done_while_up_unsent(const ut_txv_ctx* ctx) {
  return ctx->pipe_done_while_up_unsent;
}

int ut_txv_pipe_done_while_built(const ut_txv_ctx* ctx) {
  return ctx->pipe_done_while_built;
}

void ut_txv_pipe_get_told(ut_txv_ctx* ctx, struct ut_txv_pipe_told* told) {
  *told = ctx->pipe_told;
  memset(&ctx->pipe_told, 0, sizeof(ctx->pipe_told));
}

uint64_t ut_txv_pipe_frames_counted(const ut_txv_ctx* ctx, int leg) {
  return ctx->session.port_user_stats.common.port[leg].frames;
}

int ut_txv_pipe_done_twice(const ut_txv_ctx* ctx) {
  return ctx->pipe_done_twice;
}

int ut_txv_pipe_epoch_repeats(const ut_txv_ctx* ctx) {
  return ctx->pipe_epoch_repeats;
}

int ut_txv_pipe_late_starts(const ut_txv_ctx* ctx) {
  return ctx->pipe_late_starts;
}

int ut_txv_pipe_rtp_repeats(const ut_txv_ctx* ctx, int leg) {
  return ctx->pipe_rtp_repeats[leg];
}

void ut_txv_pipe_set_app_busy(ut_txv_ctx* ctx, bool busy) {
  ctx->app_busy = busy;
}

void ut_txv_pipe_set_app_start_ago(ut_txv_ctx* ctx, uint64_t ago_ns) {
  ctx->pipe_app_start_ago_ns = ago_ns;
  if (ago_ns)
    ctx->session.ops.flags |= ST20_TX_FLAG_USER_PACING;
  else
    ctx->session.ops.flags &= ~ST20_TX_FLAG_USER_PACING;
}

void ut_txv_pipe_free_ring(ut_txv_ctx* ctx, int leg) {
  ut_txr_resume(ctx->pipe_ring[leg], ctx->pipe_case.wire_ns, ctx->mock_tsc_ns);
  ut_txr_flush(ctx->pipe_ring[leg]);
}

uint16_t ut_txv_pipe_stale_at_up(const ut_txv_ctx* ctx, int leg) {
  return ctx->pipe_stale_at_up[leg];
}

uint64_t ut_txv_pipe_first_frame_busy(const ut_txv_ctx* ctx) {
  return ctx->pipe_first_frame_busy;
}

uint64_t ut_txv_pipe_frames_asked(const ut_txv_ctx* ctx) {
  return ctx->pipe_frames_asked;
}

uint64_t ut_txv_pipe_first_alloc_fail(const ut_txv_ctx* ctx) {
  return ctx->pipe_first_alloc_fail;
}

uint64_t ut_txv_pipe_first_burst_fail(const ut_txv_ctx* ctx) {
  return ctx->pipe_first_burst_fail;
}

int ut_txv_pipe_total_pkts(const ut_txv_ctx* ctx) {
  return ctx->session.st20_total_pkts;
}

unsigned int ut_txv_pipe_pool_size(const ut_txv_ctx* ctx, int pool) {
  const struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mempool* mp = pool < UT_TXV_PIPE_CHAIN    ? s->mbuf_mempool_hdr[pool]
                           : pool == UT_TXV_PIPE_CHAIN ? s->mbuf_mempool_chain
                                                       : s->mbuf_mempool_copy_chain;
  return mp ? mp->size : 0;
}

unsigned int ut_txv_pipe_mempool_n(ut_txv_ctx* ctx, int leg) {
  return tv_mempool_n(&ctx->impl, &ctx->session, leg);
}

unsigned int ut_txv_pipe_rl_mempool_n(ut_txv_ctx* ctx, int leg) {
  struct st_tx_video_session_impl* s = &ctx->session;
  enum st21_tx_pacing_way way = s->pacing_way[leg];

  ut_txv_set_way(s, leg, ST21_TX_PACING_WAY_RL);
  unsigned int n = tv_mempool_n(&ctx->impl, s, leg);
  ut_txv_set_way(s, leg, way);
  return n;
}

void ut_txv_set_tx_video_migrate(ut_txv_ctx* ctx, bool enable) {
  if (enable)
    ctx->impl.user_para.flags |= MTL_FLAG_TX_VIDEO_MIGRATE;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_TX_VIDEO_MIGRATE;
}

unsigned int ut_txv_pipe_copy_mempool_n(ut_txv_ctx* ctx, unsigned int chain_n) {
  return tv_copy_mempool_n(&ctx->session, chain_n);
}

void ut_txv_pipe_geometry(const ut_txv_ctx* ctx, uint32_t* pkt_len, uint32_t* line_bytes,
                          uint32_t* frame_size, int* total_pkts) {
  const struct st_tx_video_session_impl* s = &ctx->session;
  *pkt_len = s->st20_pkt_len;
  *line_bytes = s->st20_bytes_in_line;
  *frame_size = s->st20_frame_size;
  *total_pkts = s->st20_total_pkts;
}

/* Scenario 4 (shared TX queue), reduced to its lock cycle: the caller acts as scheduler 1
 * and holds a lock L, as mt_tsq_burst() holds tx_mutex across rte_eth_tx_burst(); inside
 * it the PMD frees S's mbufs, so tv_frame_free_cb() runs S's
 * notify_frame_done(), which queries S (on scheduler 0) as the header allows a callback
 * to. Scheduler 0's pass is blocked on L in a peer's callback, as its transmitter would
 * be on tx_mutex. */
struct ut_txv_own_query_deadlock {
  struct ut_txv_ctx* ctx;
  pthread_mutex_t lock_l;
  int timeout_ms;
  int call_ret;
  atomic_bool callback_entered;
  atomic_bool notify_done;
  atomic_bool watchdog_fired;
};

static int ut_txv_own_query_peer_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                                struct st20_tx_frame_meta* meta) {
  struct ut_txv_own_query_deadlock* d = priv;
  *next_frame_idx = 0; /* unused: the callback returns -EBUSY */
  (void)meta;
  atomic_store(&d->callback_entered, true);
  pthread_mutex_lock(&d->lock_l);
  pthread_mutex_unlock(&d->lock_l);
  return -EBUSY;
}

static int ut_txv_own_query_notify_frame_done(void* priv, uint16_t frame_idx,
                                              struct st20_tx_frame_meta* meta) {
  struct ut_txv_own_query_deadlock* d = priv;
  struct st_tx_video_sessions_mgr* mgr = &d->ctx->mgr;
  (void)frame_idx;
  (void)meta;
  d->call_ret = tx_video_session_get(mgr, 0) ? 0 : -EIO;
  if (!d->call_ret) tx_video_session_put(mgr, 0);
  return 0;
}

static void* ut_txv_own_query_scheduler0(void* arg) {
  struct ut_txv_own_query_deadlock* d = arg;
  struct mtl_sch_impl* sch = mt_sch_instance(&d->ctx->impl, 0);
  sch->t_pid = rte_gettid();
  ut_txv_tasklet_handler(&d->ctx->mgr);
  atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token));
  return NULL;
}

static void* ut_txv_own_query_watchdog(void* arg) {
  struct ut_txv_own_query_deadlock* d = arg;
  uint64_t deadline =
      rte_get_tsc_cycles() + (uint64_t)d->timeout_ms * rte_get_tsc_hz() / 1000;
  while (!atomic_load(&d->notify_done) && rte_get_tsc_cycles() < deadline) rte_pause();
  if (!atomic_load(&d->notify_done)) {
    atomic_store(&d->watchdog_fired, true);
    atomic_store(&mt_sch_instance(&d->ctx->impl, 0)->qs_seen, UINT64_MAX);
  }
  return NULL;
}

bool ut_txv_own_query_from_other_scheduler_completes(ut_txv_ctx* ctx, int timeout_ms) {
  struct st_tx_video_sessions_mgr* mgr = &ctx->mgr;
  struct st_tx_video_session_impl* s = &ctx->session;
  struct mtl_sch_impl* sch0 = mt_sch_instance(&ctx->impl, 0);
  struct mtl_sch_impl* sch1 = mt_sch_instance(&ctx->impl, 1);
  struct ut_txv_own_query_deadlock d = {
      .ctx = ctx, .timeout_ms = timeout_ms, .call_ret = -ECANCELED};
  struct st_tx_video_session_impl* peer = ut_txv_peer_create(ctx, 1, true);
  static uint8_t frame_data[64];
  struct st_frame_trans frame = {0};
  pthread_t sch0_thread, watchdog_thread;
  bool sch0_started = false, watchdog_started = false;
  bool active = s->active;
  void* old_priv = s->ops.priv;
  int (*old_done)(void*, uint16_t, struct st20_tx_frame_meta*) = s->ops.notify_frame_done;
  size_t old_fb = s->st20_fb_size;
  int ret = 0;

  if (!peer || timeout_ms <= 0) {
    ut_txv_peer_free(peer);
    return false;
  }
  peer->ops.get_next_frame = ut_txv_own_query_peer_get_next_frame;
  peer->ops.priv = &d;
  rte_spinlock_init(&mgr->mutex[0]);
  rte_spinlock_init(&mgr->mutex[1]);
  mgr->sessions[1] = peer;
  mgr->max_idx = 2;
  s->active = false; /* its pass runs only the peer */
  s->ops.notify_frame_done = ut_txv_own_query_notify_frame_done;
  s->ops.priv = &d;
  s->st20_fb_size = sizeof(frame_data);
  frame.addr = frame_data;
  frame.priv = s;
  frame.idx = 0;
  rte_atomic32_set(&frame.refcnt, 1);
  sch0->parent = &ctx->impl;
  sch1->parent = &ctx->impl;
  sch1->t_pid = rte_gettid(); /* this thread is scheduler 1, as in a shared-queue burst */
  pthread_mutex_init(&d.lock_l, NULL);
  pthread_mutex_lock(&d.lock_l); /* tx_mutex, held across the PMD's free of S's mbufs */
  atomic_store(&sch0->qs_seen, atomic_load(&sch0->qs_token));

  ret = pthread_create(&sch0_thread, NULL, ut_txv_own_query_scheduler0, &d);
  sch0_started = !ret;
  uint64_t deadline =
      rte_get_tsc_cycles() + (uint64_t)timeout_ms * rte_get_tsc_hz() / 1000;
  while (sch0_started && !atomic_load(&d.callback_entered) &&
         rte_get_tsc_cycles() < deadline)
    rte_pause();
  if (!atomic_load(&d.callback_entered)) ret = ETIMEDOUT;
  if (!ret) ret = pthread_create(&watchdog_thread, NULL, ut_txv_own_query_watchdog, &d);
  watchdog_started = !ret;
  if (!ret) tv_frame_free_cb(frame_data, &frame); /* S's last mbuf freed in the burst */
  atomic_store(&d.notify_done, true);
  pthread_mutex_unlock(&d.lock_l);

  if (watchdog_started) pthread_join(watchdog_thread, NULL);
  if (sch0_started) pthread_join(sch0_thread, NULL);
  pthread_mutex_destroy(&d.lock_l);
  sch0->t_pid = 0;
  sch1->t_pid = 0;
  atomic_store(&sch0->qs_seen, UINT64_MAX);
  s->active = active;
  s->ops.notify_frame_done = old_done;
  s->ops.priv = old_priv;
  s->st20_fb_size = old_fb;
  mgr->sessions[1] = NULL;
  mgr->max_idx = 1;
  ut_txv_peer_free(peer);
  return !ret && !atomic_load(&d.watchdog_fired) && !d.call_ret;
}

void ut_txv_lock_probe_slots(const ut_txv_ctx* ctx, int* in_run, int* after) {
  *in_run = ctx->lock_probe_slot;
  *after = atomic_load(&ctx->mgr.dp_slot.idx);
}

void ut_txv_set_dp_fence(ut_txv_ctx* ctx, bool fence) {
  ctx->mgr.dp_slot.fence = fence;
  for (int i = 0; i < MT_MAX_SCH_NUM; i++)
    mt_sch_instance(&ctx->impl, i)->tx_video_mgr.dp_slot.fence = fence;
}

struct ut_txv_own_callback {
  struct ut_txv_ctx* ctx;
  struct st_tx_video_session_impl* s;
  enum ut_txv_control call;
  int call_ret;
  atomic_bool entered;
  atomic_bool release;
  atomic_bool call_done;
};

static int ut_txv_own_callback_get_next_frame(void* priv, uint16_t* next_frame_idx,
                                              struct st20_tx_frame_meta* meta) {
  struct ut_txv_own_callback* o = priv;
  *next_frame_idx = 0; /* unused: the callback returns -EBUSY */
  (void)meta;

  atomic_store(&o->entered, true);
  while (!atomic_load(&o->release)) usleep(100);
  return -EBUSY;
}

static void* ut_txv_own_callback_scheduler(void* arg) {
  struct ut_txv_own_callback* o = arg;
  struct mtl_sch_impl* sch = mt_sch_instance(&o->ctx->impl, 0);

  ut_txv_tasklet_handler(&o->ctx->mgr);
  atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token));
  return NULL;
}

static void* ut_txv_own_callback_writer(void* arg) {
  struct ut_txv_own_callback* o = arg;

  o->call_ret = ut_txv_control_call_on(o->ctx, o->s, &o->ctx->mgr, 1, o->call);
  atomic_store(&o->call_done, true);
  return NULL;
}

int ut_txv_control_during_own_callback(ut_txv_ctx* ctx, enum ut_txv_control call,
                                       bool* done_in_callback) {
  struct st_tx_video_sessions_mgr* mgr = &ctx->mgr;
  struct mtl_sch_impl* sch = mt_sch_instance(&ctx->impl, 0);
  struct ut_txv_own_callback o = {.ctx = ctx, .call = call, .call_ret = -ECANCELED};
  struct st_tx_video_session_impl* peer = ut_txv_peer_create(ctx, 1, true);
  pthread_t scheduler_thread, writer_thread;
  bool active = ctx->session.active;
  int ret;

  if (!peer) return -ENOMEM;
  o.s = peer;
  peer->ops.get_next_frame = ut_txv_own_callback_get_next_frame;
  peer->ops.priv = &o;
  rte_spinlock_init(&mgr->mutex[1]);
  mgr->sessions[1] = peer;
  mgr->max_idx = 2;
  ctx->session.active = false; /* the pass runs the peer only */
  atomic_store(&sch->qs_seen, atomic_load(&sch->qs_token));

  ret = -pthread_create(&scheduler_thread, NULL, ut_txv_own_callback_scheduler, &o);
  if (!ret) {
    uint64_t deadline = rte_get_tsc_cycles() + rte_get_tsc_hz();
    while (!atomic_load(&o.entered) && rte_get_tsc_cycles() < deadline) usleep(100);
    if (!atomic_load(&o.entered)) ret = -ETIMEDOUT;
    if (!ret) ret = -pthread_create(&writer_thread, NULL, ut_txv_own_callback_writer, &o);
    if (!ret) {
      usleep(20 * 1000); /* far past the spin of the wait */
      *done_in_callback = atomic_load(&o.call_done);
      atomic_store(&o.release, true);
      pthread_join(writer_thread, NULL);
      ret = o.call_ret;
    }
    atomic_store(&o.release, true);
    pthread_join(scheduler_thread, NULL);
  }
  atomic_store(&sch->qs_seen, UINT64_MAX);
  ctx->session.active = active;
  mgr->sessions[1] = NULL;
  mgr->max_idx = 1;
  ut_txv_peer_free(peer);
  return ret;
}

int ut_txv_rtp_ops_check(bool st22, uint16_t rtp_pkt_size) {
  uint8_t dip[MTL_IP_ADDR_LEN] = {239, 0, 0, 1};

  if (st22) {
    struct st22_tx_ops ops = {.num_port = 1,
                              .type = ST22_TYPE_RTP_LEVEL,
                              .rtp_ring_size = 1024,
                              .rtp_pkt_size = rtp_pkt_size,
                              .notify_rtp_done = ut_txv_notify_rtp_done,
                              .payload_type = 114};
    memcpy(ops.dip_addr[MTL_SESSION_PORT_P], dip, sizeof(dip));
    return tv_st22_ops_check(&ops);
  }
  struct st20_tx_ops ops = {.num_port = 1,
                            .type = ST20_TYPE_RTP_LEVEL,
                            .rtp_ring_size = 1024,
                            .rtp_frame_total_pkts = 1,
                            .rtp_pkt_size = rtp_pkt_size,
                            .notify_rtp_done = ut_txv_notify_rtp_done,
                            .payload_type = 112};
  memcpy(ops.dip_addr[MTL_SESSION_PORT_P], dip, sizeof(dip));
  return tv_ops_check(&ops);
}

int ut_txv_put_mbuf(ut_txv_ctx* ctx, bool st22, uint16_t rtp_pkt_size, uint16_t len,
                    bool* freed, uint16_t* queued_len) {
  static unsigned int test_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st22_tx_video_session_handle_impl st22_handle = {0};
  struct rte_mbuf *pkt, *queued = NULL;
  struct rte_mempool* pool;
  char ring_name[RTE_RING_NAMESIZE];
  unsigned int avail;
  int ret = -1;

  *freed = false;
  *queued_len = 0;
  if (ut_txv_tx_path_init(ctx) < 0) goto out;
  snprintf(ring_name, sizeof(ring_name), "ut_txv_put_ring_%u", test_idx++);
  s->packet_ring = ut_ring_create(ring_name, 32);
  if (!s->packet_ring) goto out;
  s->tx_no_chain = true;
  s->rtp_pkt_max_size = rtp_pkt_size;

  pool = s->mbuf_mempool_hdr[MTL_SESSION_PORT_P];
  avail = rte_mempool_avail_count(pool);
  pkt = rte_pktmbuf_alloc(pool);
  if (!pkt) goto out;

  if (st22) {
    st22_handle.parent = &ctx->impl;
    st22_handle.type = MT_ST22_HANDLE_TX_VIDEO;
    st22_handle.impl = s;
    ret = st22_tx_put_mbuf(&st22_handle, pkt, len);
  } else {
    ctx->handle.parent = &ctx->impl;
    ctx->handle.type = MT_HANDLE_TX_VIDEO;
    ctx->handle.impl = s;
    ret = st20_tx_put_mbuf(&ctx->handle, pkt, len);
  }
  *freed = rte_mempool_avail_count(pool) == avail;
  if (rte_ring_sc_dequeue(s->packet_ring, (void**)&queued) == 0) {
    *queued_len = queued->data_len;
    rte_pktmbuf_free(queued);
  }

out:
  ut_txv_rtp_teardown(ctx);
  ut_txv_tx_path_uinit(ctx);
  return ret;
}

/* ── direct chain ─────────────────────────────────────────────────────── */

static enum mt_driver_type ut_txv_drv_type(enum ut_txv_drv drv) {
  switch (drv) {
    case UT_TXV_DRV_ICE:
      return MT_DRV_ICE;
    case UT_TXV_DRV_IGC:
      return MT_DRV_IGC;
    case UT_TXV_DRV_I40E:
      return MT_DRV_I40E;
    case UT_TXV_DRV_MLX5:
      return MT_DRV_MLX5;
    case UT_TXV_DRV_DEFAULT:
      return MT_DRV_DEFAULT;
    default:
      return MT_DRV_IAVF;
  }
}

bool ut_txv_tx_direct_chain(ut_txv_ctx* ctx, const struct ut_txv_direct_chain_case* c) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->ops.num_port = 2;
  s->ops.type = c->rtp_level     ? ST20_TYPE_RTP_LEVEL
                : c->slice_level ? ST20_TYPE_SLICE_LEVEL
                                 : ST20_TYPE_FRAME_LEVEL;
  if (c->rtcp) s->ops.flags |= ST20_TX_FLAG_ENABLE_RTCP;
  s->tx_no_chain = c->no_chain;
  s->tx_mono_pool = c->mono_pool;
  ctx->impl.iova_mode = c->iova_pa ? RTE_IOVA_PA : RTE_IOVA_VA;
  if (c->shared_txq) ctx->impl.user_para.flags |= MTL_FLAG_SHARED_TX_QUEUE;
  for (int i = 0; i < 2; i++) {
    s->port_maps[i] = (enum mtl_port)i;
    ctx->impl.inf[i].drv_info.drv_type = ut_txv_drv_type(c->drv[i]);
  }
  return tv_tx_direct_chain(&ctx->impl, s);
}

/* ops of a 1080p BPM frame session on one iavf port, as mtl_init() and st20_tx_create()
 * leave them for tv_attach(), which the harness stops at its TX queue request */
static void ut_txv_attach_ops(struct ut_txv_ctx* ctx, struct st20_tx_ops* ops) {
  struct mtl_init_params* p = &ctx->impl.user_para;
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  memset(ops, 0, sizeof(*ops));
  p->num_ports = 1;
  (void)snprintf(p->port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut_txv_port0");
  (void)snprintf(ops->port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut_txv_port0");
  ctx->impl.pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;
  inf->drv_info.drv_type = MT_DRV_IAVF;
  inf->feature |= MT_IF_FEATURE_TX_MULTI_SEGS;
  inf->nb_tx_desc = MT_DEV_TX_DESC;
  ops->num_port = 1;
  ops->type = ST20_TYPE_FRAME_LEVEL;
  ops->fmt = ST20_FMT_YUV_422_10BIT;
  ops->packing = ST20_PACKING_BPM;
  ops->width = 1920;
  ops->height = 1080;
  ops->fps = ST_FPS_P59_94;
  ops->framebuff_cnt = 3;
  ops->get_next_frame = ut_txv_get_next_frame;
  ops->notify_frame_done = ut_txv_notify_frame_done;
  ops->query_frame_lines_ready = ut_txv_visit_lines_ready;
  ops->notify_rtp_done = ut_txv_notify_rtp_done;
  ops->rtp_ring_size = 1024;
  ops->rtp_frame_total_pkts = 4320;
  ops->rtp_pkt_size = 1260;
  ops->priv = ctx;
}

int ut_txv_attach_direct_chain(ut_txv_ctx* ctx, bool mono_pool, bool* direct) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st20_tx_ops ops;

  ut_txv_attach_ops(ctx, &ops);
  if (mono_pool) ctx->impl.user_para.flags |= MTL_FLAG_TX_MONO_POOL;
  int ret =
      tv_attach(&ctx->impl, &ctx->mgr, s, &ops, MT_HANDLE_TX_VIDEO, NULL, ut_txv_dst_mac);
  *direct = s->tx_direct_chain;
  return ret;
}

uint64_t ut_txv_attach_hang_thresh(ut_txv_ctx* ctx, uint32_t tx_hang_detect_ms) {
  struct st20_tx_ops ops;

  ut_txv_attach_ops(ctx, &ops);
  ops.tx_hang_detect_ms = tx_hang_detect_ms;
  tv_attach(&ctx->impl, &ctx->mgr, &ctx->session, &ops, MT_HANDLE_TX_VIDEO, NULL,
            ut_txv_dst_mac);
  return ctx->session.tx_hang_detect_time_thresh;
}

int64_t ut_txv_attach_rtp_delta(ut_txv_ctx* ctx, int32_t delta_us) {
  struct st20_tx_ops ops;

  ut_txv_attach_ops(ctx, &ops);
  ops.rtp_timestamp_delta_us = delta_us;
  tv_attach(&ctx->impl, &ctx->mgr, &ctx->session, &ops, MT_HANDLE_TX_VIDEO, NULL,
            ut_txv_dst_mac);
  return (int64_t)ctx->session.pacing.rtp_delta_ns;
}

void ut_txv_set_attach_pacing(ut_txv_ctx* ctx, enum ut_txv_pacing_way user,
                              uint16_t tx_queues_cnt, uint16_t tx_sessions_cnt_max,
                              enum ut_txv_pacing_way port) {
  ctx->impl.user_para.pacing = (enum st21_tx_pacing_way)user;
  ctx->impl.user_para.tx_queues_cnt[MTL_PORT_P] = tx_queues_cnt;
  ctx->impl.user_para.tx_sessions_cnt_max = tx_sessions_cnt_max;
  ctx->impl.inf[MTL_PORT_P].tx_pacing_way = (enum st21_tx_pacing_way)port;
}

void ut_txv_set_user_pacing_way(ut_txv_ctx* ctx, enum ut_txv_pacing_way user) {
  ctx->impl.user_para.pacing = (enum st21_tx_pacing_way)user;
}

enum ut_txv_pacing_way ut_txv_session_pacing_way(const ut_txv_ctx* ctx, int leg) {
  return (enum ut_txv_pacing_way)ctx->session.pacing_way[leg];
}

int ut_txv_attach_select_redundant(ut_txv_ctx* ctx, enum ut_txv_pacing_way port_p,
                                   enum ut_txv_pacing_way port_r,
                                   struct ut_txv_attach_out* out) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct mtl_init_params* p = &ctx->impl.user_para;
  struct st20_tx_ops ops;

  ut_txv_attach_ops(ctx, &ops);
  p->num_ports = 2;
  ops.num_port = 2;
  for (int i = 0; i < 2; i++) {
    (void)snprintf(p->port[i], MTL_PORT_MAX_LEN, "ut_txv_port%d", i);
    (void)snprintf(ops.port[i], MTL_PORT_MAX_LEN, "ut_txv_port%d", i);
    p->tx_queues_cnt[i] = 1;
    ctx->impl.inf[i].drv_info.drv_type = MT_DRV_IAVF;
    ctx->impl.inf[i].feature |= MT_IF_FEATURE_TX_MULTI_SEGS;
    ctx->impl.inf[i].nb_tx_desc = MT_DEV_TX_DESC;
  }
  ctx->impl.inf[MTL_PORT_P].tx_pacing_way = (enum st21_tx_pacing_way)port_p;
  ctx->impl.inf[MTL_PORT_R].tx_pacing_way = (enum st21_tx_pacing_way)port_r;
  ctx->txq_get_calls = 0;
  s->build_burst = NULL;
  out->ret =
      tv_attach(&ctx->impl, &ctx->mgr, s, &ops, MT_HANDLE_TX_VIDEO, NULL, ut_txv_dst_mac);
  out->txq_requested = ctx->txq_get_calls > 0;
  out->burst = UT_TXV_BURST_NONE;
  return 0;
}

int ut_txv_attach_select(ut_txv_ctx* ctx, enum ut_txv_attach_kind kind,
                         struct ut_txv_attach_out* out) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st20_tx_ops ops;
  struct st22_tx_ops st22_ops;
  struct st22_tx_ops* st22_frame_ops = NULL;
  enum mt_handle_type s_type = MT_HANDLE_TX_VIDEO;

  ut_txv_attach_ops(ctx, &ops);
  memset(&st22_ops, 0, sizeof(st22_ops));
  if (kind == UT_TXV_ATTACH_ST20_SLICE) ops.type = ST20_TYPE_SLICE_LEVEL;
  if (kind == UT_TXV_ATTACH_ST20_RTP || kind == UT_TXV_ATTACH_ST22_RTP)
    ops.type = ST20_TYPE_RTP_LEVEL;
  if (kind == UT_TXV_ATTACH_ST22_FRAME || kind == UT_TXV_ATTACH_ST22_RTP)
    s_type = MT_ST22_HANDLE_TX_VIDEO;
  if (kind == UT_TXV_ATTACH_ST22_FRAME) {
    st22_ops.framebuff_cnt = ops.framebuff_cnt;
    st22_ops.framebuff_max_size = 100000;
    st22_ops.get_next_frame = ut_txv_st22_get_next_frame;
    st22_ops.notify_frame_done = ut_txv_st22_notify_frame_done;
    st22_frame_ops = &st22_ops;
  }
  ctx->txq_get_calls = 0;
  s->build_burst = NULL;
  out->ret =
      tv_attach(&ctx->impl, &ctx->mgr, s, &ops, s_type, st22_frame_ops, ut_txv_dst_mac);
  out->txq_requested = ctx->txq_get_calls > 0;
  if (!s->build_burst)
    out->burst = UT_TXV_BURST_NONE;
  else if (s->build_burst == tv_build_st20_burst)
    out->burst = UT_TXV_BURST_ST20;
  else if (s->build_burst == tv_build_st22_burst)
    out->burst = UT_TXV_BURST_ST22;
  else if (s->build_burst == tv_build_rtp_burst)
    out->burst = UT_TXV_BURST_RTP;
  else
    out->burst = UT_TXV_BURST_OTHER;
  return 0;
}

int ut_txv_attach_fault(ut_txv_ctx* ctx, const struct ut_txv_fault_case* c, int fail_at,
                        struct ut_res_count* count) {
  static const uint8_t dip[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN] = {{239, 0, 0, 1},
                                                                     {239, 0, 0, 2}};
  struct st_tx_video_session_impl* s = &ctx->session;
  struct mtl_init_params* p = &ctx->impl.user_para;
  struct st20_tx_ops ops;
  struct st22_tx_ops st22_ops;
  struct st22_tx_ops* st22_frame_ops = NULL;
  enum mt_handle_type s_type = MT_HANDLE_TX_VIDEO;

  if (!ut_txv_pad_pool)
    ut_txv_pad_pool = rte_pktmbuf_pool_create(
        "ut_txv_fault_pad", 64, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  if (!ut_txv_pad_pool) return -ENOMEM;
  ut_txv_attach_ops(ctx, &ops);
  p->num_ports = c->num_port;
  ops.num_port = c->num_port;
  for (int i = 0; i < c->num_port; i++) {
    struct mt_interface* inf = &ctx->impl.inf[i];
    (void)snprintf(p->port[i], MTL_PORT_MAX_LEN, "ut_txv_port%d", i);
    (void)snprintf(ops.port[i], MTL_PORT_MAX_LEN, "ut_txv_port%d", i);
    memcpy(ops.dip_addr[i], dip[i], MTL_IP_ADDR_LEN);
    inf->drv_info.drv_type = MT_DRV_IAVF;
    inf->drv_info.flags |= MT_DRV_F_NOT_DPDK_PMD; /* its MAC, without an ethdev */
    inf->feature |= MT_IF_FEATURE_TX_MULTI_SEGS;
    inf->nb_tx_desc = MT_DEV_TX_DESC;
    inf->tx_mbuf_pool = ut_txv_pad_pool;
    inf->ptp_get_time_fn = ut_txv_ptp_time_fn;
    inf->tx_pacing_way = c->rl ? ST21_TX_PACING_WAY_RL : ST21_TX_PACING_WAY_TSC;
  }
  if (c->rl && !c->train_fails) ops.pad_interval = 100; /* no training */
  ut_txv_ptp_wait_ret = c->train_fails ? -ETIMEDOUT : 0;
  if (c->rtcp) ops.flags |= ST20_TX_FLAG_ENABLE_RTCP;
  if (c->line_pad) ops.linesize = 5120; /* past the 4800 bytes of a line */
  memset(&st22_ops, 0, sizeof(st22_ops));
  if (c->kind == UT_TXV_ATTACH_ST20_RTP) ops.type = ST20_TYPE_RTP_LEVEL;
  if (c->kind == UT_TXV_ATTACH_ST22_FRAME) {
    s_type = MT_ST22_HANDLE_TX_VIDEO;
    st22_ops.framebuff_cnt = ops.framebuff_cnt;
    st22_ops.framebuff_max_size = 100000;
    st22_ops.get_next_frame = ut_txv_st22_get_next_frame;
    st22_ops.notify_frame_done = ut_txv_st22_notify_frame_done;
    st22_frame_ops = &st22_ops;
  }

  /* a new session in slot 0, as st20_tx_create() makes one */
  memset(s, 0, sizeof(*s));
  s->socket_id = (int)rte_socket_id();
  tv_session_bind(s, 0);
  ut_fault_arm(fail_at);
  int ret =
      tv_attach(&ctx->impl, &ctx->mgr, s, &ops, s_type, st22_frame_ops, ut_txv_dst_mac);
  if (ret == 0) tv_detach(&ctx->mgr, s);
  ut_fault_disarm(count);
  ut_txv_ptp_wait_ret = 0;
  return ret;
}

unsigned int ut_txv_attach_bulk(ut_txv_ctx* ctx, const struct ut_txv_bulk_case* c) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct mtl_init_params* p = &ctx->impl.user_para;
  struct st20_tx_ops ops;
  struct st22_tx_ops st22_ops;

  memset(&ops, 0, sizeof(ops));
  memset(&st22_ops, 0, sizeof(st22_ops));
  ctx->impl.spr_tuning = c->spr_tuning;
  ctx->impl.pkt_udp_suggest_max_size = MTL_UDP_MAX_BYTES;
  p->num_ports = c->num_port;
  for (int i = 0; i < c->num_port; i++) {
    struct mt_interface* inf = &ctx->impl.inf[i];
    (void)snprintf(p->port[i], MTL_PORT_MAX_LEN, "ut_txv_port%d", i);
    (void)snprintf(ops.port[i], MTL_PORT_MAX_LEN, "ut_txv_port%d", i);
    inf->drv_info.drv_type = MT_DRV_IAVF;
    inf->feature |= MT_IF_FEATURE_TX_MULTI_SEGS;
    inf->tx_deep = c->deep;
    inf->nb_tx_desc = c->deep ? MT_DEV_TX_DESC_DEEP : MT_DEV_TX_DESC;
    inf->tx_pacing_way = (enum st21_tx_pacing_way)c->way[i];
  }
  ops.num_port = c->num_port;
  ops.type = c->rtp_level     ? ST20_TYPE_RTP_LEVEL
             : c->slice_level ? ST20_TYPE_SLICE_LEVEL
                              : ST20_TYPE_FRAME_LEVEL;
  ops.fmt = ST20_FMT_YUV_422_10BIT;
  ops.packing = ST20_PACKING_BPM;
  ops.width = 1920;
  ops.height = c->height ? c->height : 1080;
  ops.fps = ST_FPS_P59_94;
  ops.framebuff_cnt = 3;
  if (c->disable_bulk) ops.flags |= ST20_TX_FLAG_DISABLE_BULK;
  ops.get_next_frame = ut_txv_get_next_frame;
  ops.notify_frame_done = ut_txv_notify_frame_done;
  ops.rtp_frame_total_pkts = 4320;
  ops.rtp_pkt_size = 1200 + sizeof(struct st_rfc4175_video_hdr);
  ops.rtp_ring_size = 1024;
  ops.notify_rtp_done = ut_txv_notify_rtp_done;
  ops.priv = ctx;
  st22_ops.framebuff_max_size = (size_t)64 * 1024;
  (void)tv_attach(&ctx->impl, &ctx->mgr, s, &ops,
                  c->st22 ? MT_ST22_HANDLE_TX_VIDEO : MT_HANDLE_TX_VIDEO,
                  c->st22 ? &st22_ops : NULL, ut_txv_dst_mac);
  return s->bulk;
}

unsigned int ut_txv_first_pool_n(const ut_txv_ctx* ctx) {
  return ctx->first_pool_n;
}

/* the schedulers of the default quota on socket 0; tx_video_init stands in for a
 * st_tx_video_sessions_sch_init() the harness does not run */
static void ut_txv_schs_init(struct mtl_main_impl* impl, bool tx_video_init) {
  impl->tasklets_nb_per_sch = 16;
  for (int i = 0; i < MT_MAX_SCH_NUM; i++) {
    struct mtl_sch_impl* sch = mt_sch_instance(impl, i);
    sch->idx = i;
    sch->parent = impl;
    sch->qs_seen = UINT64_MAX;
    sch->data_quota_mbs_limit =
        ST_QUOTA_TX1080P_PER_SCH * (int)st20_1080p59_yuv422_10bit_bandwidth_mps();
    sch->tx_video_mgr.parent = impl;
    sch->tx_video_mgr.idx = i;
    sch->tx_video_init = tx_video_init;
  }
}

static void ut_txv_sch_load_get(struct mtl_main_impl* impl, struct ut_txv_sch_load* load,
                                int nb) {
  for (int i = 0; i < nb; i++) {
    struct mtl_sch_impl* sch = mt_sch_instance(impl, i);
    load[i].sessions = 0;
    for (int j = 0; j < ST_SCH_MAX_TX_VIDEO_SESSIONS; j++)
      if (sch->tx_video_mgr.sessions[j]) load[i].sessions++;
    load[i].quota_mbs = sch->data_quota_mbs_total;
    load[i].refs = rte_atomic32_read(&sch->ref_cnt);
  }
}

static void ut_txv_sch_slots_fill(struct mtl_sch_impl* sch, void* session) {
  for (int i = 0; i < ST_SCH_MAX_TX_VIDEO_SESSIONS; i++)
    sch->tx_video_mgr.sessions[i] = session;
}

int ut_txv_sch_pack_480p59(int sessions, struct ut_txv_sch_pack* r) {
  ut_txv_ctx* ctx = ut_txv_create();
  struct st20_tx_ops ops;
  struct mtl_sch_impl* got[ST_SCH_MAX_TX_VIDEO_SESSIONS * 4];
  int failed = 0, n = 0;
  uint64_t bps;

  if (!ctx || sessions > (int)RTE_DIM(got)) {
    ut_txv_destroy(ctx);
    return -EINVAL;
  }
  struct mtl_main_impl* impl = &ctx->impl;
  ut_txv_schs_init(impl, false);
  memset(&ops, 0, sizeof(ops));
  ops.type = ST20_TYPE_FRAME_LEVEL;
  ops.num_port = 1;
  ops.fmt = ST20_FMT_YUV_422_10BIT;
  ops.width = 640;
  ops.height = 480;
  ops.fps = ST_FPS_P59_94;
  if (st20_get_bandwidth_bps(640, 480, ops.fmt, ops.fps, false, &bps) < 0) {
    ut_txv_destroy(ctx);
    return -EINVAL;
  }
  int q = (int)(bps / 1000000); /* st20_tx_create()'s for one port, frame level */
  r->limit_mbs = mt_sch_instance(impl, 0)->data_quota_mbs_limit;
  r->session_quota_mbs = q;
  for (int k = 0; k < sessions; k++) {
    struct mtl_sch_impl* sch = tv_sch_get(impl, q, 0);
    if (!sch) {
      failed++;
      continue;
    }
    /* stands in for tv_mgr_attach() */
    for (int i = 0; i < ST_SCH_MAX_TX_VIDEO_SESSIONS; i++) {
      if (sch->tx_video_mgr.sessions[i]) continue;
      sch->tx_video_mgr.sessions[i] = &ctx->session;
      break;
    }
    mt_pthread_mutex_unlock(&sch->tx_video_mgr_mutex);
    got[n++] = sch;
  }
  ut_txv_sch_load_get(impl, r->created, RTE_DIM(r->created));
  for (int k = n - 1; k >= 0; k--) {
    memset(got[k]->tx_video_mgr.sessions, 0, sizeof(got[k]->tx_video_mgr.sessions));
    mt_sch_put(got[k], q);
  }
  ut_txv_sch_load_get(impl, r->put, RTE_DIM(r->put));
  ut_txv_destroy(ctx);
  return failed;
}

/* the create of a 1080p59.94 frame-level session, ST22 or ST20, once ST20 sessions hold
 * every TX video slot of scheduler 0 */
static int ut_txv_create_sch(bool st22, struct ut_txv_sch_load* load, int nb) {
  ut_txv_ctx* ctx = ut_txv_create();
  int m = -1;

  if (!ctx) return -ENOMEM;
  struct mtl_main_impl* impl = &ctx->impl;
  struct mtl_init_params* p = &impl->user_para;
  ut_txv_schs_init(impl, true);
  impl->pkt_udp_suggest_max_size = MTL_UDP_MAX_BYTES;
  p->num_ports = 1;
  (void)snprintf(p->port[MTL_PORT_P], MTL_PORT_MAX_LEN, "ut_txv_port0");
  impl->inf[MTL_PORT_P].drv_info.drv_type = MT_DRV_IAVF;
  impl->inf[MTL_PORT_P].nb_tx_desc = MT_DEV_TX_DESC;
  impl->inf[MTL_PORT_P].tx_pacing_way = ST21_TX_PACING_WAY_RL;

  int q = (int)st20_1080p59_yuv422_10bit_bandwidth_mps();
  struct mtl_sch_impl* st20_sch =
      mt_sch_get_by_socket(impl, q, MT_SCH_TYPE_DEFAULT, MT_SCH_MASK_ALL, 0);
  if (!st20_sch) {
    ut_txv_destroy(ctx);
    return -EIO;
  }
  ut_txv_sch_slots_fill(st20_sch, &ctx->session);

  /* its attach fails at the TX queue request, after the pools named by scheduler */
  if (st22) {
    struct st22_tx_ops ops;
    memset(&ops, 0, sizeof(ops));
    (void)snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut_txv_port0");
    ops.num_port = 1;
    ops.dip_addr[MTL_SESSION_PORT_P][0] = 239;
    ops.dip_addr[MTL_SESSION_PORT_P][3] = 1;
    ops.udp_port[MTL_SESSION_PORT_P] = 20000;
    ops.payload_type = 112;
    ops.type = ST22_TYPE_FRAME_LEVEL;
    ops.pack_type = ST22_PACK_CODESTREAM;
    ops.width = 1920;
    ops.height = 1080;
    ops.fps = ST_FPS_P59_94;
    ops.framebuff_cnt = 3;
    ops.framebuff_max_size = (size_t)64 * 1024;
    ops.get_next_frame = ut_txv_st22_get_next_frame;
    ops.priv = ctx;
    st22_tx_handle h = st22_tx_create(impl, &ops);
    if (h) st22_tx_free(h);
  } else {
    struct st20_tx_ops ops;
    memset(&ops, 0, sizeof(ops));
    (void)snprintf(ops.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "ut_txv_port0");
    ops.num_port = 1;
    ops.dip_addr[MTL_SESSION_PORT_P][0] = 239;
    ops.dip_addr[MTL_SESSION_PORT_P][3] = 1;
    ops.udp_port[MTL_SESSION_PORT_P] = 20000;
    ops.payload_type = 112;
    ops.type = ST20_TYPE_FRAME_LEVEL;
    ops.fmt = ST20_FMT_YUV_422_10BIT;
    ops.width = 1920;
    ops.height = 1080;
    ops.fps = ST_FPS_P59_94;
    ops.framebuff_cnt = 3;
    ops.get_next_frame = ut_txv_get_next_frame;
    ops.priv = ctx;
    st20_tx_handle h = st20_tx_create(impl, &ops);
    if (h) st20_tx_free(h);
  }
  if (ctx->first_pool_name[0] &&
      sscanf(ctx->first_pool_name, ST_TX_VIDEO_PREFIX "M%d", &m) != 1)
    m = -1;
  ut_txv_sch_load_get(impl, load, nb);

  memset(st20_sch->tx_video_mgr.sessions, 0, sizeof(st20_sch->tx_video_mgr.sessions));
  for (int i = 0; i < MT_MAX_SCH_NUM; i++)
    mt_sch_instance(impl, i)->tx_video_init = false;
  mt_sch_put(st20_sch, q);
  ut_txv_destroy(ctx);
  return m;
}

int ut_txv_st20_create_sch(struct ut_txv_sch_load* load, int nb) {
  return ut_txv_create_sch(false, load, nb);
}

int ut_txv_st22_create_sch(struct ut_txv_sch_load* load, int nb) {
  return ut_txv_create_sch(true, load, nb);
}

int ut_admin_tx_video_migrate(bool no_free_sch, struct ut_admin_migrate* r) {
  ut_txv_ctx* ctx = ut_txv_create();
  if (!ctx) return -ENOMEM;
  struct mtl_main_impl* impl = &ctx->impl;
  struct st_tx_video_session_impl* s = &ctx->session;
  int q = (int)st20_1080p59_yuv422_10bit_bandwidth_mps();
  struct mtl_sch_impl* sch[2];

  ut_txv_schs_init(impl, true);
  for (int i = 0; i < 2; i++) {
    sch[i] = mt_sch_get_by_socket(impl, q, MT_SCH_TYPE_DEFAULT, MTL_BIT64(i), 0);
    if (!sch[i]) {
      if (i) mt_sch_put(sch[0], q);
      ut_txv_destroy(ctx);
      return -EIO;
    }
  }
  /* the second session of scheduler 0 holds no slot, only its quota */
  if (mt_sch_get_by_socket(impl, q, MT_SCH_TYPE_DEFAULT, MTL_BIT64(0), 0) != sch[0]) {
    mt_sch_put(sch[1], q);
    mt_sch_put(sch[0], q);
    ut_txv_destroy(ctx);
    return -EIO;
  }
  ut_txv_sch_slots_fill(sch[1], s);
  for (int i = 2; no_free_sch && i < MT_MAX_SCH_NUM; i++) {
    mt_sch_instance(impl, i)->type = MT_SCH_TYPE_APP;
    rte_atomic32_set(&mt_sch_instance(impl, i)->active, 1);
  }
  rte_atomic32_set(&sch[0]->started, 1);
  s->mgr = &sch[0]->tx_video_mgr;
  s->cpu_busy_score = 100.0;
  s->st20_handle = &ctx->handle;
  ctx->handle.sch = sch[0];
  ctx->handle.quota_mbs = q;
  sch[0]->tx_video_mgr.sessions[0] = s;
  sch[0]->tx_video_mgr.max_idx = 1;

  r->migrated = false;
  r->ret = admin_tx_video_migrate(impl, &r->migrated);
  r->sch = ctx->handle.sch->idx;
  r->session_quota_mbs = q;
  ut_txv_sch_load_get(impl, r->load, RTE_DIM(r->load));

  rte_atomic32_set(&sch[0]->started, 0);
  for (int i = 0; i < MT_MAX_SCH_NUM; i++) {
    struct mtl_sch_impl* each = mt_sch_instance(impl, i);
    memset(each->tx_video_mgr.sessions, 0, sizeof(each->tx_video_mgr.sessions));
    each->tx_video_init = false;
    if (no_free_sch && i >= 2) rte_atomic32_set(&each->active, 0);
    while (rte_atomic32_read(&each->ref_cnt) > 0) mt_sch_put(each, q);
  }
  s->mgr = &ctx->mgr;
  s->idx = 0;
  s->st20_handle = NULL;
  ut_txv_destroy(ctx);
  return 0;
}

int ut_txv_pipe_build(ut_txv_ctx* ctx, int pkts) {
  struct st_tx_video_session_impl* s = &ctx->session;
  int target = RTE_MIN(pkts, (int)s->st20_total_pkts);
  struct rte_mbuf* m;

  for (int step = 0; step < 1000 && ctx->pipe_built_cnt[MTL_SESSION_PORT_P] < target;
       step++) {
    ut_txv_tasklet_handler(&ctx->mgr);
    for (int i = 0; i < s->ops.num_port; i++) {
      while (rte_ring_sc_dequeue(s->ring[i], (void**)&m) == 0) {
        if (st_tx_mbuf_get_idx(m) == ST_TX_DUMMY_PKT_IDX) {
          rte_pktmbuf_free(m);
          continue;
        }
        if (ctx->pipe_built_cnt[i] >= UT_TXV_PIPE_BUILT_MAX) {
          rte_pktmbuf_free(m);
          return -ENOSPC;
        }
        ctx->pipe_built[i][ctx->pipe_built_cnt[i]++] = m;
      }
    }
  }
  return ctx->pipe_built_cnt[MTL_SESSION_PORT_P];
}

void ut_txv_pipe_payload(const ut_txv_ctx* ctx, int idx, struct ut_txv_payload* payload) {
  const struct st_frame_trans* frame = &ctx->session.st20_frames[0];
  const struct rte_mbuf* chain = ctx->pipe_built[MTL_SESSION_PORT_P][idx]->next;

  payload->extbuf = RTE_MBUF_HAS_EXTBUF(chain) && chain->shinfo == frame->sh_cur;
  payload->copy = chain->pool == ctx->session.mbuf_mempool_copy_chain;
  payload->addr_off =
      (uintptr_t)rte_pktmbuf_mtod(chain, uint8_t*) - (uintptr_t)frame->addr;
  payload->iova_off = rte_pktmbuf_iova(chain) - frame->iova;
  payload->len = chain->data_len;
}

void ut_txv_pipe_free_built(ut_txv_ctx* ctx, int leg, int n) {
  for (int i = 0; i < n && ctx->pipe_built_freed[leg] < ctx->pipe_built_cnt[leg]; i++)
    rte_pktmbuf_free(ctx->pipe_built[leg][ctx->pipe_built_freed[leg]++]);
}

void ut_txv_pipe_free_last_built(ut_txv_ctx* ctx, int leg) {
  if (ctx->pipe_built_cnt[leg] <= ctx->pipe_built_freed[leg]) return;
  rte_pktmbuf_free(ctx->pipe_built[leg][--ctx->pipe_built_cnt[leg]]);
}

void ut_txv_pipe_set_flush_ret(ut_txv_ctx* ctx, int leg, int ret) {
  ctx->pipe_flush_ret[leg] = ret;
}

int ut_txv_pipe_stop_last_pkt_unsent(ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;

  for (int i = 0; i < s->ops.num_port; i++) {
    if (ctx->pipe_built_cnt[i] <= ctx->pipe_built_freed[i]) return -EINVAL;
    if (rte_ring_sp_enqueue(s->ring[i], ctx->pipe_built[i][ctx->pipe_built_cnt[i] - 1]))
      return -ENOSPC;
    ctx->pipe_built_cnt[i]--;
    /* the mark tv_uinit_hw() flushes the queue with */
    s->pad[i][ST20_PKT_TYPE_NORMAL] = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[i]);
    if (!s->pad[i][ST20_PKT_TYPE_NORMAL]) return -ENOMEM;
  }
  ut_txv_stop_ctx = ctx;
  tv_uinit(s);
  ut_txv_stop_ctx = NULL;
  return 0;
}

int ut_txv_recovery_set_last_pkt_unsent(ut_txv_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans* frame = &ctx->recovery_frame;

  /* session-owned pools on iavf legs, as tv_attach() leaves a direct chain */
  s->tx_mono_pool = false;
  s->tx_no_chain = false;
  s->ring_count = ST_TX_VIDEO_SESSIONS_RING_SIZE;
  s->bulk = 4;
  s->socket_id = (int)rte_socket_id();
  for (int i = 0; i < s->ops.num_port; i++) {
    ctx->impl.inf[i].drv_info.drv_type = MT_DRV_IAVF;
    ctx->impl.inf[i].nb_tx_desc = MT_DEV_TX_DESC;
  }
  s->tx_direct_chain = tv_tx_direct_chain(&ctx->impl, s);
  if (!s->tx_direct_chain) return -EINVAL;
  if (tv_mempool_init(&ctx->impl, &ctx->mgr, s, false) < 0) return -ENOMEM;
  ctx->recovery_owns_pools = true;
  struct rte_mbuf* chain = rte_pktmbuf_alloc(s->mbuf_mempool_chain);
  if (!chain) return -ENOMEM;

  s->st20_fb_size = UT_TXV_FRAME_SIZE;
  frame->addr = ctx->recovery_data;
  frame->iova = (rte_iova_t)(uintptr_t)frame->addr;
  frame->priv = s;
  frame->sh_cur = &frame->sh_info[0];
  frame->sh_cur->free_cb = tv_frame_free_cb;
  frame->sh_cur->fcb_opaque = frame;
  rte_mbuf_ext_refcnt_set(frame->sh_cur, 1);
  rte_pktmbuf_attach_extbuf(chain, frame->addr, frame->iova, UT_TXV_FRAME_SIZE,
                            frame->sh_cur);
  chain->data_len = chain->pkt_len = UT_TXV_FRAME_SIZE;
  for (int i = 0; i < s->ops.num_port; i++) {
    struct rte_mbuf* hdr = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[i]);
    if (!hdr) return -ENOMEM;
    /* the legs share the payload, as tv_build_st20_redundant_chain() does */
    if (i) rte_mbuf_refcnt_update(chain, 1);
    hdr->next = chain;
    hdr->nb_segs = 2;
    s->trs_inflight[i][0] = hdr;
    s->trs_inflight_idx[i] = 0;
    s->trs_inflight_num[i] = 1;
  }
  return 0;
}

int ut_txv_done_at_flush(const ut_txv_ctx* ctx, int leg) {
  return ctx->flush_seen[leg] ? ctx->done_at_flush[leg] : -1;
}

int ut_admin_polls_after_early_wake(int timeout_ms) {
  ut_txv_ctx* ctx = ut_txv_create();
  if (!ctx) return -ENOMEM;
  struct mtl_main_impl* impl = &ctx->impl;
  struct mt_admin* admin = mt_get_admin(impl);

  admin->period_us = (uint64_t)6 * US_PER_S;
  mt_pthread_mutex_init(&admin->admin_wake_mutex, NULL);
  mt_pthread_cond_init(&admin->admin_wake_cond, NULL);
  rte_atomic32_set(&admin->admin_stop, 0);
  admin_alarm_handler(impl);
  int ret = pthread_create(&admin->admin_tid, NULL, admin_thread, impl);
  if (ret) {
    ut_txv_destroy(ctx);
    return -ret;
  }
  uint64_t end = rte_get_tsc_cycles() + (uint64_t)timeout_ms * rte_get_tsc_hz() / 1000;
  while (!__atomic_load_n(&admin->link_polls, __ATOMIC_ACQUIRE) &&
         rte_get_tsc_cycles() < end)
    sched_yield();
  int polls = (int)__atomic_load_n(&admin->link_polls, __ATOMIC_ACQUIRE);
  mt_admin_uinit(impl);
  ut_txv_destroy(ctx);
  return polls;
}

int ut_admin_uinit_alarm_cancel_calls(int einprogress_count) {
  ut_txv_ctx* ctx = ut_txv_create();
  if (!ctx) return -ENOMEM;
  struct mtl_main_impl* impl = &ctx->impl;
  struct mt_admin* admin = mt_get_admin(impl);

  mt_pthread_mutex_init(&admin->admin_wake_mutex, NULL);
  mt_pthread_cond_init(&admin->admin_wake_cond, NULL);
  ut_admin_cancel_einprogress = einprogress_count;
  ut_admin_cancel_calls = 0;
  mt_admin_uinit(impl);
  int calls = ut_admin_cancel_calls;
  ut_admin_cancel_einprogress = 0;
  ut_txv_destroy(ctx);
  return calls;
}

int ut_admin_video_migrate_busy(bool rx, enum ut_admin_handle handle, bool* picked) {
  ut_txv_ctx* ctx = ut_txv_create();
  struct st_rx_video_session_impl* rs = calloc(1, sizeof(*rs));
  struct st22_tx_video_session_handle_impl th22 = {.quota_mbs = 1};
  struct st_rx_video_session_handle_impl rh = {.quota_mbs = 1};
  struct st22_rx_video_session_handle_impl rh22 = {.quota_mbs = 1};
  bool migrated = false;
  int ret;

  if (!ctx || !rs) {
    free(rs);
    ut_txv_destroy(ctx);
    return -ENOMEM;
  }
  struct mtl_main_impl* impl = &ctx->impl;
  struct mtl_sch_impl* sch = mt_sch_instance(impl, 0);
  struct st_tx_video_session_impl* s = &ctx->session;
  /* quota 1 of a scheduler total of 0: the admin keeps a session it picked in place */
  ctx->handle.quota_mbs = 1;
  rte_atomic32_set(&sch->started, 1);
  if (rx) {
    rs->cpu_busy_score = 100.0;
    if (handle == UT_ADMIN_ST20_HANDLE) rs->st20_handle = &rh;
    if (handle == UT_ADMIN_ST22_HANDLE) rs->st22_handle = &rh22;
    sch->rx_video_mgr.sessions[0] = rs;
    sch->rx_video_mgr.max_idx = 1;
    ret = admin_rx_video_migrate(impl, &migrated);
  } else {
    s->cpu_busy_score = 100.0;
    if (handle == UT_ADMIN_ST20_HANDLE) s->st20_handle = &ctx->handle;
    if (handle == UT_ADMIN_ST22_HANDLE) s->st22_handle = &th22;
    sch->tx_video_mgr.parent = impl;
    sch->tx_video_mgr.sessions[0] = s;
    sch->tx_video_mgr.max_idx = 1;
    ret = admin_tx_video_migrate(impl, &migrated);
    s->st20_handle = NULL;
    s->st22_handle = NULL;
  }
  *picked = sch->cpu_busy;
  if (migrated) ret = -EEXIST;
  free(rs);
  ut_txv_destroy(ctx);
  return ret;
}

int ut_admin_video_migrate_replaced(bool rx, enum ut_admin_replace how,
                                    struct ut_admin_replaced* r) {
  ut_txv_ctx* ctx = ut_txv_create();
  struct st_rx_video_session_impl* rs = calloc(2, sizeof(*rs));
  struct st_tx_video_session_impl* other = calloc(1, sizeof(*other));
  struct st_rx_video_session_handle_impl rh = {.quota_mbs = 1};

  if (!ctx || !rs || !other) {
    free(other);
    free(rs);
    ut_txv_destroy(ctx);
    return -ENOMEM;
  }
  struct mtl_main_impl* impl = &ctx->impl;
  struct mtl_sch_impl* from = mt_sch_instance(impl, 0);
  struct mtl_sch_impl* to = mt_sch_instance(impl, 1);
  struct st_tx_video_session_impl* s = &ctx->session;
  /* the session's quota of 1 and one more's on scheduler 0, held by the harness too */
  ctx->handle.quota_mbs = 1;
  ctx->handle.sch = from;
  rh.sch = from;
  from->data_quota_mbs_total = 2;
  rte_atomic32_set(&from->active, 1);
  rte_atomic32_set(&from->ref_cnt, 3);
  rte_atomic32_set(&from->started, 1);
  from->tx_video_mgr.parent = impl;
  to->idx = 1;
  to->parent = impl;
  to->qs_seen = UINT64_MAX;
  rte_atomic32_set(&to->active, 1);
  rte_atomic32_set(&to->ref_cnt, 1);
  to->tx_video_init = true;
  to->rx_video_init = true;
  to->tx_video_mgr.parent = impl;
  to->tx_video_mgr.idx = 1;
  to->rx_video_mgr.parent = impl;
  to->rx_video_mgr.idx = 1;
  ut_admin_to_sch = to;
  ut_admin_replace_how = how;
  r->migrated = false;
  if (rx) {
    rs[0].cpu_busy_score = 100.0;
    rs[0].st20_handle = &rh;
    rs[0].parent = &from->rx_video_mgr;
    from->rx_video_mgr.sessions[0] = &rs[0];
    from->rx_video_mgr.max_idx = 1;
    ut_admin_rx_swap = &rs[1];
    struct st_rx_video_session_impl* full = how == UT_ADMIN_REPLACE_NONE ? &rs[1] : NULL;
    for (int i = 0; i < ST_SCH_MAX_RX_VIDEO_SESSIONS; i++)
      to->rx_video_mgr.sessions[i] = full;
    r->ret = admin_rx_video_migrate(impl, &r->migrated);
    r->slot_kept = from->rx_video_mgr.sessions[0] ==
                   (how == UT_ADMIN_REPLACE_OTHER ? &rs[1] : &rs[0]);
    r->moved = to->rx_video_mgr.sessions[0] != full;
  } else {
    s->cpu_busy_score = 100.0;
    s->st20_handle = &ctx->handle;
    s->mgr = &from->tx_video_mgr;
    from->tx_video_mgr.sessions[0] = s;
    from->tx_video_mgr.max_idx = 1;
    ut_admin_tx_swap = other;
    r->ret = admin_tx_video_migrate(impl, &r->migrated);
    r->slot_kept =
        from->tx_video_mgr.sessions[0] == (how == UT_ADMIN_REPLACE_OTHER ? other : s);
    r->moved = to->tx_video_mgr.sessions[0] != NULL;
    s->st20_handle = NULL;
    s->mgr = &ctx->mgr;
    s->idx = 0;
  }
  r->to_quota_mbs = to->data_quota_mbs_total;
  ut_admin_rx_swap = NULL;
  ut_admin_tx_swap = NULL;
  ut_admin_to_sch = NULL;
  free(other);
  free(rs);
  ut_txv_destroy(ctx);
  return 0;
}

struct ut_admin_freer {
  enum ut_admin_free kind;
  void* handle;
  int ret;
};

static void* ut_admin_free_thread(void* arg) {
  struct ut_admin_freer* f = arg;

  switch (f->kind) {
    case UT_ADMIN_FREE_ST20_TX:
      f->ret = st20_tx_free(f->handle);
      break;
    case UT_ADMIN_FREE_ST22_TX:
      f->ret = st22_tx_free(f->handle);
      break;
    case UT_ADMIN_FREE_ST20_RX:
      f->ret = st20_rx_free(f->handle);
      break;
    case UT_ADMIN_FREE_ST22_RX:
      f->ret = st22_rx_free(f->handle);
      break;
  }
  return NULL;
}

/* glibc sets the lock word of a mutex to 2 once a thread sleeps on it */
static bool ut_admin_mutex_waited(pthread_mutex_t* mutex) {
  for (int ms = 0; ms < 5000; ms++) {
    if (__atomic_load_n(&mutex->__data.__lock, __ATOMIC_RELAXED) == 2) return true;
    mt_sleep_ms(1);
  }
  return false;
}

int ut_admin_video_free(enum ut_admin_free kind, bool gone, struct ut_admin_freed* r) {
  const bool rx = kind == UT_ADMIN_FREE_ST20_RX || kind == UT_ADMIN_FREE_ST22_RX;
  const int refs = 5, q = 1;
  ut_txv_ctx* ctx = ut_txv_create();
  struct st_tx_video_session_impl* s = mt_rte_zmalloc_socket(sizeof(*s), 0);
  struct st_rx_video_session_impl* rs = mt_rte_zmalloc_socket(sizeof(*rs), 0);
  struct ut_admin_freer f = {.kind = kind};
  pthread_mutexattr_t attr;
  pthread_t thread;
  int ret = -ETIMEDOUT;

  if (!ctx || !s || !rs) {
    mt_rte_free(rs);
    mt_rte_free(s);
    ut_txv_destroy(ctx);
    return -ENOMEM;
  }
  struct mtl_main_impl* impl = &ctx->impl;
  struct mtl_sch_impl* from = mt_sch_instance(impl, 0);
  struct mtl_sch_impl* to = mt_sch_instance(impl, 1);
  pthread_mutex_t* mutex = rx ? &from->rx_video_mgr_mutex : &from->tx_video_mgr_mutex;

  ut_txv_schs_init(impl, false);
  for (int i = 0; i < 2; i++) {
    struct mtl_sch_impl* sch = mt_sch_instance(impl, i);
    sch->rx_video_mgr.parent = impl;
    sch->rx_video_mgr.idx = i;
    sch->data_quota_mbs_total = refs * q;
    rte_atomic32_set(&sch->active, 1);
    rte_atomic32_set(&sch->ref_cnt, refs);
  }
  /* this thread holds the mutex the move takes again */
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(mutex, &attr);
  pthread_mutexattr_destroy(&attr);

  s->impl = impl;
  s->mgr = &from->tx_video_mgr;
  rs->impl = impl;
  rs->parent = &from->rx_video_mgr;
  from->tx_video_mgr.sessions[0] = rx ? NULL : s;
  from->rx_video_mgr.sessions[0] = rx ? rs : NULL;

#define UT_ADMIN_HANDLE(handle_impl, handle_type, session, session_handle) \
  do {                                                                     \
    struct handle_impl* h = mt_rte_zmalloc_socket(sizeof(*h), 0);          \
    h->parent = impl;                                                      \
    h->type = handle_type;                                                 \
    h->sch = from;                                                         \
    h->quota_mbs = q;                                                      \
    h->impl = session;                                                     \
    (session)->session_handle = h;                                         \
    f.handle = h;                                                          \
  } while (0)
  switch (kind) {
    case UT_ADMIN_FREE_ST20_TX:
      UT_ADMIN_HANDLE(st_tx_video_session_handle_impl, MT_HANDLE_TX_VIDEO, s,
                      st20_handle);
      break;
    case UT_ADMIN_FREE_ST22_TX:
      UT_ADMIN_HANDLE(st22_tx_video_session_handle_impl, MT_ST22_HANDLE_TX_VIDEO, s,
                      st22_handle);
      break;
    case UT_ADMIN_FREE_ST20_RX:
      UT_ADMIN_HANDLE(st_rx_video_session_handle_impl, MT_HANDLE_RX_VIDEO, rs,
                      st20_handle);
      break;
    case UT_ADMIN_FREE_ST22_RX:
      UT_ADMIN_HANDLE(st22_rx_video_session_handle_impl, MT_ST22_HANDLE_RX_VIDEO, rs,
                      st22_handle);
      break;
  }
#undef UT_ADMIN_HANDLE

  uint64_t allocs = ut_rte_alloc_count();
  if (gone) {
    from->tx_video_mgr.sessions[0] = NULL;
    from->rx_video_mgr.sessions[0] = NULL;
    ut_admin_free_thread(&f);
    ret = 0;
  } else {
    pthread_mutex_lock(mutex);
    pthread_create(&thread, NULL, ut_admin_free_thread, &f);
    if (ut_admin_mutex_waited(mutex))
      ret = rx ? rx_video_migrate_to(impl, rs, 0, q, from, to)
               : tx_video_migrate_to(s, 0, q, from, to);
    pthread_mutex_unlock(mutex);
    pthread_join(thread, NULL);
  }

  r->ret = f.ret;
  r->attached = to->tx_video_mgr.sessions[0] || to->rx_video_mgr.sessions[0];
  r->from_puts = refs - rte_atomic32_read(&from->ref_cnt);
  r->to_puts = refs - rte_atomic32_read(&to->ref_cnt);

  /* a gone session leaves the handle as the one allocation the free may free */
  r->handle_kept = gone && ut_rte_alloc_count() == allocs;
  if (r->handle_kept) mt_rte_free(f.handle);

  /* the free frees the session it detaches */
  if (rx || r->attached || gone) mt_rte_free(s);
  if (!rx || r->attached || gone) mt_rte_free(rs);
  pthread_mutex_destroy(mutex);
  ut_txv_destroy(ctx);
  return ret;
}

void ut_txv_control_stats(const ut_txv_ctx* ctx, struct st20_tx_user_stats* stats) {
  *stats = ctx->control_stats;
}

void ut_txv_add_user_stats(ut_txv_ctx* ctx, const struct st20_tx_user_stats* add) {
  uint64_t* stat = (uint64_t*)&ctx->session.port_user_stats;
  const uint64_t* by = (const uint64_t*)add;

  for (size_t i = 0; i < sizeof(*add) / sizeof(*stat); i++) stat[i] += by[i];
}

int ut_txv_get_stats(ut_txv_ctx* ctx, struct st20_tx_user_stats* stats) {
  return st20_tx_get_session_stats(ut_txv_session_handle(ctx, &ctx->session), stats);
}

int ut_txv_reset_stats(ut_txv_ctx* ctx) {
  return st20_tx_reset_session_stats(ut_txv_session_handle(ctx, &ctx->session));
}

struct ut_txv_resetter {
  rte_spinlock_t* lock;
  atomic_bool in_reset;
  atomic_bool release;
  atomic_bool timed_out;
};

/* A reset preempted mid-copy: it holds the session's stat_reset_lock. */
static void* ut_txv_resetter_thread(void* arg) {
  struct ut_txv_resetter* r = arg;
  uint64_t deadline = rte_get_tsc_cycles() + rte_get_tsc_hz();

  rte_spinlock_lock(r->lock);
  atomic_store(&r->in_reset, true);
  while (!atomic_load(&r->release) && rte_get_tsc_cycles() < deadline) rte_pause();
  atomic_store(&r->timed_out, !atomic_load(&r->release));
  rte_spinlock_unlock(r->lock);
  return NULL;
}

int ut_txv_get_stats_during_reset(ut_txv_ctx* ctx, struct st20_tx_user_stats* stats,
                                  bool* reset_at_return) {
  struct ut_txv_resetter r = {.lock = &ctx->session.stat_reset_lock};
  pthread_t thread;

  int ret = -pthread_create(&thread, NULL, ut_txv_resetter_thread, &r);
  if (ret) return ret;
  uint64_t deadline = rte_get_tsc_cycles() + rte_get_tsc_hz();
  while (!atomic_load(&r.in_reset) && rte_get_tsc_cycles() < deadline) rte_pause();
  ret = atomic_load(&r.in_reset) ? ut_txv_get_stats(ctx, stats) : -ETIMEDOUT;
  *reset_at_return = !atomic_load(&r.timed_out);
  atomic_store(&r.release, true);
  pthread_join(thread, NULL);
  return ret;
}

#define UT_TXV_READERS_MAX (8)
#define UT_TXV_READ_SLOT (1)
#define UT_TXV_PEER_WORK_NS (5000)

struct ut_txv_readers {
  struct ut_txv_ctx* ctx;
  const struct ut_txv_reader_load* load;
  struct ut_txv_reader_result* out;
  struct st_tx_video_session_impl* read_s;
  uint64_t peer_work_cycles;
  int read_runs;
  atomic_int calling; /* reader threads past their start */
  atomic_bool stop;
  /* each reset counts begun before its call and done after it */
  _Atomic uint64_t resets_begun;
  _Atomic uint64_t resets_done;
  _Atomic uint64_t gets, resets, wrapped, compared, backwards;
  atomic_int call_err;
  /* the readers', off the line the scheduler writes each pass */
  struct st_tx_video_session_handle_impl handle __rte_cache_aligned;
};

/* one 8-byte add a counter, as the tasklets' ++ */
static void ut_txv_readers_count(struct ut_txv_readers* v) {
  volatile uint64_t* stat = (volatile uint64_t*)&v->read_s->port_user_stats;

  for (size_t i = 0; i < sizeof(v->read_s->port_user_stats) / sizeof(*stat); i++)
    stat[i]++;
  v->read_runs++;
}

static void ut_txv_readers_peer_work(struct ut_txv_readers* v) {
  uint64_t end = rte_get_tsc_cycles() + v->peer_work_cycles;
  while (rte_get_tsc_cycles() < end) rte_pause();
}

static int ut_txv_readers_peer_frame(void* priv, uint16_t* next_frame_idx,
                                     struct st20_tx_frame_meta* meta) {
  *next_frame_idx = 0; /* unused: the callback returns -EBUSY */
  (void)meta;
  ut_txv_readers_peer_work(priv);
  return -EBUSY;
}

static int ut_txv_readers_read_frame(void* priv, uint16_t* next_frame_idx,
                                     struct st20_tx_frame_meta* meta) {
  *next_frame_idx = 0; /* unused: the callback returns -EBUSY */
  (void)meta;
  ut_txv_readers_count(priv);
  return -EBUSY;
}

static int ut_txv_readers_pacing(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s,
                                 enum mtl_session_port s_port) {
  struct ut_txv_readers* v = s->ops.priv;
  (void)impl;
  (void)s_port;
  if (s == v->read_s)
    ut_txv_readers_count(v);
  else
    ut_txv_readers_peer_work(v);
  return MTL_TASKLET_ALL_DONE;
}

/* sch_qs_pass_end() of mt_sch.c */
static void ut_txv_sch_pass_end(struct mtl_sch_impl* sch) {
  uint64_t token = atomic_load_explicit(&sch->qs_token, memory_order_acquire);
  if (token == atomic_load_explicit(&sch->qs_seen, memory_order_relaxed)) return;
  rte_wmb();
  atomic_store_explicit(&sch->qs_seen, token, memory_order_release);
}

static void ut_txv_readers_skip_end(struct ut_txv_reader_result* out, int skipped,
                                    uint64_t cycles) {
  if (skipped <= out->longest_skip) return;
  out->longest_skip = skipped;
  out->longest_skip_ns = (uint64_t)((double)cycles * NS_PER_S / (double)rte_get_tsc_hz());
}

/* sch_tasklet_func()'s loop over one tasklet, put online as sch_qs_online() does. */
static void* ut_txv_readers_scheduler(void* arg) {
  struct ut_txv_readers* v = arg;
  struct ut_txv_reader_result* out = v->out;
  struct st_tx_video_sessions_mgr* mgr = &v->ctx->mgr;
  struct st_video_transmitter_impl trs = {.parent = &v->ctx->impl, .mgr = mgr};
  struct mtl_sch_impl* sch = mt_sch_instance(&v->ctx->impl, 0);
  int readers = v->load->getters + v->load->resetters;
  uint64_t start, skip_start = 0;
  int skipped = 0;

  sch->t_pid = rte_gettid();
  atomic_store_explicit(&sch->qs_seen,
                        atomic_load_explicit(&sch->qs_token, memory_order_acquire),
                        memory_order_relaxed);
  atomic_thread_fence(memory_order_seq_cst);
  while (atomic_load(&v->calling) < readers) rte_pause();

  start = rte_get_tsc_cycles();
  for (int p = 0; p < v->load->passes; p++) {
    uint64_t now = rte_get_tsc_cycles();
    int runs = v->read_runs;

    if (v->load->tasklet == UT_TXV_TASKLET_BUILDER)
      ut_txv_tasklet_handler(mgr);
    else
      video_trs_tasklet_handler(&trs);
    ut_txv_sch_pass_end(sch);
    if (v->read_runs == runs) {
      if (!skipped++) skip_start = now;
      continue;
    }
    out->ran++;
    ut_txv_readers_skip_end(out, skipped, now - skip_start);
    skipped = 0;
  }
  uint64_t end = rte_get_tsc_cycles();
  ut_txv_readers_skip_end(out, skipped, end - skip_start);
  out->passes_ns =
      (uint64_t)((double)(end - start) * NS_PER_S / (double)rte_get_tsc_hz());

  rte_wmb();
  atomic_store_explicit(&sch->qs_seen, UINT64_MAX, memory_order_release);
  sch->t_pid = 0;
  return NULL;
}

static void ut_txv_readers_err(struct ut_txv_readers* v, int ret) {
  int none = 0;
  atomic_compare_exchange_strong(&v->call_err, &none, ret);
}

static void* ut_txv_readers_getter(void* arg) {
  struct ut_txv_readers* v = arg;
  struct st20_tx_user_stats got[2];
  const size_t n = sizeof(got[0]) / sizeof(uint64_t);
  uint64_t gets = 0, wrapped = 0, compared = 0, backwards = 0;
  uint64_t last_resets = UINT64_MAX; /* resets begun before the last get, if settled */
  int cur = 0;

  atomic_fetch_add(&v->calling, 1);
  while (!atomic_load(&v->stop)) {
    uint64_t done = atomic_load(&v->resets_done);
    uint64_t begun = atomic_load(&v->resets_begun);
    int ret = st20_tx_get_session_stats(&v->handle, &got[cur]);
    /* settled: no reset in flight from before the get until after it */
    bool settled = done == begun && atomic_load(&v->resets_begun) == begun;
    const uint64_t* now = (const uint64_t*)&got[cur];
    const uint64_t* last = (const uint64_t*)&got[!cur];

    gets++;
    if (ret < 0) {
      ut_txv_readers_err(v, ret);
      last_resets = UINT64_MAX;
      continue;
    }
    for (size_t i = 0; i < n; i++) {
      if (now[i] > UINT64_MAX / 2) {
        wrapped++;
        break;
      }
    }
    if (settled && begun == last_resets) {
      compared++;
      for (size_t i = 0; i < n; i++) {
        if (now[i] < last[i]) {
          backwards++;
          break;
        }
      }
    }
    last_resets = settled ? begun : UINT64_MAX;
    cur = !cur;
    if (v->load->get_pause_us) usleep(v->load->get_pause_us);
  }
  atomic_fetch_add(&v->gets, gets);
  atomic_fetch_add(&v->wrapped, wrapped);
  atomic_fetch_add(&v->compared, compared);
  atomic_fetch_add(&v->backwards, backwards);
  return NULL;
}

static void* ut_txv_readers_resetter(void* arg) {
  struct ut_txv_readers* v = arg;
  uint64_t resets = 0;

  atomic_fetch_add(&v->calling, 1);
  while (!atomic_load(&v->stop)) {
    atomic_fetch_add(&v->resets_begun, 1);
    int ret = st20_tx_reset_session_stats(&v->handle);
    atomic_fetch_add(&v->resets_done, 1);
    resets++;
    if (ret < 0) ut_txv_readers_err(v, ret);
    if (v->load->reset_pause_us) usleep(v->load->reset_pause_us);
  }
  atomic_fetch_add(&v->resets, resets);
  return NULL;
}

static int ut_txv_spare_cpu_list(int* cpus, int max) {
  int allowed[UT_TXV_READERS_MAX + 2];
  int got = ut_cpus_allowed(allowed, RTE_DIM(allowed));
  int main_cpu = sched_getcpu(), n = 0;

  for (int i = 0; i < got && n < max; i++)
    if (allowed[i] != main_cpu) cpus[n++] = allowed[i];
  return n;
}

int ut_txv_spare_cpus(void) {
  int cpus[UT_TXV_READERS_MAX + 1];
  return ut_txv_spare_cpu_list(cpus, RTE_DIM(cpus));
}

/* On a CPU of its own, off the EAL's that the caller and its threads are pinned to. */
static int ut_txv_readers_thread(pthread_t* thread, int cpu, void* (*fn)(void*),
                                 void* arg) {
  pthread_attr_t attr;
  cpu_set_t set;

  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  pthread_attr_init(&attr);
  pthread_attr_setaffinity_np(&attr, sizeof(set), &set);
  int ret = pthread_create(thread, &attr, fn, arg);
  pthread_attr_destroy(&attr);
  return -ret;
}

int ut_txv_run_readers(ut_txv_ctx* ctx, const struct ut_txv_reader_load* load,
                       struct ut_txv_reader_result* out) {
  struct st_tx_video_sessions_mgr* mgr = &ctx->mgr;
  struct st_tx_video_session_impl* slots[2] = {ut_txv_peer_create(ctx, 0, true),
                                               ut_txv_peer_create(ctx, 1, true)};
  struct ut_txv_readers* v =
      rte_zmalloc("ut_txv_readers", sizeof(*v), RTE_CACHE_LINE_SIZE);
  int readers = load->getters + load->resetters, started = 0;
  int cpus[UT_TXV_READERS_MAX + 1];
  pthread_t scheduler, reader[UT_TXV_READERS_MAX];
  int ret = -ENOMEM;

  memset(out, 0, sizeof(*out));
  if (!slots[0] || !slots[1] || !v) goto out;
  ret = -EINVAL;
  if (readers > UT_TXV_READERS_MAX) goto out;
  ret = -ENOSPC;
  if (ut_txv_spare_cpu_list(cpus, RTE_DIM(cpus)) < 1 + readers) goto out;
  v->ctx = ctx;
  v->load = load;
  v->out = out;
  v->read_s = slots[UT_TXV_READ_SLOT];
  v->peer_work_cycles = (uint64_t)UT_TXV_PEER_WORK_NS * rte_get_tsc_hz() / NS_PER_S;
  for (int i = 0; i < 2; i++) {
    slots[i]->ops.get_next_frame =
        slots[i] == v->read_s ? ut_txv_readers_read_frame : ut_txv_readers_peer_frame;
    slots[i]->ops.priv = v;
    slots[i]->queue[MTL_SESSION_PORT_P] = &ctx->zc_queues[MTL_SESSION_PORT_P];
    slots[i]->pacing_burst[MTL_SESSION_PORT_P] = ut_txv_readers_pacing;
    rte_spinlock_init(&mgr->mutex[i]);
    mgr->sessions[i] = slots[i];
  }
  mgr->max_idx = 2;
  v->handle.parent = &ctx->impl;
  v->handle.type = MT_HANDLE_TX_VIDEO;
  v->handle.sch = mt_sch_instance(&ctx->impl, 0);
  v->handle.impl = v->read_s;

  ret = 0;
  while (!ret && started < readers) {
    ret = ut_txv_readers_thread(
        &reader[started], cpus[1 + started],
        started < load->getters ? ut_txv_readers_getter : ut_txv_readers_resetter, v);
    if (!ret) started++;
  }
  if (!ret) ret = ut_txv_readers_thread(&scheduler, cpus[0], ut_txv_readers_scheduler, v);
  if (!ret) pthread_join(scheduler, NULL);
  atomic_store(&v->stop, true);

  /* if the clock fails, the joins time out at once: hung */
  struct timespec deadline = {0};
  if (!clock_gettime(CLOCK_REALTIME, &deadline)) deadline.tv_sec += 5;
  for (int i = 0; i < started; i++) {
    if (pthread_timedjoin_np(reader[i], NULL, &deadline)) out->hung = true;
  }
  out->gets = atomic_load(&v->gets);
  out->resets = atomic_load(&v->resets);
  out->call_err = atomic_load(&v->call_err);
  out->wrapped = atomic_load(&v->wrapped);
  out->compared = atomic_load(&v->compared);
  out->backwards = atomic_load(&v->backwards);

out:
  mgr->sessions[0] = &ctx->session;
  mgr->sessions[1] = NULL;
  mgr->max_idx = 1;
  if (out->hung) return ret; /* a reader still runs on v and its session */
  rte_free(v);
  ut_txv_peer_free(slots[0]);
  ut_txv_peer_free(slots[1]);
  return ret;
}

void ut_txv_check_cached_pacing(long double trs, uint32_t warm_pkts, uint64_t* out_warm,
                                uint64_t* out_near, uint64_t out_tx[17]) {
  struct st_tx_video_pacing p;
  memset(&p, 0, sizeof(p));
  p.trs = trs;
  p.warm_pkts = warm_pkts;
  st_tx_video_pacing_sync(&p);
  *out_warm = st_tx_video_pacing_warmup_ns(&p);
  *out_near = st_tx_video_pacing_near_lead_ns(&p);
  for (uint16_t tx = 0; tx <= ST_TX_VIDEO_MAX_BULK; tx++)
    out_tx[tx] = st_tx_video_pacing_tx_trs(&p, tx);
}

/* ── build oracle ─────────────────────────────────────────────────────── */

#define UT_TXV_ORACLE_POOL (1024)
#define UT_TXV_ORACLE_PAGE (4096)
#define UT_TXV_ORACLE_FRAME_IOVA (0x4000000000ULL)
#define UT_TXV_ORACLE_ST22_PKT_LEN (1152)
#define UT_TXV_ORACLE_FNV_BASIS (0xcbf29ce484222325ULL)

static uint64_t ut_txv_fnv(uint64_t h, const void* p, size_t n) {
  const uint8_t* b = p;

  for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ULL;
  return h;
}

static uint64_t ut_txv_fnv_u64(uint64_t h, uint64_t v) {
  return ut_txv_fnv(h, &v, sizeof(v));
}

static uint64_t ut_txv_oracle_meta(struct rte_mbuf* m, const struct st_frame_trans* frame,
                                   size_t fb_size) {
  uint64_t h = UT_TXV_ORACLE_FNV_BASIS;
  void* priv = st_tx_mbuf_get_priv(m);

  h = ut_txv_fnv_u64(h, m->nb_segs);
  h = ut_txv_fnv_u64(h, m->pkt_len);
  h = ut_txv_fnv_u64(h, m->l2_len);
  h = ut_txv_fnv_u64(h, m->l3_len);
  h = ut_txv_fnv_u64(h, m->ol_flags & RTE_MBUF_F_TX_OFFLOAD_MASK);
  h = ut_txv_fnv_u64(h, rte_mbuf_refcnt_read(m));
  h = ut_txv_fnv_u64(h, st_tx_mbuf_get_idx(m));
  h = ut_txv_fnv_u64(h, st_tx_mbuf_get_tsc(m));
  h = ut_txv_fnv_u64(h, st_tx_mbuf_get_ptp(m));
  h = ut_txv_fnv_u64(h, (uint32_t)st_tx_mbuf_get_vrx_room(m));
  h = ut_txv_fnv_u64(h, priv == frame ? 1 : (priv ? 2 : 0));
  for (const struct rte_mbuf* seg = m; seg; seg = seg->next) {
    h = ut_txv_fnv_u64(h, seg->data_len);
    if (seg == m) continue;
    /* a tail seg: copied into its own room, or pointing into the frame */
    bool in_frame = (uint8_t*)seg->buf_addr >= (uint8_t*)frame->addr &&
                    (uint8_t*)seg->buf_addr < (uint8_t*)frame->addr + fb_size;
    h = ut_txv_fnv_u64(h, rte_mbuf_refcnt_read((struct rte_mbuf*)seg));
    h = ut_txv_fnv_u64(h, !!RTE_MBUF_HAS_EXTBUF(seg));
    h = ut_txv_fnv_u64(h, seg->data_off);
    h = ut_txv_fnv_u64(h, seg->buf_len);
    h = ut_txv_fnv_u64(
        h, in_frame ? (uint64_t)((uint8_t*)seg->buf_addr - (uint8_t*)frame->addr)
                    : UINT64_MAX);
    h = ut_txv_fnv_u64(h, in_frame ? rte_mbuf_iova_get(seg) : 0);
  }
  return h;
}

static int ut_txv_oracle_collect(struct ut_txv_oracle_out* out, int port,
                                 struct rte_ring* ring, struct rte_mbuf** held,
                                 unsigned int* held_cnt,
                                 const struct st_frame_trans* frame, size_t fb_size) {
  struct rte_mbuf* m;

  while (rte_ring_sc_dequeue(ring, (void**)&m) == 0) {
    held[(*held_cnt)++] = m;
    struct ut_txv_oracle_pkt* pkts =
        realloc(out->pkt[port], (out->n[port] + 1) * sizeof(*pkts));
    if (!pkts) return -ENOMEM;
    out->pkt[port] = pkts;
    struct ut_txv_oracle_pkt* p = &pkts[out->n[port]++];
    p->len = 0;
    for (const struct rte_mbuf* seg = m; seg; seg = seg->next) {
      if (p->len + seg->data_len > UT_TXV_ORACLE_PKT_MAX) return -EMSGSIZE;
      memcpy(&p->data[p->len], rte_pktmbuf_mtod(seg, void*), seg->data_len);
      p->len += seg->data_len;
    }
    p->meta = ut_txv_oracle_meta(m, frame, fb_size);
  }
  return 0;
}

static void ut_txv_oracle_hdr(struct ut_txv_ctx* ctx, int port) {
  struct st_rfc4175_video_hdr* hdr = &ctx->session.s_hdr[port];
  uint8_t id = port ? 0x22 : 0x11;

  memset(hdr, port ? 0xee : 0, sizeof(*hdr));
  memset(&hdr->eth.dst_addr, id, RTE_ETHER_ADDR_LEN);
  memset(&hdr->eth.src_addr, id + 1, RTE_ETHER_ADDR_LEN);
  hdr->eth.ether_type = htons(RTE_ETHER_TYPE_IPV4);
  hdr->ipv4.version_ihl = (4 << 4) | (sizeof(struct rte_ipv4_hdr) / 4);
  hdr->ipv4.time_to_live = 64;
  hdr->ipv4.fragment_offset = MT_IP_DONT_FRAGMENT_FLAG;
  hdr->ipv4.next_proto_id = IPPROTO_UDP;
  hdr->ipv4.src_addr = htonl(0xc0a80000 + id);
  hdr->ipv4.dst_addr = htonl(0xef000000 + id);
  hdr->ipv4.hdr_checksum = 0;
  hdr->udp.src_port = htons(20000 + id);
  hdr->udp.dst_port = htons(30000 + id);
  hdr->udp.dgram_cksum = 0;
  if (!port) { /* the R leg's rtp stays junk: its builders must copy the P leg's */
    memset(&hdr->rtp, 0, sizeof(hdr->rtp));
    hdr->rtp.base.version = ST_RVRTP_VERSION_2;
    hdr->rtp.base.payload_type = 112;
    hdr->rtp.base.ssrc = htonl(0x12345678);
  }
}

static void ut_txv_oracle_frame_init(struct st_frame_trans* frame,
                                     struct st_tx_video_session_impl* s, uint8_t* data,
                                     size_t fb_size, struct st_page_info* pages,
                                     uint16_t nb_pages) {
  frame->addr = data;
  frame->iova = UT_TXV_ORACLE_FRAME_IOVA;
  frame->priv = s;
  for (int j = 0; j < ST_FT_SH_INFO_MAX; j++) {
    frame->sh_info[j].free_cb = tv_frame_free_cb;
    frame->sh_info[j].fcb_opaque = frame;
    rte_mbuf_ext_refcnt_set(&frame->sh_info[j], 0);
  }
  frame->sh_cur = &frame->sh_info[0];
  for (uint16_t i = 0; i < nb_pages; i++) { /* pages whose iova are not contiguous */
    pages[i].addr = data + (size_t)i * UT_TXV_ORACLE_PAGE;
    pages[i].len =
        RTE_MIN((size_t)UT_TXV_ORACLE_PAGE, fb_size - (size_t)(i * UT_TXV_ORACLE_PAGE));
    pages[i].iova = UT_TXV_ORACLE_FRAME_IOVA + ((rte_iova_t)i * 3 + 1) * 0x100000;
  }
  frame->page_table = nb_pages ? pages : NULL;
  frame->page_table_len = nb_pages;
}

static struct rte_mempool* ut_txv_oracle_pool(const char* tag, unsigned int idx,
                                              uint16_t priv_size, unsigned int n) {
  char name[RTE_MEMPOOL_NAMESIZE];

  snprintf(name, sizeof(name), "ut_txv_orc_%s_%u", tag, idx);
  return rte_pktmbuf_pool_create(name, n ? n : UT_TXV_ORACLE_POOL, 0, priv_size,
                                 RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
}

void ut_txv_set_oracle_copy_mbufs(ut_txv_ctx* ctx, unsigned int n) {
  ctx->orc_copy_mbufs = n;
}

static unsigned int ut_txv_pool_in_use(struct rte_mempool* mp) {
  return mp ? mp->size - rte_mempool_avail_count(mp) : 0;
}

void ut_txv_set_oracle_copy_refill(ut_txv_ctx* ctx, bool refill) {
  ctx->orc_copy_refill = refill;
}

int ut_txv_oracle_copy_refills(const ut_txv_ctx* ctx) {
  return ctx->orc_copy_refills;
}

int ut_txv_build_ret_code(const ut_txv_ctx* ctx) {
  return ctx->session.stat_build_ret_code;
}

/* an app pkt of an RTP-level frame, its rtp hdr at rtp_off */
static struct rte_mbuf* ut_txv_oracle_rtp_pkt(struct ut_txv_ctx* ctx, uint32_t i,
                                              size_t rtp_off) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mbuf* m = rte_pktmbuf_alloc(s->mbuf_mempool_hdr[MTL_SESSION_PORT_P]);
  size_t payload = 40 + (i * 37) % 200;
  size_t len = rtp_off + sizeof(struct st20_rfc4175_rtp_hdr) + payload;
  uint8_t* data;

  if (!m) return NULL;
  data = (uint8_t*)rte_pktmbuf_append(m, len);
  if (!data) {
    rte_pktmbuf_free(m);
    return NULL;
  }
  memset(data, 0, len);
  struct st20_rfc4175_rtp_hdr* rtp = (struct st20_rfc4175_rtp_hdr*)(data + rtp_off);
  rtp->base.version = ST_RVRTP_VERSION_2;
  rtp->base.payload_type = 112;
  rtp->base.ssrc = htonl(0x12345678);
  rtp->base.tmstamp = htonl(0x11223344);
  rtp->base.seq_number = htons((uint16_t)i);
  rtp->row_number =
      htons((uint16_t)(i | (ctx->session.second_field ? ST20_SECOND_FIELD : 0)));
  rtp->row_length = htons((uint16_t)payload);
  rtp->row_offset = htons((uint16_t)(i * 8));
  for (size_t b = 0; b < payload; b++)
    data[rtp_off + sizeof(*rtp) + b] = (uint8_t)((size_t)(i * 7) + b * 13 + 1);
  if (i == ctx->orc_rtp_pkts - 1) rtp->base.marker = 1;
  return m;
}

int ut_txv_oracle_run(ut_txv_ctx* ctx, const struct ut_txv_oracle_cfg* c,
                      struct ut_txv_oracle_out* out) {
  static unsigned int run_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st20_tx_ops* ops = &s->ops;
  struct st_frame_trans frame;
  struct st_page_info pages[64];
  struct rte_mempool* chain_pool = NULL;
  struct rte_mempool* copy_pool = NULL;
  struct rte_mbuf* held[2 * UT_TXV_ORACLE_POOL];
  unsigned int held_cnt = 0;
  uint8_t* data = NULL;
  size_t fb_size = 0;
  uint16_t nb_pages = 0;
  uint32_t lines;
  int ret = -EINVAL;
  unsigned int idx = run_idx++;
  uint64_t h = UT_TXV_ORACLE_FNV_BASIS;
  bool st22 = c->kind == UT_TXV_ORACLE_ST22;
  bool rtp = c->kind == UT_TXV_ORACLE_RTP;

  memset(out, 0, sizeof(*out));
  memset(&frame, 0, sizeof(frame));
  memset(held, 0, sizeof(held));
  ctx->mock_ptp_ns = 1700000000ULL * NS_PER_S;
  ctx->mock_tsc_ns = 5000000000ULL;
  ctx->app_tfmt = ST10_TIMESTAMP_FMT_TAI;
  ctx->app_timestamp = 0;
  ctx->orc_rtp_pkts = c->rtp_pkts;

  if (!rtp && !st22) {
    ret = ut_txv_init_frame_at(ctx, c->packing, c->fmt, c->width, c->height,
                               c->interlaced, ST_FPS_P25);
    if (ret < 0) return ret;
    lines = c->interlaced ? c->height >> 1 : c->height;
    s->st20_linesize = s->st20_bytes_in_line + c->line_pad;
    fb_size = (size_t)s->st20_linesize * lines;
  } else {
    if (st_get_fps_timing(ST_FPS_P25, &s->fps_tm) < 0) return -EINVAL;
    s->fps_tm.sampling_clock_rate = ST10_VIDEO_SAMPLING_RATE_90K;
    ops->fps = ST_FPS_P25;
    ops->interlaced = c->interlaced;
    s->st20_pkt_idx = 0;
    s->pacing.frame_time = (long double)s->fps_tm.den * NS_PER_S / s->fps_tm.mul;
    if (rtp) {
      ops->type = ST20_TYPE_RTP_LEVEL;
      s->st20_total_pkts = (int)c->rtp_pkts;
      s->pacing.trs = (long double)s->pacing.frame_time / c->rtp_pkts;
    } else {
      ops->type = ST20_TYPE_FRAME_LEVEL;
      s->s_type = MT_ST22_HANDLE_TX_VIDEO;
      s->st20_pkt_len = UT_TXV_ORACLE_ST22_PKT_LEN;
      s->st22_codestream_size = c->codestream;
      s->st20_total_pkts = (int)((c->codestream + s->st20_pkt_len - 1) / s->st20_pkt_len);
      s->pacing.trs = (long double)s->pacing.frame_time / s->st20_total_pkts;
      fb_size = c->codestream;
    }
    st_tx_video_pacing_sync(&s->pacing);
  }
  s->pacing.reactive = 1.0;
  s->pacing.tr_offset = 200000;
  s->pacing.vrx = 8;
  s->pacing.vrx_room_ns = 1234;
  s->pacing.max_onward_epochs = 3;

  ops->num_port = c->num_port;
  s->tx_no_chain = c->no_chain;
  s->tx_direct_chain = c->direct_chain && !c->no_chain;
  s->multi_src_port = c->multi_src_port;
  s->second_field = c->second_field;
  s->bulk = ST_SESSION_MAX_BULK;
  s->socket_id = (int)rte_socket_id();
  s->st20_seq_id = 0x0001fff8; /* wraps the 16-bit seq into the extension */
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  s->st20_frames_cnt = 1;
  s->st20_fb_size = fb_size;
  ops->get_next_frame = ut_txv_get_next_frame;
  ops->notify_frame_done = ut_txv_notify_frame_done;
  ops->notify_rtp_done = ut_txv_notify_rtp_done;
  ops->priv = ctx;
  for (int p = 0; p < c->num_port; p++) {
    s->port_maps[p] = (enum mtl_port)p;
    s->eth_ipv4_cksum_offload[p] = !c->sw_cksum;
    ut_txv_oracle_hdr(ctx, p);
    s->mbuf_mempool_hdr[p] =
        ut_txv_oracle_pool("hdr", idx * 2 + p, sizeof(struct mt_muf_priv_data), 0);
    char ring_name[RTE_RING_NAMESIZE];
    snprintf(ring_name, sizeof(ring_name), "ut_txv_orc_ring_%u", idx * 2 + p);
    s->ring[p] = ut_ring_create(ring_name, 64);
    if (!s->mbuf_mempool_hdr[p] || !s->ring[p]) goto out;
    memcpy(out->hdr[p], &s->s_hdr[p], UT_TXV_ORACLE_HDR_LEN);
  }
  if (!c->no_chain) {
    chain_pool = ut_txv_oracle_pool("chain", idx, 0, 0);
    copy_pool = ut_txv_oracle_pool("copy", idx, 0, ctx->orc_copy_mbufs);
    s->mbuf_mempool_chain = chain_pool;
    s->mbuf_mempool_copy_chain = copy_pool;
    if (!chain_pool || !copy_pool) goto out;
  }

  if (!rtp) {
    data = malloc(fb_size);
    if (!data) goto out;
    for (size_t i = 0; i < fb_size; i++) {
      bool pad = !st22 && (i % s->st20_linesize) >= (size_t)s->st20_bytes_in_line;
      data[i] = pad ? 0xee : (uint8_t)((i * 2654435761u) >> 24);
    }
    if (c->page_table) nb_pages = (fb_size + UT_TXV_ORACLE_PAGE - 1) / UT_TXV_ORACLE_PAGE;
    if (nb_pages > RTE_DIM(pages)) goto out;
    ut_txv_oracle_frame_init(&frame, s, data, fb_size, pages, nb_pages);
    s->st20_frames = &frame;
  }
  if (st22) {
    memset(&ctx->st22_info, 0, sizeof(ctx->st22_info));
    ctx->st22_info.get_next_frame = ut_txv_st22_get_next_frame;
    for (int p = 0; p < c->num_port; p++) {
      struct st22_rfc9134_rtp_hdr* t = &ctx->st22_info.rtp_hdr[p];
      memset(t, p ? 0xee : 0, sizeof(*t));
      if (!p) {
        t->base.version = ST_RVRTP_VERSION_2;
        t->base.payload_type = 98;
        t->base.ssrc = htonl(0x12345678);
      }
    }
    s->st22_info = &ctx->st22_info;
  }
  if (rtp) {
    char ring_name[RTE_RING_NAMESIZE];

    snprintf(ring_name, sizeof(ring_name), "ut_txv_orc_app_%u", idx);
    s->packet_ring = ut_ring_create(ring_name, 256);
    if (!s->packet_ring) goto out;
    for (uint32_t i = 0; i < c->rtp_pkts; i++) {
      struct rte_mbuf* m =
          ut_txv_oracle_rtp_pkt(ctx, i, c->no_chain ? sizeof(struct mt_udp_hdr) : 0);
      if (!m || rte_ring_sp_enqueue(s->packet_ring, m) < 0) goto out;
    }
  }

  ut_txv_null_refs = 0;
  ret = 0;
  for (int it = 0; it < 1000 && !ret; it++) {
    ut_txv_tasklet_handler(&ctx->mgr);
    for (int p = 0; p < c->num_port && !ret; p++)
      ret = ut_txv_oracle_collect(out, p, s->ring[p], held, &held_cnt, &frame, fb_size);
    if (ctx->orc_copy_refill &&
        s->stat_build_ret_code == -STI_FRAME_PKT_ALLOC_COPY_FAIL) {
      ctx->orc_copy_refills++;
      for (unsigned int i = 0; i < held_cnt; i++) rte_pktmbuf_free(held[i]);
      held_cnt = 0;
    }
    if (rtp ? s->st20_pkt_idx >= s->st20_total_pkts
            : s->port_user_stats.common.port[MTL_SESSION_PORT_P].frames >= 1)
      break;
    if (it == 999) ret = -ETIMEDOUT;
  }
  if (ret) goto out;

  for (int p = 0; p < MTL_SESSION_PORT_MAX; p++) {
    h = ut_txv_fnv_u64(h, s->port_user_stats.common.port[p].build);
    h = ut_txv_fnv_u64(h, s->port_user_stats.common.port[p].frames);
  }
  h = ut_txv_fnv_u64(h, s->port_user_stats.stat_pkts_dummy);
  h = ut_txv_fnv_u64(h, s->port_user_stats.stat_pkts_chain_realloc_fail);
  h = ut_txv_fnv_u64(h, s->port_user_stats.stat_interlace_first_field);
  h = ut_txv_fnv_u64(h, s->port_user_stats.stat_interlace_second_field);
  h = ut_txv_fnv_u64(h, s->st20_seq_id);
  h = ut_txv_fnv_u64(h, s->st20_pkt_idx);
  if (!rtp) { /* the ext refs the builders took on the frame, before the pkts are freed */
    h = ut_txv_fnv_u64(h, (uint64_t)rte_atomic32_read(&frame.refcnt));
    h = ut_txv_fnv_u64(h, rte_mbuf_ext_refcnt_read(frame.sh_cur));
  }

out:
  for (unsigned int i = 0; i < held_cnt; i++) rte_pktmbuf_free(held[i]);
  if (!ret && !rtp) {
    h = ut_txv_fnv_u64(h, (uint64_t)rte_atomic32_read(&frame.refcnt));
    h = ut_txv_fnv_u64(h, (uint64_t)ctx->notify_frame_done_calls);
  }
  if (!ret) out->state = h;
  for (int p = 0; p < MTL_SESSION_PORT_MAX; p++) {
    if (s->ring[p]) {
      ut_ring_drain(s->ring[p]);
      rte_ring_free(s->ring[p]);
      s->ring[p] = NULL;
    }
    out->mbufs_out += ut_txv_pool_in_use(s->mbuf_mempool_hdr[p]);
    rte_mempool_free(s->mbuf_mempool_hdr[p]);
    s->mbuf_mempool_hdr[p] = NULL;
  }
  if (s->packet_ring) {
    ut_ring_drain(s->packet_ring);
    rte_ring_free(s->packet_ring);
    s->packet_ring = NULL;
  }
  out->null_refs = ut_txv_null_refs;
  out->mbufs_out += ut_txv_pool_in_use(chain_pool) + ut_txv_pool_in_use(copy_pool);
  rte_mempool_free(chain_pool);
  rte_mempool_free(copy_pool);
  s->mbuf_mempool_chain = NULL;
  s->mbuf_mempool_copy_chain = NULL;
  s->st22_info = NULL;
  s->st20_frames = NULL;
  free(data);
  return ret;
}

void ut_txv_oracle_release(struct ut_txv_oracle_out* out) {
  free(out->pkt[0]);
  free(out->pkt[1]);
  memset(out, 0, sizeof(*out));
}

void ut_txv_set_time_measure(ut_txv_ctx* ctx, bool enable, uint64_t next_frame_ns) {
  if (enable)
    ctx->impl.user_para.flags |= MTL_FLAG_TASKLET_TIME_MEASURE;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_TASKLET_TIME_MEASURE;
  ctx->app_next_frame_ns = next_frame_ns;
}

bool ut_txv_stamp_all(const ut_txv_ctx* ctx) {
  return ctx->session.stamp_all;
}

int ut_txv_run_rtp_r_alloc_fail(ut_txv_ctx* ctx, unsigned int r_mbufs,
                                struct ut_txv_pool_out* out) {
  static unsigned int run_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mempool* app_pool = NULL;
  struct rte_mempool* r_pool = NULL;
  struct rte_mempool* hdr_p = NULL;
  char name[RTE_MEMPOOL_NAMESIZE];
  unsigned int idx = run_idx++;
  int ret = -1;

  memset(out, 0, sizeof(*out));
  snprintf(name, sizeof(name), "ut_txv_rfail_app_%u", idx);
  app_pool = rte_pktmbuf_pool_create(name, 16, 0, sizeof(struct mt_muf_priv_data),
                                     RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  snprintf(name, sizeof(name), "ut_txv_rfail_r_%u", idx);
  r_pool = rte_pktmbuf_pool_create(name, r_mbufs, 0, sizeof(struct mt_muf_priv_data),
                                   RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  if (!app_pool || !r_pool) goto out;
  for (int port = 0; port < 2; port++)
    if (ut_txv_tx_leg_init(ctx, port, 0) < 0) goto out;
  rte_mempool_free(s->mbuf_mempool_hdr[MTL_SESSION_PORT_R]);
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = r_pool;
  s->socket_id = (int)rte_socket_id();
  s->tx_no_chain = true;
  s->bulk = ST_SESSION_MAX_BULK;
  s->ops.num_port = 2;
  s->ops.type = ST20_TYPE_RTP_LEVEL;
  s->ops.notify_rtp_done = ut_txv_notify_rtp_done;
  s->ops.rtp_ring_size = 64;
  s->st20_total_pkts = 64;
  s->st20_pkt_idx = 0;
  if (tv_init_packet_ring(&ctx->mgr, s) < 0) goto out;
  /* a bulk of app pkts, each with room for the udp headers it is built in */
  hdr_p = s->mbuf_mempool_hdr[MTL_SESSION_PORT_P];
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = app_pool;
  ctx->orc_rtp_pkts = s->bulk;
  for (unsigned int i = 0; i < s->bulk; i++) {
    struct rte_mbuf* m = ut_txv_oracle_rtp_pkt(ctx, i, sizeof(struct mt_udp_hdr));
    if (!m || rte_ring_sp_enqueue(s->packet_ring, m) < 0) goto out;
  }
  s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = hdr_p;
  out->app_free_before = rte_mempool_avail_count(app_pool);
  ut_txv_run_pools[0] = app_pool;
  ut_txv_run_pools[1] = r_pool;
  ut_txv_run_pools[2] = hdr_p;
  ut_txv_unset_frees = 0;
  ut_txv_tasklet_handler(&ctx->mgr);
  memset(ut_txv_run_pools, 0, sizeof(ut_txv_run_pools));
  out->unset_frees = ut_txv_unset_frees;
  out->ret_code = s->stat_build_ret_code;
  out->pkt_idx = s->st20_pkt_idx;
  for (int port = 0; port < 2; port++) ut_ring_drain(s->ring[port]);
  ut_txv_rtp_teardown(ctx);
  out->app_free_after = rte_mempool_avail_count(app_pool);
  out->r_free_after = rte_mempool_avail_count(r_pool);
  out->app_total = app_pool->size;
  out->r_total = r_pool->size;
  ret = 0;

out:
  ut_txv_rtp_teardown(ctx);
  if (s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] == app_pool)
    s->mbuf_mempool_hdr[MTL_SESSION_PORT_P] = hdr_p;
  if (s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] == r_pool)
    s->mbuf_mempool_hdr[MTL_SESSION_PORT_R] = NULL;
  for (int port = 0; port < 2; port++) ut_txv_tx_leg_uinit(ctx, port);
  rte_mempool_free(r_pool);
  rte_mempool_free(app_pool);
  return ret;
}

/* fills ring up to one pkt short of a bulk with mbufs of the filler pool */
static int ut_txv_refuse_bulk(struct rte_ring* ring, struct rte_mempool* filler,
                              unsigned int bulk) {
  while (rte_ring_free_count(ring) >= bulk) {
    struct rte_mbuf* m = rte_pktmbuf_alloc(filler);
    if (!m) return -ENOMEM;
    if (rte_ring_sp_enqueue(ring, m) < 0) {
      rte_pktmbuf_free(m);
      return -ENOSPC;
    }
  }
  return 0;
}

int ut_txv_run_enqueue_refusals(ut_txv_ctx* ctx, int total_pkts, unsigned int bulk,
                                const uint8_t* refuse, int nb_refuse,
                                struct ut_txv_refuse_out* out) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_frame_trans frame = {0};
  uint8_t frame_data[UT_TXV_REFUSE_PKTS_MAX * UT_TXV_FRAME_SIZE] = {0};
  struct rte_mempool* filler = ut_pool();
  int ret = -1;

  memset(out, 0, sizeof(*out));
  if (total_pkts > UT_TXV_REFUSE_PKTS_MAX) return -EINVAL;
  for (int port = 0; port < 2; port++)
    if (ut_txv_tx_leg_init(ctx, port, 0) < 0) goto out;
  ut_txv_frame_setup(ctx, &frame, frame_data, total_pkts);
  s->st20_frame_size = (size_t)total_pkts * UT_TXV_FRAME_SIZE;
  s->st20_fb_size = s->st20_frame_size;
  s->ops.height = total_pkts;
  s->ops.num_port = 2;
  s->bulk = bulk;
  for (int port = 0; port < 2; port++) {
    out->in_order[port] = true;
    s->port_maps[port] = (enum mtl_port)port;
  }
  ctx->notify_frame_done_calls = 0;
  for (int v = 0; v < 64; v++) {
    for (int port = 0; v < nb_refuse && port < 2; port++)
      if ((refuse[v] & (1 << port)) &&
          ut_txv_refuse_bulk(s->ring[port], filler, bulk) < 0)
        goto out;
    ut_txv_tasklet_handler(&ctx->mgr);
    ctx->app_busy = true; /* one frame */
    out->visits++;
    for (int port = 0; port < 2; port++) {
      struct rte_mbuf* m;
      while (rte_ring_sc_dequeue(s->ring[port], (void**)&m) == 0) {
        if (m->pool != filler) {
          uint32_t idx = st_tx_mbuf_get_idx(m);
          if (idx != ST_TX_DUMMY_PKT_IDX) {
            if (idx != (uint32_t)out->pkts[port]) out->in_order[port] = false;
            out->pkts[port]++;
          }
        }
        rte_pktmbuf_free(m);
      }
    }
    if (v >= nb_refuse && s->st20_frame_stat == ST21_TX_STAT_WAIT_FRAME &&
        !s->inflight[MTL_SESSION_PORT_P][0] && !s->inflight[MTL_SESSION_PORT_R][0])
      break;
  }
  out->done_calls = ctx->notify_frame_done_calls;
  out->frame_refcnt = rte_atomic32_read(&frame.refcnt);
  for (int port = 0; port < 2; port++) out->held[port] = s->inflight_cnt[port];
  out->pools_full = true;
  for (int port = 0; port < 2; port++) {
    struct rte_mempool* pool = s->mbuf_mempool_hdr[port];
    if (rte_mempool_avail_count(pool) != pool->size) out->pools_full = false;
  }
  ret = 0;

out:
  ctx->app_busy = false;
  for (int port = 0; port < 2; port++) ut_txv_tx_leg_uinit(ctx, port);
  s->st20_frames = NULL;
  return ret;
}

#include "experimental/media_time_harness.h"

enum { UT_TXV_APP_PKTS = 4 };
static uint8_t ut_txv_app_data[UT_TXV_APP_PKTS * UT_TXV_FRAME_SIZE];

static void* ut_txv_app_create(ut_txv_ctx* ctx, const struct st20_tx_ops* st20,
                               struct st22_tx_ops* st22, int pkts) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st20_tx_ops ops;

  if (pkts > UT_TXV_APP_PKTS) return NULL;
  if (st22)
    tv_st22_to_st20_ops(st22, &ops);
  else
    ops = *st20;
  if (ut_txv_tx_path_init(ctx) < 0) return NULL;
  /* the epochs, TR offset and VRX of a real 1080 line session, TSC pacing */
  if (ut_txv_init_pacing(ctx, 1080, ops.interlaced, ops.fps) < 0) return NULL;
  s->st20_total_pkts = ops.interlaced ? 2058 : 4115; /* 1080 lines BPM */
  tv_init_pacing(&ctx->impl, s);
  if (st22) s->pacing.vrx = 0; /* its trs follows the 1 pkt codestream */
  struct {
    struct st_frame_trans frames[UT_APP_FRAMES];
    struct st_tx_video_session_handle_impl handle;
    struct st22_tx_video_session_handle_impl handle22;
  }* app = calloc(1, sizeof(*app));
  struct st_frame_trans* frames = (void*)app;
  if (!frames) return NULL;
  ut_txv_frame_setup(ctx, frames, ut_txv_app_data, pkts);
  for (int i = 0; i < UT_APP_FRAMES; i++) {
    frames[i].addr = ut_txv_app_data;
    frames[i].idx = i;
    frames[i].priv = s;
  }
  s->st20_frames_cnt = UT_APP_FRAMES;
  s->st20_frame_size = (size_t)pkts * UT_TXV_FRAME_SIZE;
  s->st20_fb_size = s->st20_frame_size;
  s->ops.height = pkts;
  s->ops.flags = ops.flags;
  s->ops.interlaced = ops.interlaced;
  s->ops.rtp_timestamp_delta_us = ops.rtp_timestamp_delta_us;
  s->ops.priv = ops.priv;
  s->ops.get_next_frame = ops.get_next_frame;
  s->ops.notify_frame_done = ops.notify_frame_done;
  s->ops.notify_frame_late = ops.notify_frame_late;
  s->s_type = st22 ? MT_ST22_HANDLE_TX_VIDEO : MT_HANDLE_TX_VIDEO;
  if (st22) {
    memset(&ctx->st22_info, 0, sizeof(ctx->st22_info));
    ctx->st22_info.get_next_frame = st22->get_next_frame;
    ctx->st22_info.notify_frame_done = st22->notify_frame_done;
    s->st22_info = &ctx->st22_info;
    s->st22_codestream_size = UT_TXV_FRAME_SIZE;
  }
  app->handle.type = MT_HANDLE_TX_VIDEO;
  app->handle.impl = s;
  app->handle22.type = MT_ST22_HANDLE_TX_VIDEO;
  app->handle22.impl = s;
  return st22 ? (void*)&app->handle22 : (void*)&app->handle;
}

st20_tx_handle ut_txv_app_create_st20(void* session, struct st20_tx_ops* ops, int pkts) {
  return ut_txv_app_create(session, ops, NULL, pkts);
}

st22_tx_handle ut_txv_app_create_st22(void* session, struct st22_tx_ops* ops, int pkts) {
  return ut_txv_app_create(session, NULL, ops, pkts);
}

void ut_txv_app_teardown(ut_txv_ctx* ctx) {
  ut_txv_tx_path_uinit(ctx);
  free(ctx->session.st20_frames);
  ctx->session.st20_frames = NULL;
  ctx->session.st22_info = NULL;
}

int ut_txv_app_run(ut_txv_ctx* ctx, uint64_t now, int visits, struct ut_app_pkt* pkts,
                   int max) {
  struct rte_mbuf* m;
  int n = 0;

  ctx->mock_ptp_ns = now;
  ctx->mock_tsc_ns = now;
  for (int i = 0; i < visits; i++) ut_txv_tasklet_handler(&ctx->mgr);
  while (n < max &&
         !rte_ring_sc_dequeue(ctx->session.ring[MTL_SESSION_PORT_P], (void**)&m)) {
    struct st_rfc3550_rtp_hdr* rtp =
        rte_pktmbuf_mtod_offset(m, struct st_rfc3550_rtp_hdr*, sizeof(struct mt_udp_hdr));
    pkts[n].rtp = ntohl(rtp->tmstamp);
    pkts[n++].tsc = st_tx_mbuf_get_tsc(m);
    rte_pktmbuf_free(m);
  }
  return n;
}
