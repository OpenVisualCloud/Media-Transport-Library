/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <float.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "dev/mt_dev.h"
#include "mt_main.h"
#include "st2110/st_tx_video_session.h"
#include "st2110/st_video_transmitter.h"

#define UT_TRS_MAX_TSC_SCRIPT 64
#define UT_TRS_NIC_FIFO 8192
#define UT_TRS_RL_MAX_PKTS 32 /* the most pkts of one ut_trs_rl_xmit() */
#define UT_TRS_MAX_SEND_HISTORY 8
#define UT_TRS_MAX_BURST_COST 64
#define UT_TRS_MAX_CPU_STALLS 256
#define UT_TRS_PAD_SIZE 1262 /* the NORMAL pad of 1080p59 GPM */
#define UT_TRS_MAX_FRAMES 4
#define UT_TRS_WIRE_MAX 16384
#define UT_TRS_SENT_MAX 128
#define UT_TRS_FRAME_TRS 1000 /* ns */
#define UT_TRS_FRAME_STEPS 1000000

/* pads accepted on a port ahead of its first real packet */
struct ut_trs_train {
  long double drained_tsc; /* when the shaper finishes the pads */
  long double full_tsc;    /* when it last started them from a full bucket */
  uint64_t real_tsc;       /* when the first real packet was queued */
  uint32_t pads;
  bool closed;
};

struct ut_trs_ctx {
  struct mtl_main_impl impl;
  struct st_tx_video_sessions_mgr mgr; /* the session's alone, without a scheduler */
  struct st_tx_video_session_impl session;
  int queue_tag[MTL_SESSION_PORT_MAX]; /* s->queue[] identity for the burst mock */
  struct rte_mbuf* pad_mbuf;
  struct rte_mbuf* inflight_mbuf;
  struct rte_mbuf* inflight2_mbuf;
  struct rte_mbuf* redundant_inflight_mbuf;

  uint64_t tsc_script[UT_TRS_MAX_TSC_SCRIPT];
  int tsc_script_len;
  int tsc_script_pos;
  uint64_t last_tsc;
  uint64_t tsc_skew; /* added to the script, the stalls so far */
  uint32_t stall_call;
  uint64_t stall_ns;
  bool stall_after_doorbell;
  bool stall_by_frame; /* ut_trs_set_frame_burst_stall() picks stall_call */
  uint32_t stall_nth;  /* its pad call, 0 for packet 0's */
  uint32_t pad_calls;  /* the calls with port P pads ahead of its first real pkt */
  uint64_t stall_end_tsc;

  uint32_t pad_send_count;
  uint32_t real_send_count;
  uint32_t burst_call_count;
  uint64_t last_pad_send_tsc;
  uint32_t last_pad_len;
  uint64_t last_real_send_tsc;
  uint32_t send_history[UT_TRS_MAX_SEND_HISTORY];
  uint32_t send_history_count;
  struct ut_trs_train train[MTL_SESSION_PORT_MAX];
  long double shaper_bucket_ns[MTL_SESSION_PORT_MAX]; /* 0: the plan's bucket_ns */
  long double timeslot_ns[MTL_SESSION_PORT_MAX];      /* 0: a fluid shaper */
  long double timeslot_phase_ns[MTL_SESSION_PORT_MAX];
  /* ut_trs_set_shaper_small_pads() */
  uint16_t small_pad_len[MTL_SESSION_PORT_MAX];
  long double small_pad_pads[MTL_SESSION_PORT_MAX];
  /* ut_trs_set_shaper_charge() */
  long double charge_normal_ns[MTL_SESSION_PORT_MAX];
  uint16_t charge_bytes[MTL_SESSION_PORT_MAX];
  bool burst_force_fail;
  uint16_t burst_accept_limit;
  uint32_t refuse_call, refuse_calls; /* ut_trs_set_burst_refuse() */
  uint64_t refuse_from, refuse_to;    /* ut_trs_set_burst_refuse_window() */
  uint64_t cost_d_ns[UT_TRS_MAX_BURST_COST];
  uint64_t cost_g_ns[UT_TRS_MAX_BURST_COST];
  int cost_n;
  uint32_t cost_i;
  uint64_t cost_g_pending; /* lands on the read after the return stamp */
  /* the lcore thread stops cpu_stall_ns[i] at mock time cpu_stall_at[i], sorted */
  uint64_t cpu_stall_at[UT_TRS_MAX_CPU_STALLS];
  uint64_t cpu_stall_ns[UT_TRS_MAX_CPU_STALLS];
  int cpu_stalls, cpu_stall_next;
  bool cost_stamp_pending;
  /* the next tsc read begins a transmitter call, and stands for its read of visit_tsc */
  bool visit_pending;
  uint64_t visit_lag_ns; /* ut_trs_set_visit_lag_ns(), for the next call only */
  uint32_t refcnt_since_tsc;
  uint32_t max_refcnt_before_burst;
  /* the PMD of a reclaiming port: done rs batches it has not freed yet */
  /* done batches, oldest first, in groups of one free cost */
  struct {
    uint32_t batches;
    uint64_t free_ns;
  } pmd_done[4];
  int pmd_groups;
  uint32_t pmd_frees;
  uint32_t pmd_pad_burst_frees;
  uint32_t reclaim_calls;
  /* the packet 0 path: frame starts, RTCP buffering, calls with pads and pkts */
  uint32_t frame_starts;
  void* frame_start_frame;
  uint32_t rtcp_buffered, rtcp_buffered_pads;
  uint32_t mixed_calls;
  uint16_t mixed_accept;   /* 0: all; else a call with pads and pkts takes this many */
  uint64_t mixed_stall_ns; /* such a call stalls this long before its doorbell */

  /* stream mode: a NIC TX queue of nic_desc descriptors, each pkt takes nb_segs of
   * them until the shaper finishes it, one pkt per trs */
  uint16_t nic_desc;
  uint32_t nic_burst_ns; /* the CPU time of each NIC burst */
  uint32_t nic_used;
  long double nic_done[UT_TRS_NIC_FIFO]; /* when each queued pkt leaves the wire */
  uint16_t nic_segs[UT_TRS_NIC_FIFO];
  uint32_t nic_head, nic_tail;
  long double nic_last_done;
  long double nic_first_done;
  uint64_t nic_pkts;
  long double nic_max_late;
  long double nic_max_late_vs_target;
  /* ut_trs_set_stream_shaper(): a token bucket of nic_bucket_ns, at one pkt a trs */
  long double nic_bucket_ns;
  long double nic_full_tsc; /* when the bucket is full again */
  /* ut_trs_set_stream_cinst(): the ST 2110-21 network compatibility bucket of the stream
   * pkts, draining one each cinst_drain_ns from mock time 0 */
  long double cinst_drain_ns;
  uint64_t cinst_drains;
  uint32_t cinst, cinst_max;
  uint64_t stream_pkts_left;       /* stream pkts the shaper started */
  long double stream_pkt0_late_ns; /* see ut_trs_stream_pkt0_late_ns() */
  long double stream_min_late_ns;  /* see ut_trs_stream_min_late_ns() */
  long double nic_pkt_ns;          /* ut_trs_set_stream_nic_pkt_ns(), 0: trs */
  uint64_t stream_pkt0_stall_ns;   /* ut_trs_set_stream_pkt0_stall() */
  /* ut_trs_stream_frames(): frame_pkts pkts a frame, packet 0 of frame k due at
   * stream_first_tsc + k frame_ns */
  uint32_t stream_frame_pkts;
  uint64_t stream_frame_ns, stream_first_tsc, stream_frame;
  uint64_t stream_target_tsc; /* 0: stream pkts are not stamped */
  uint32_t stream_build;      /* pkts the builder adds a call, 0: fills the ring */
  uint16_t stream_segs;
  uint32_t stream_idx;
  struct rte_mempool* stream_pool;

  const uint64_t* clock; /* a scheduler's lcore clock: mt_get_tsc() reads only it */

  /* ut_trs_fuzz(): the NIC takes at most fuzz_accept pkts a call (-1: no limit), and
   * checks the stream pkts it takes: in sequence (m->hash.usr), never a dummy */
  int fuzz_accept;
  uint32_t fuzz_last_seq;
  uint64_t fuzz_clock_max; /* the latest the clock read in a visit */
  char fuzz_detail[160];   /* the pkt that broke a NIC check */
  char fuzz_msg[256];

  /* ut_trs_set_poison(): a stream mbuf the transmitter or the NIC frees gets these as
   * its index and stamps, so a read of it after the free shows */
  bool poison;
  uint32_t poison_idx;
  uint64_t poison_tsc;
  uint32_t nic_pads; /* the pads the stream NIC took */
  const char* fuzz_violation;

  /* ut_trs_enqueue_first_bulk(): its pkts, with a reference of the harness each */
  struct rte_mbuf* bulk_pkts[ST_TX_VIDEO_MAX_BULK];
  uint16_t bulk_pkts_n;

  /* frames mode: the pkts of ut_trs_run_frames(), freed once a burst returned, and what
   * every burst took, in order */
  struct rte_mempool* frame_pool;
  struct rte_mbuf* sent[UT_TRS_SENT_MAX];
  uint32_t sent_count;
  uint64_t frame_target[UT_TRS_MAX_FRAMES];
  int feed_frame;
  int feed_next; /* < 0: the lead pkts before frame 0 */
  uint32_t burst_fail_every;
  uint32_t* wire; /* UT_TRS_WIRE_MAX entries a port */
  uint64_t* wire_tsc;
  uint32_t wire_count[MTL_SESSION_PORT_MAX];
};

#include "session/st_video_transmitter_harness.h"

static void ut_trs_cpu_stalls(struct ut_trs_ctx* ctx, uint64_t from);

static uint32_t ut_trs_tsc_reads;

static uint64_t ut_trs_tsc_time_fn(struct mtl_main_impl* impl) {
  struct ut_trs_ctx* ctx = (struct ut_trs_ctx*)impl; /* impl is ctx's first member */
  ut_trs_tsc_reads++;
  if (ctx->clock) return *ctx->clock;
  int len = ctx->tsc_script_len;
  int pos = ctx->tsc_script_pos++;
  /* the first read starts the clock: the stalls before it are not the tasklet's */
  const uint64_t from = pos ? ctx->last_tsc : UINT64_MAX;
  ctx->refcnt_since_tsc = 0;
  if (ctx->cost_stamp_pending) {
    ctx->cost_stamp_pending = false;
  } else {
    ctx->tsc_skew += ctx->cost_g_pending;
    ctx->cost_g_pending = 0;
  }
  if (!len) return ++ctx->last_tsc;
  if (pos < len) {
    ctx->last_tsc = ctx->tsc_script[pos] + ctx->tsc_skew;
  } else {
    /* Keep exhausted scripts monotonic. */
    uint64_t step = (len >= 2) ? ctx->tsc_script[len - 1] - ctx->tsc_script[len - 2] : 0;
    if (!step) step = 1;
    ctx->last_tsc = ctx->tsc_script[len - 1] + step * (pos - len + 1) + ctx->tsc_skew;
  }
  ut_trs_cpu_stalls(ctx, from);
  if (ctx->visit_pending) {
    ctx->visit_pending = false;
    ctx->mgr.visit_tsc = ctx->last_tsc;
  }
  return ctx->last_tsc;
}

/* outside a scheduler, each call of ctx is a transmitter call of its own */
static void ut_trs_visit_alone(struct ut_trs_ctx* ctx) {
  ctx->visit_pending = ctx->session.mgr == &ctx->mgr;
  /* until that read, the call began at the latest time known */
  if (ctx->visit_pending) ctx->mgr.visit_tsc = ctx->clock ? *ctx->clock : ctx->last_tsc;
  if (ctx->visit_pending && ctx->visit_lag_ns) {
    ctx->mgr.visit_tsc -= ctx->visit_lag_ns;
    ctx->visit_pending = false;
    ctx->visit_lag_ns = 0;
  }
}

static uint32_t ut_trs_ptp_reads;

static uint64_t ut_trs_ptp_time_fn(struct mtl_main_impl* impl, enum mtl_port port) {
  struct ut_trs_ctx* ctx = (struct ut_trs_ctx*)impl;
  MTL_MAY_UNUSED(port);
  ut_trs_ptp_reads++;
  return ctx->last_tsc;
}

/* mt_txq_burst() has no private context argument. */
static struct ut_trs_ctx* ut_trs_active_ctx;

static struct rte_mempool* ut_trs_priv_pool(void);
static void ut_trs_rl_pkts_free(struct rte_mbuf** pkts, uint16_t n);

static void ut_trs_advance(struct ut_trs_ctx* ctx, uint64_t ns) {
  ctx->tsc_skew += ns;
  ctx->last_tsc += ns;
}

/* the stalls at instants the tasklet's own time moved over since from, a stall before a
 * doorbell when inside a burst's cost */
static void ut_trs_cpu_stalls(struct ut_trs_ctx* ctx, uint64_t from) {
  while (ctx->cpu_stall_next < ctx->cpu_stalls &&
         ctx->cpu_stall_at[ctx->cpu_stall_next] <= ctx->last_tsc) {
    if (ctx->cpu_stall_at[ctx->cpu_stall_next] > from)
      ut_trs_advance(ctx, ctx->cpu_stall_ns[ctx->cpu_stall_next]);
    ctx->cpu_stall_next++;
  }
}

static void ut_trs_burst_cost(struct ut_trs_ctx* ctx) {
  uint32_t i = ctx->cost_i++ % ctx->cost_n;
  const uint64_t from = ctx->last_tsc;

  ut_trs_advance(ctx, ctx->cost_g_pending + ctx->cost_d_ns[i]);
  ut_trs_cpu_stalls(ctx, from);
  ctx->cost_g_pending = ctx->cost_g_ns[i];
  ctx->cost_stamp_pending = true;
}

static void ut_trs_burst_stall(struct ut_trs_ctx* ctx, bool after_doorbell) {
  if (!ctx->stall_ns || ctx->burst_call_count != ctx->stall_call) return;
  if (ctx->stall_after_doorbell != after_doorbell) return;
  ut_trs_advance(ctx, ctx->stall_ns);
  ctx->stall_end_tsc = ctx->last_tsc;
}

static void ut_trs_frame_stall_call(struct ut_trs_ctx* ctx, struct mt_txq_entry* entry,
                                    struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  if (!ctx->stall_by_frame || ctx->stall_call || !nb_pkts) return;
  if (entry != (struct mt_txq_entry*)&ctx->queue_tag[MTL_SESSION_PORT_P]) return;
  if (ctx->train[MTL_SESSION_PORT_P].closed) return;
  bool pads = tx_pkts[0]->pool != ut_trs_priv_pool();
  bool pkt0 = tx_pkts[nb_pkts - 1]->pool == ut_trs_priv_pool();
  if (pads) ctx->pad_calls++;
  if (ctx->stall_nth ? pads && ctx->pad_calls == ctx->stall_nth : pkt0)
    ctx->stall_call = ctx->burst_call_count;
}

/* a stream pkt the shaper started at t enters the CINST bucket */
static void ut_trs_cinst_add(struct ut_trs_ctx* ctx, long double t) {
  uint64_t drains = (uint64_t)(t / ctx->cinst_drain_ns);

  if (drains > ctx->cinst_drains) {
    uint64_t n = drains - ctx->cinst_drains;
    ctx->cinst = n >= ctx->cinst ? 0 : ctx->cinst - (uint32_t)n;
    ctx->cinst_drains = drains;
  }
  ctx->cinst++;
  ctx->cinst_max = RTE_MAX(ctx->cinst_max, ctx->cinst);
}

static void ut_trs_poison_freed(const struct ut_trs_ctx* ctx, struct rte_mbuf* m) {
  if (!ctx || !ctx->poison || !m || m->pool != ctx->stream_pool ||
      rte_mbuf_refcnt_read(m) > 1)
    return;
  st_tx_mbuf_set_idx(m, ctx->poison_idx);
  st_tx_mbuf_set_tsc(m, ctx->poison_tsc);
  st_tx_mbuf_set_ptp(m, ctx->poison_tsc);
}

/* A TSC or PTP port sends no pkt before its stamp, a BE one no packet 0, but where the
 * stamp is over a second ahead of the clock that judged it, which may have stepped back
 * by up to UT_TRS_FUZZ_BACK_NS since. */
#define UT_TRS_FUZZ_BACK_NS (100000)
static bool ut_trs_fuzz_early(const struct ut_trs_ctx* ctx, struct rte_mbuf* m) {
  enum st21_tx_pacing_way way = ctx->session.pacing_way[MTL_SESSION_PORT_P];
  uint64_t stamp =
      way == ST21_TX_PACING_WAY_PTP ? st_tx_mbuf_get_ptp(m) : st_tx_mbuf_get_tsc(m);
  uint64_t now = ctx->fuzz_clock_max;

  if (way == ST21_TX_PACING_WAY_RL || way == ST21_TX_PACING_WAY_TSN) return false;
  if (way == ST21_TX_PACING_WAY_BE && st_tx_mbuf_get_idx(m)) return false;
  /* the port judges a bulk by its first pkt, so the rest may leave up to a bulk early */
  uint64_t bulk_ns = (uint64_t)((ctx->session.bulk - 1) * ctx->session.pacing.trs) + 1;
  return stamp > now + bulk_ns && stamp - now + UT_TRS_FUZZ_BACK_NS <= NS_PER_S;
}

static uint16_t ut_trs_nic_burst(struct ut_trs_ctx* ctx, struct rte_mbuf** tx_pkts,
                                 uint16_t nb_pkts) {
  ctx->last_tsc += ctx->nic_burst_ns;
  long double now = ctx->last_tsc;
  long double trs = ctx->session.pacing.trs;
  long double pkt = ctx->nic_pkt_ns ? ctx->nic_pkt_ns : trs;
  bool pkt0 = false;
  uint16_t tx;

  while (ctx->nic_head != ctx->nic_tail &&
         ctx->nic_done[ctx->nic_head % UT_TRS_NIC_FIFO] <= now) {
    ctx->nic_used -= ctx->nic_segs[ctx->nic_head % UT_TRS_NIC_FIFO];
    ctx->nic_head++;
  }
  for (tx = 0; tx < nb_pkts; tx++) {
    struct rte_mbuf* m = tx_pkts[tx];
    /* stream pkts are single mbufs standing for chained ones */
    uint16_t segs = m->pool == ctx->stream_pool ? ctx->stream_segs : m->nb_segs;
    if (ctx->nic_used + segs > ctx->nic_desc) break;
    if (ctx->fuzz_accept >= 0 && tx >= ctx->fuzz_accept) break;
    if (m->pool == ctx->stream_pool && ctx->fuzz_accept != INT32_MIN) {
      ctx->fuzz_clock_max = RTE_MAX(ctx->fuzz_clock_max, ctx->last_tsc);
      if (st_tx_mbuf_get_idx(m) == ST_TX_DUMMY_PKT_IDX)
        ctx->fuzz_violation = "the NIC got a dummy";
      else if (m->hash.usr <= ctx->fuzz_last_seq)
        ctx->fuzz_violation = "the NIC got a pkt again or out of order";
      else if (ut_trs_fuzz_early(ctx, m))
        ctx->fuzz_violation = "the NIC got a pkt before its time";
      if (ctx->fuzz_violation && !ctx->fuzz_detail[0])
        snprintf(ctx->fuzz_detail, sizeof(ctx->fuzz_detail),
                 "idx %u stamp %" PRIu64 " clock %" PRIu64 " last %" PRIu64
                 " call %u of %u",
                 st_tx_mbuf_get_idx(m), st_tx_mbuf_get_tsc(m), ctx->fuzz_clock_max,
                 ctx->last_tsc, tx, nb_pkts);
      ctx->fuzz_last_seq = m->hash.usr;
    }
    long double done = RTE_MAX(ctx->nic_last_done, now) + pkt;
    if (ctx->nic_bucket_ns) {
      /* it starts once the bucket holds a pkt: an idle shaper sends the bucket at once */
      long double start = RTE_MAX(now, ctx->nic_full_tsc - ctx->nic_bucket_ns + pkt);
      start = RTE_MAX(start, ctx->nic_last_done - pkt);
      ctx->nic_full_tsc = RTE_MAX(ctx->nic_full_tsc, start) + pkt;
      done = start + pkt;
      if (m->pool == ctx->stream_pool) {
        ctx->stream_pkts_left++;
        if (ctx->cinst_drain_ns) ut_trs_cinst_add(ctx, start);
      }
    }
    if (m->pool == ctx->stream_pool && ctx->stream_frame_pkts) {
      long double late = done - pkt - st_tx_mbuf_get_tsc(m);
      ctx->stream_min_late_ns = RTE_MIN(ctx->stream_min_late_ns, late);
      if (!st_tx_mbuf_get_idx(m)) {
        ctx->stream_pkt0_late_ns = late;
        pkt0 = true;
      }
    }
    if (!ctx->nic_pkts) ctx->nic_first_done = done;
    /* the slot of the nic_pkts-th pkt of a stream that never pauses */
    long double late = done - (ctx->nic_first_done + ctx->nic_pkts * trs);
    ctx->nic_max_late = RTE_MAX(ctx->nic_max_late, late);
    if (ctx->stream_target_tsc)
      ctx->nic_max_late_vs_target =
          RTE_MAX(ctx->nic_max_late_vs_target, done - pkt - st_tx_mbuf_get_tsc(m));
    ctx->nic_last_done = done;
    ctx->nic_pkts++;
    ctx->nic_done[ctx->nic_tail % UT_TRS_NIC_FIFO] = done;
    ctx->nic_segs[ctx->nic_tail % UT_TRS_NIC_FIFO] = segs;
    ctx->nic_tail++;
    ctx->nic_used += segs;
    if (m->pool != ctx->stream_pool) ctx->nic_pads++;
    ut_trs_poison_freed(ctx, m);
    rte_pktmbuf_free(m);
  }
  /* the call's CPU stalls after its doorbell: only its return is late */
  if (pkt0 && ctx->stream_pkt0_stall_ns) {
    ctx->last_tsc += ctx->stream_pkt0_stall_ns;
    ctx->stream_pkt0_stall_ns = 0;
  }
  return tx;
}

static uint32_t ut_trs_pmd_done_batches(const struct ut_trs_ctx* ctx) {
  uint32_t batches = 0;
  for (int i = 0; i < ctx->pmd_groups; i++) batches += ctx->pmd_done[i].batches;
  return batches;
}

/* The descriptors in use: the done ones not freed and those of pads the shaper has yet
 * to drain; once packet 0 went, the frame's pkts keep the ring full. */
static uint64_t ut_trs_pmd_in_use(const struct ut_trs_ctx* ctx) {
  const struct ut_trs_train* train = &ctx->train[MTL_SESSION_PORT_P];
  const struct st_tx_video_rl_plan* plan = &ctx->session.rl_plan[MTL_SESSION_PORT_P];
  uint64_t rs = ctx->impl.inf[MTL_PORT_P].tx_reclaim_rs_thresh;
  uint64_t in_use = (uint64_t)ut_trs_pmd_done_batches(ctx) * rs;
  long double bucket = ctx->shaper_bucket_ns[MTL_SESSION_PORT_P]
                           ? ctx->shaper_bucket_ns[MTL_SESSION_PORT_P]
                           : plan->bucket_ns;

  if (train->closed) return UINT64_MAX;
  if (train->pads && plan->pad_ns) {
    long double ahead = train->drained_tsc - (ctx->last_tsc - bucket);
    if (ahead > 0) in_use += (uint64_t)ceill(ahead / plan->pad_ns);
  }
  return in_use;
}

/* dev_start_port()'s tx_free_thresh of a reclaiming port: nb_tx_desc - 2 rs batches */
#define UT_TRS_RECLAIM_KEPT (2)

/* The PMD frees the oldest done rs batch in a burst before its doorbell, empty bursts
 * too, while more than UT_TRS_RECLAIM_KEPT batches are in use (its tx_free_thresh). */
static bool ut_trs_pmd_free(struct ut_trs_ctx* ctx) {
  uint64_t rs = ctx->impl.inf[MTL_PORT_P].tx_reclaim_rs_thresh;
  if (!ctx->pmd_groups) return false;
  if (ut_trs_pmd_in_use(ctx) <= UT_TRS_RECLAIM_KEPT * rs) return false;
  const uint64_t from = ctx->last_tsc;
  ut_trs_advance(ctx, ctx->pmd_done[0].free_ns);
  ut_trs_cpu_stalls(ctx, from);
  ctx->pmd_frees++;
  if (!--ctx->pmd_done[0].batches) {
    memmove(&ctx->pmd_done[0], &ctx->pmd_done[1],
            sizeof(ctx->pmd_done[0]) * (size_t)--ctx->pmd_groups);
  }
  return true;
}

static int ut_trs_txq_reclaim_mock(struct mt_txq_entry* entry) {
  struct ut_trs_ctx* ctx = ut_trs_active_ctx;
  MTL_MAY_UNUSED(entry);
  if (!ctx) return 0;
  ctx->reclaim_calls++;
  ut_trs_pmd_free(ctx);
  return 0;
}

/* a burst outside a visit, as the transmitter's catch-up: of the scheduler session whose
 * queue it is, from the lcore clock on, NULL for none */
static struct ut_trs_ctx* ut_trs_sch_burst_ctx(struct mt_txq_entry* entry);
static void ut_trs_sch_burst_done(struct ut_trs_ctx* ctx);
static void ut_trs_sch_access(int idx, bool burst);

/* pads come from ut_pool(), pkts from the priv pool or the frames pool */
static bool ut_trs_is_pad(const struct ut_trs_ctx* ctx, const struct rte_mbuf* m) {
  return m->pool != ut_trs_priv_pool() && m->pool != ctx->frame_pool;
}

static uint16_t ut_trs_txq_burst(struct ut_trs_ctx* ctx, struct mt_txq_entry* entry,
                                 struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  ctx->burst_call_count++;
  ut_trs_frame_stall_call(ctx, entry, tx_pkts, nb_pkts);
  ctx->max_refcnt_before_burst =
      RTE_MAX(ctx->max_refcnt_before_burst, ctx->refcnt_since_tsc);
  bool freed = ut_trs_pmd_free(ctx);
  if (ctx->nic_desc) return ut_trs_nic_burst(ctx, tx_pkts, nb_pkts);
  if (freed && nb_pkts && ut_trs_is_pad(ctx, tx_pkts[0])) ctx->pmd_pad_burst_frees++;
  if (ctx->cost_n) ut_trs_burst_cost(ctx);
  ut_trs_burst_stall(ctx, false);
  if (ctx->burst_force_fail) return 0;
  if (ctx->burst_call_count - ctx->refuse_call < ctx->refuse_calls) return 0;
  if (ctx->last_tsc >= ctx->refuse_from && ctx->last_tsc < ctx->refuse_to) return 0;
  if (ctx->burst_fail_every && !(ctx->burst_call_count % ctx->burst_fail_every)) return 0;

  int port = (entry == (struct mt_txq_entry*)&ctx->queue_tag[MTL_SESSION_PORT_R])
                 ? MTL_SESSION_PORT_R
                 : MTL_SESSION_PORT_P;
  struct ut_trs_train* train = &ctx->train[port];
  if (ctx->burst_accept_limit && nb_pkts > ctx->burst_accept_limit)
    nb_pkts = ctx->burst_accept_limit;
  if (nb_pkts > 1 && ut_trs_is_pad(ctx, tx_pkts[0]) &&
      !ut_trs_is_pad(ctx, tx_pkts[nb_pkts - 1])) {
    ctx->mixed_calls++;
    if (ctx->mixed_accept && nb_pkts > ctx->mixed_accept) nb_pkts = ctx->mixed_accept;
    ut_trs_advance(ctx, ctx->mixed_stall_ns);
  }
  for (uint16_t i = 0; i < nb_pkts; i++) {
    struct rte_mbuf* m = tx_pkts[i];
    bool pad = ut_trs_is_pad(ctx, m);
    if (ctx->wire && ctx->wire_count[port] < UT_TRS_WIRE_MAX) {
      uint32_t pos = port * UT_TRS_WIRE_MAX + ctx->wire_count[port]++;
      ctx->wire[pos] = pad ? UT_TRS_WIRE_PAD : st_tx_mbuf_get_idx(m);
      ctx->wire_tsc[pos] = ctx->last_tsc;
    }
    if (!pad && ctx->frame_pool && ctx->sent_count < UT_TRS_SENT_MAX)
      ctx->sent[ctx->sent_count++] = m;
    if (pad) {
      ctx->pad_send_count++;
      ctx->last_pad_send_tsc = ctx->last_tsc;
      ctx->last_pad_len = m->pkt_len;
      if (!train->closed) {
        const struct st_tx_video_rl_plan* plan = &ctx->session.rl_plan[port];
        /* a pad drains by its bytes, and by a charge per frame where one is set */
        uint32_t normal = ctx->session.st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
        long double pad_ns =
            plan->pad_ns * m->pkt_len / (plan->pad_size ? plan->pad_size : normal);
        if (ctx->charge_normal_ns[port])
          pad_ns = ctx->charge_normal_ns[port] * (m->pkt_len + ctx->charge_bytes[port]) /
                   (normal + ctx->charge_bytes[port]);
        /* an idle shaper refills its bucket: at most bucket_ns ahead of arrival */
        long double bucket =
            ctx->shaper_bucket_ns[port] ? ctx->shaper_bucket_ns[port] : plan->bucket_ns;
        if (m->pkt_len <= ctx->small_pad_len[port])
          bucket += ctx->small_pad_pads[port] * pad_ns;
        long double start = ctx->last_tsc - bucket;
        if (!train->pads || train->drained_tsc < start) {
          train->drained_tsc = start;
          train->full_tsc = ctx->last_tsc;
        }
        train->drained_tsc += pad_ns;
        train->pads++;
      }
      if (rte_mbuf_refcnt_read(m) > 1) rte_pktmbuf_free(m);
    } else {
      if (ctx->send_history_count < UT_TRS_MAX_SEND_HISTORY)
        ctx->send_history[ctx->send_history_count++] = st_tx_mbuf_get_idx(m);
      ctx->real_send_count++;
      ctx->last_real_send_tsc = ctx->last_tsc;
      if (!train->closed) train->real_tsc = ctx->last_tsc;
      train->closed = true;
    }
  }
  ut_trs_burst_stall(ctx, true);
  return nb_pkts;
}

static uint16_t ut_trs_txq_burst_mock(struct mt_txq_entry* entry,
                                      struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  struct ut_trs_ctx* ctx = ut_trs_active_ctx;
  if (ctx) {
    ut_trs_sch_access(ctx->session.idx, true);
    return ut_trs_txq_burst(ctx, entry, tx_pkts, nb_pkts);
  }
  ctx = ut_trs_sch_burst_ctx(entry);
  if (!ctx) return nb_pkts;
  ut_trs_sch_access(ctx->session.idx, true);
  ut_trs_active_ctx = ctx;
  uint16_t tx = ut_trs_txq_burst(ctx, entry, tx_pkts, nb_pkts);
  ut_trs_active_ctx = NULL;
  ut_trs_sch_burst_done(ctx);
  return tx;
}

static int ut_trs_frame_tx_start_mock(struct mtl_main_impl* impl,
                                      struct st_tx_video_session_impl* s,
                                      enum mtl_session_port s_port,
                                      struct st_frame_trans* frame) {
  struct ut_trs_ctx* ctx = ut_trs_active_ctx;
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(s);
  MTL_MAY_UNUSED(s_port);
  if (!ctx) return 0;
  ctx->frame_starts++;
  ctx->frame_start_frame = frame;
  return 0;
}

static int ut_trs_rtcp_buffer_mock(struct mt_rtcp_tx* tx, struct rte_mbuf** mbufs,
                                   unsigned int bulk) {
  struct ut_trs_ctx* ctx = ut_trs_active_ctx;
  MTL_MAY_UNUSED(tx);
  if (!ctx) return 0;
  for (unsigned int i = 0; i < bulk; i++) {
    ctx->rtcp_buffered++;
    if (mbufs[i]->pool != ut_trs_priv_pool()) ctx->rtcp_buffered_pads++;
  }
  return 0;
}

static uint16_t ut_trs_refcnt_update_mock(struct rte_mbuf* m, int16_t value) {
  if (ut_trs_active_ctx) ut_trs_active_ctx->refcnt_since_tsc++;
  return rte_mbuf_refcnt_update(m, value);
}

/* st20_tx_harness.c compiles st_video_transmitter.c too, and UnitTest links both
 * objects, so the three external functions of the file would be defined twice.
 * Give this copy private names: this harness drives only the static tasklets. */
static uint32_t ut_trs_dp_gets;

static inline struct st_tx_video_session_impl* ut_trs_session_dp_get(
    struct st_tx_video_sessions_mgr* mgr, int idx) {
  ut_trs_dp_gets++;
  return tx_video_session_dp_get(mgr, idx);
}

#define tx_video_session_dp_get ut_trs_session_dp_get
static uint32_t ut_trs_trylocks;
/* not static: the transmitter takes no trylock, so a static wrapper would be unused */
int ut_trs_spinlock_trylock(rte_spinlock_t* sl) {
  ut_trs_trylocks++;
  return rte_spinlock_trylock(sl);
}
#define rte_spinlock_trylock ut_trs_spinlock_trylock
static int ut_trs_link_get_calls;
/* not static: the transmitter makes no link call, so a static mock would be unused */
int ut_trs_link_get_nowait(uint16_t port_id, struct rte_eth_link* link) {
  MTL_MAY_UNUSED(port_id);
  ut_trs_link_get_calls++;
  memset(link, 0, sizeof(*link));
  return 0;
}
#define rte_eth_link_get_nowait ut_trs_link_get_nowait
#define st_video_trs_select_pacing_burst ut_trs_select_pacing_burst
#define st_video_transmitter_init ut_trs_transmitter_init
#define st_video_transmitter_uinit ut_trs_transmitter_uinit
#define mt_get_tsc ut_trs_tsc_time_fn
#define mt_get_ptp_time ut_trs_ptp_time_fn
#define mt_txq_burst ut_trs_txq_burst_mock
#define mt_txq_reclaim ut_trs_txq_reclaim_mock
#define tv_frame_tx_start ut_trs_frame_tx_start_mock
#define mt_rtcp_tx_buffer_rtp_packets ut_trs_rtcp_buffer_mock
/* the transmitter's frees of whole bulks: they poison freed stream mbufs */
static void ut_trs_free_bulk_mock(struct rte_mbuf** mbufs, unsigned int count) {
  for (unsigned int i = 0; i < count; i++)
    ut_trs_poison_freed(ut_trs_active_ctx, mbufs[i]);
  rte_pktmbuf_free_bulk(mbufs, count);
}
#define rte_mbuf_refcnt_update ut_trs_refcnt_update_mock
#define rte_pktmbuf_free_bulk ut_trs_free_bulk_mock
#include "st2110/st_video_transmitter.c"
#undef rte_pktmbuf_free_bulk
#undef rte_mbuf_refcnt_update
#undef rte_eth_link_get_nowait
#undef mt_txq_reclaim
#undef tv_frame_tx_start
#undef mt_rtcp_tx_buffer_rtp_packets
#undef mt_get_tsc
#undef mt_get_ptp_time
#undef mt_txq_burst
#undef tx_video_session_dp_get
#undef rte_spinlock_trylock
#undef st_video_trs_select_pacing_burst
#undef st_video_transmitter_init
#undef st_video_transmitter_uinit
#include "st2110/st_tx_video_priv.h" /* behind the seams: it has inline readers of the clock */

int ut_trs_init(void) {
  return ut_eal_init();
}

static struct rte_mempool* ut_trs_priv_pool(void) {
  static struct rte_mempool* pool;
  if (!pool) {
    pool = rte_pktmbuf_pool_create("ut_trs_priv_pool", 256, 0,
                                   sizeof(struct mt_muf_priv_data),
                                   RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
  }
  return pool;
}

static struct rte_mbuf* ut_trs_pad(uint16_t len) {
  struct rte_mbuf* pad = rte_pktmbuf_alloc(ut_pool());
  if (pad && !rte_pktmbuf_append(pad, len)) {
    rte_pktmbuf_free(pad);
    return NULL;
  }
  return pad;
}

static void ut_trs_free_trim_pads(struct st_tx_video_session_impl* s) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    for (int j = 0; j < ST_TX_VIDEO_RL_TRIM_PAD_MAX; j++) {
      rte_pktmbuf_free(s->trim_pad[i][j]);
      s->trim_pad[i][j] = NULL;
    }
    rte_pktmbuf_free(s->pre_arm_pad[i]);
    s->pre_arm_pad[i] = NULL;
  }
}

ut_trs_ctx* ut_trs_create(void) {
  struct rte_mempool* priv_pool;
  /* 1.5 MB, mostly the mtl_main_impl, of which a test touches a few pages: fresh zero
   * pages from mmap() cost those pages, a calloc() from the heap clears all of it */
  ut_trs_ctx* ctx = mmap(NULL, sizeof(*ctx), PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (ctx == MAP_FAILED) return NULL;

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->fuzz_accept = INT32_MIN; /* off */
  /* the launch time goes to a dynfield of the mbuf, as the PMD registers one */
  ctx->impl.inf[MTL_PORT_P].tx_dynfield_offset = offsetof(struct rte_mbuf, dynfield1);

  struct st_tx_video_session_impl* s = &ctx->session;
  s->impl = &ctx->impl;
  s->mgr = &ctx->mgr;
  s->idx = 0;
  s->active = true;
  s->bulk = 1;
  s->tx_hang_detect_time_thresh = NS_PER_S;

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    s->queue[i] = (struct mt_txq_entry*)&ctx->queue_tag[i];

  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = UT_TRS_PAD_SIZE;
  ctx->pad_mbuf = ut_trs_pad(UT_TRS_PAD_SIZE);
  if (!ctx->pad_mbuf) goto fail;
  s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL] = ctx->pad_mbuf;
  s->pad[MTL_SESSION_PORT_R][ST20_PKT_TYPE_NORMAL] = ut_trs_pad(UT_TRS_PAD_SIZE);
  if (!s->pad[MTL_SESSION_PORT_R][ST20_PKT_TYPE_NORMAL]) goto fail;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    struct rte_mbuf** trim_pad = s->trim_pad[i];

    trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_COARSE] =
        ut_trs_pad(UT_TRS_PAD_SIZE - ST_TX_VIDEO_RL_TRIM_COARSE);
    trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_FINE] =
        ut_trs_pad(UT_TRS_PAD_SIZE - ST_TX_VIDEO_RL_TRIM_FINE);
    s->pre_arm_pad[i] = ut_trs_pad(UT_TRS_PAD_SIZE);
    if (!trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_COARSE] ||
        !trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_FINE] || !s->pre_arm_pad[i])
      goto fail;
  }

  priv_pool = ut_trs_priv_pool();
  if (!priv_pool) goto fail;
  ctx->inflight_mbuf = rte_pktmbuf_alloc(priv_pool);
  if (!ctx->inflight_mbuf) goto fail;
  st_tx_mbuf_set_idx(ctx->inflight_mbuf, 1);
  st_tx_mbuf_set_priv(ctx->inflight_mbuf, NULL); /* the pool keeps the last owner's */
  ctx->inflight2_mbuf = rte_pktmbuf_alloc(priv_pool);
  if (!ctx->inflight2_mbuf) goto fail;
  st_tx_mbuf_set_idx(ctx->inflight2_mbuf, 1);
  ctx->redundant_inflight_mbuf = rte_pktmbuf_alloc(priv_pool);
  if (!ctx->redundant_inflight_mbuf) goto fail;
  st_tx_mbuf_set_idx(ctx->redundant_inflight_mbuf, 1);

  static unsigned int ring_seq;
  char ring_name[32];
  (void)snprintf(ring_name, sizeof(ring_name), "ut_trs_ring_%u", ring_seq++);
  s->ring[MTL_SESSION_PORT_P] = ut_ring_create(ring_name, 4);
  if (!s->ring[MTL_SESSION_PORT_P]) goto fail;

  return ctx;

fail:
  if (s->ring[MTL_SESSION_PORT_P]) rte_ring_free(s->ring[MTL_SESSION_PORT_P]);
  if (ctx->redundant_inflight_mbuf) rte_pktmbuf_free(ctx->redundant_inflight_mbuf);
  if (ctx->inflight2_mbuf) rte_pktmbuf_free(ctx->inflight2_mbuf);
  if (ctx->inflight_mbuf) rte_pktmbuf_free(ctx->inflight_mbuf);
  ut_trs_free_trim_pads(s);
  if (s->pad[MTL_SESSION_PORT_R][ST20_PKT_TYPE_NORMAL])
    rte_pktmbuf_free(s->pad[MTL_SESSION_PORT_R][ST20_PKT_TYPE_NORMAL]);
  if (ctx->pad_mbuf) rte_pktmbuf_free(ctx->pad_mbuf);
  munmap(ctx, sizeof(*ctx));
  return NULL;
}

void ut_trs_destroy(ut_trs_ctx* ctx) {
  if (!ctx) return;
  if (ut_trs_active_ctx == ctx) ut_trs_active_ctx = NULL;
  /* stream, bulk and frames modes leave pkts of their own in inflight */
  bool stream = ctx->stream_pool || ctx->bulk_pkts_n || ctx->frame_pool;
  bool owns_inflight = !stream && ctx->session.trs_inflight_num[MTL_SESSION_PORT_P] > 0;
  bool owns_inflight2 = !stream && ctx->session.trs_inflight_num2[MTL_SESSION_PORT_P] > 0;
  bool owns_redundant = !stream && ctx->session.trs_inflight_num[MTL_SESSION_PORT_R] > 0;
  st_tx_video_transmitter_state_cleanup(&ctx->session);
  if (owns_inflight) ctx->inflight_mbuf = NULL;
  if (owns_inflight2) ctx->inflight2_mbuf = NULL;
  if (owns_redundant) ctx->redundant_inflight_mbuf = NULL;
  rte_pktmbuf_free(ctx->session.pad[MTL_SESSION_PORT_R][ST20_PKT_TYPE_NORMAL]);
  ut_trs_free_trim_pads(&ctx->session);
  if (ctx->pad_mbuf) rte_pktmbuf_free(ctx->pad_mbuf);
  if (ctx->inflight_mbuf) rte_pktmbuf_free(ctx->inflight_mbuf);
  if (ctx->inflight2_mbuf) rte_pktmbuf_free(ctx->inflight2_mbuf);
  if (ctx->redundant_inflight_mbuf) rte_pktmbuf_free(ctx->redundant_inflight_mbuf);
  if (ctx->session.ring[MTL_SESSION_PORT_P]) {
    /* only stream, bulk and frames modes leave pkts of their own in the ring */
    if (stream) mt_ring_dequeue_clean(ctx->session.ring[MTL_SESSION_PORT_P]);
    rte_ring_free(ctx->session.ring[MTL_SESSION_PORT_P]);
  }
  /* only frames mode gives port R a ring */
  if (ctx->session.ring[MTL_SESSION_PORT_R]) {
    mt_ring_dequeue_clean(ctx->session.ring[MTL_SESSION_PORT_R]);
    rte_ring_free(ctx->session.ring[MTL_SESSION_PORT_R]);
  }
  if (ctx->stream_pool) rte_mempool_free(ctx->stream_pool);
  ut_trs_rl_pkts_free(ctx->bulk_pkts, ctx->bulk_pkts_n);
  if (ctx->frame_pool) {
    rte_pktmbuf_free_bulk(ctx->sent, ctx->sent_count);
    rte_mempool_free(ctx->frame_pool);
  }
  free(ctx->wire);
  free(ctx->wire_tsc);
  munmap(ctx, sizeof(*ctx));
}

/* the inputs of the reclaim batch time changed: recompute it at the next due batch */
static void ut_trs_reclaim_batch_reset(struct ut_trs_ctx* ctx) {
  memset(ctx->session.trs_reclaim_batch_ns, 0, sizeof(ctx->session.trs_reclaim_batch_ns));
}

void ut_trs_set_trs(ut_trs_ctx* ctx, long double trs_ns) {
  ctx->session.pacing.trs = trs_ns;
  st_tx_video_pacing_sync(&ctx->session.pacing);
  ut_trs_reclaim_batch_reset(ctx);
}

void ut_trs_set_nb_tx_desc(ut_trs_ctx* ctx, uint16_t nb_tx_desc) {
  for (int i = 0; i < MTL_PORT_MAX; i++) ctx->impl.inf[i].nb_tx_desc = nb_tx_desc;
}

void ut_trs_set_pad_interval(ut_trs_ctx* ctx, float pad_interval) {
  ctx->session.pacing.pad_interval = pad_interval;
}

bool ut_trs_pad_due(int pkt_idx, float pad_interval, int bulk) {
  return video_trs_rl_pad_due(pkt_idx, pad_interval, bulk);
}

unsigned int ut_trs_due_slices(int pkt_idx, float pad_interval, unsigned int n) {
  return video_trs_rl_due_slices(pkt_idx, pad_interval, n);
}

void ut_trs_set_warm_pkts_cap(ut_trs_ctx* ctx, uint32_t warm_pkts_cap) {
  ctx->session.pacing.warm_pkts = warm_pkts_cap;
  st_tx_video_pacing_sync(&ctx->session.pacing);
}

void ut_trs_set_target_tsc(ut_trs_ctx* ctx, uint64_t target_tsc) {
  ctx->session.trs_target_tsc[MTL_SESSION_PORT_P] = target_tsc;
}

void ut_trs_set_target_tsc_port(ut_trs_ctx* ctx, int port, uint64_t target_tsc) {
  ctx->session.trs_target_tsc[port] = target_tsc;
}

/* as tv_rl_plan_init() sizes the anchor of a plan */
static void ut_trs_plan_anchor(struct st_tx_video_rl_plan* plan) {
  if (plan->pad_ns)
    plan->anchor_pads = RTE_MIN(
        ceill((plan->bucket_ns + ST_TX_VIDEO_RL_TICK_NS + ST_TX_VIDEO_RL_STALL_NS) /
              plan->pad_ns),
        ST_TX_VIDEO_RL_MAX_PADS_PER_BURST);
}

void ut_trs_set_drain(ut_trs_ctx* ctx, int port, long double drain_ns) {
  struct st_tx_video_rl_plan* plan = &ctx->session.rl_plan[port];

  plan->pad_ns = drain_ns;
  plan->pad_size = ctx->session.st20_pkt_info[ST20_PKT_TYPE_NORMAL].size;
  plan->trim_pads = st_tx_video_rl_trim_pads(plan->pad_size);
  plan->armed = drain_ns != 0;
  ut_trs_plan_anchor(plan);
  ut_trs_reclaim_batch_reset(ctx);
}

void ut_trs_set_credit(ut_trs_ctx* ctx, int port, long double credit_ns) {
  ctx->session.rl_plan[port].bucket_ns = credit_ns;
  ut_trs_plan_anchor(&ctx->session.rl_plan[port]);
}

void ut_trs_set_absorb(ut_trs_ctx* ctx, int port, long double absorb_ns) {
  ctx->session.rl_plan[port].absorb_ns = absorb_ns;
}

void ut_trs_set_vrx_detect(ut_trs_ctx* ctx, int port, int64_t budget_ns,
                           long double refill_ns) {
  ctx->session.rl_plan[port].vrx_budget_ns = budget_ns;
  ctx->session.rl_plan[port].refill_ns = refill_ns;
}

void ut_trs_set_vrx_room(ut_trs_ctx* ctx, int port, int32_t room_ns) {
  ctx->session.trs_vrx_room_ns[port] = room_ns;
}

void ut_trs_set_shaper_bucket(ut_trs_ctx* ctx, int port, long double bucket_ns) {
  ctx->shaper_bucket_ns[port] = bucket_ns;
}

void ut_trs_set_shaper_small_pads(ut_trs_ctx* ctx, int port, uint16_t len,
                                  long double pads) {
  ctx->small_pad_len[port] = len;
  ctx->small_pad_pads[port] = pads;
}

void ut_trs_set_shaper_charge(ut_trs_ctx* ctx, int port, long double normal_ns,
                              uint16_t charge) {
  ctx->charge_normal_ns[port] = normal_ns;
  ctx->charge_bytes[port] = charge;
}

int ut_trs_set_pad_sizes(ut_trs_ctx* ctx, uint16_t normal, uint16_t pre_arm) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct st_tx_video_rl_plan* plan = &s->rl_plan[MTL_SESSION_PORT_P];
  struct rte_mbuf** trim_pad = s->trim_pad[MTL_SESSION_PORT_P];

  rte_pktmbuf_free(ctx->pad_mbuf);
  ctx->pad_mbuf = ut_trs_pad(normal);
  s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL] = ctx->pad_mbuf;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = normal;
  rte_pktmbuf_free(trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_COARSE]);
  rte_pktmbuf_free(trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_FINE]);
  rte_pktmbuf_free(s->pre_arm_pad[MTL_SESSION_PORT_P]);
  trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_COARSE] =
      ut_trs_pad(pre_arm - ST_TX_VIDEO_RL_TRIM_COARSE);
  trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_FINE] = ut_trs_pad(pre_arm - ST_TX_VIDEO_RL_TRIM_FINE);
  s->pre_arm_pad[MTL_SESSION_PORT_P] = ut_trs_pad(pre_arm);
  if (!ctx->pad_mbuf || !trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_COARSE] ||
      !trim_pad[ST_TX_VIDEO_RL_TRIM_PAD_FINE] || !s->pre_arm_pad[MTL_SESSION_PORT_P])
    return -ENOMEM;
  plan->pad_size = pre_arm;
  plan->trim_pads = st_tx_video_rl_trim_pads(pre_arm);
  ut_trs_plan_anchor(plan);
  return 0;
}

void ut_trs_set_shaper_timeslot(ut_trs_ctx* ctx, int port, long double slot_ns,
                                long double phase_ns) {
  ctx->timeslot_ns[port] = slot_ns;
  ctx->timeslot_phase_ns[port] = phase_ns;
}

void ut_trs_set_mock_tsc_script(ut_trs_ctx* ctx, const uint64_t* values, int count) {
  if (count > UT_TRS_MAX_TSC_SCRIPT) count = UT_TRS_MAX_TSC_SCRIPT;
  memcpy(ctx->tsc_script, values, count * sizeof(*values));
  ctx->tsc_script_len = count;
  ctx->tsc_script_pos = 0;
  ctx->tsc_skew = 0;
}

void ut_trs_warm_up(ut_trs_ctx* ctx) {
  ut_trs_active_ctx = ctx;
  video_trs_rl_warm_up(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P);
  ut_trs_active_ctx = NULL;
}

bool ut_trs_pre_arm(ut_trs_ctx* ctx) {
  return ut_trs_pre_arm_port(ctx, MTL_SESSION_PORT_P);
}

bool ut_trs_pre_arm_port(ut_trs_ctx* ctx, int port) {
  ut_trs_active_ctx = ctx;
  ut_trs_visit_alone(ctx);
  bool again;
  bool armed = video_trs_rl_pre_arm(&ctx->impl, &ctx->session, port, &again);
  ut_trs_active_ctx = NULL;
  return armed;
}

long double ut_trs_modeled_launch_tsc(const ut_trs_ctx* ctx, int port) {
  const struct ut_trs_train* train = &ctx->train[port];
  /* no earlier than packet 0 is queued, at best after the last tsc read */
  uint64_t queued = train->closed ? train->real_tsc : ctx->last_tsc;
  long double launch = train->drained_tsc;
  long double slot = ctx->timeslot_ns[port];

  /* the first tick whose tokens cover the pads past the bucket, ticks a slot apart from
   * phase_ns before the full start */
  if (slot && train->pads)
    launch = train->full_tsc - ctx->timeslot_phase_ns[port] +
             ceill((train->drained_tsc - train->full_tsc) / slot) * slot;
  return RTE_MAX(launch, (long double)queued);
}

long double ut_trs_fine_trim_ns(const ut_trs_ctx* ctx, int port) {
  const struct st_tx_video_rl_plan* plan = &ctx->session.rl_plan[port];
  return plan->pad_ns * ST_TX_VIDEO_RL_TRIM_FINE /
         (plan->pad_size ? plan->pad_size : UT_TRS_PAD_SIZE);
}

uint16_t ut_trs_trim_pad_refcnt(const ut_trs_ctx* ctx, int j) {
  return rte_mbuf_refcnt_read(ctx->session.trim_pad[MTL_SESSION_PORT_P][j]);
}

uint16_t ut_trs_pre_arm_pad_refcnt(const ut_trs_ctx* ctx) {
  return rte_mbuf_refcnt_read(ctx->session.pre_arm_pad[MTL_SESSION_PORT_P]);
}

uint32_t ut_trs_train_pads(const ut_trs_ctx* ctx, int port) {
  return ctx->train[port].pads;
}

void ut_trs_clear_train(ut_trs_ctx* ctx) {
  memset(ctx->train, 0, sizeof(ctx->train));
  /* as the dequeue of the next packet 0 does */
  memset(ctx->session.trs_rl_pads_end, 0, sizeof(ctx->session.trs_rl_pads_end));
}

uint32_t ut_trs_pad_send_count(const ut_trs_ctx* ctx) {
  return ctx->pad_send_count;
}

uint64_t ut_trs_last_tsc(const ut_trs_ctx* ctx) {
  return ctx->last_tsc;
}

uint64_t ut_trs_get_mock_tsc(ut_trs_ctx* ctx) {
  return ut_trs_tsc_time_fn(&ctx->impl);
}

uint64_t ut_trs_stat_troffset_mismatch(const ut_trs_ctx* ctx) {
  return ctx->session.port_user_stats.stat_trans_troffset_mismatch;
}

uint64_t ut_trs_stat_recalculate_warmup(const ut_trs_ctx* ctx) {
  return ctx->session.port_user_stats.stat_trans_recalculate_warmup;
}

void ut_trs_set_burst_force_fail(ut_trs_ctx* ctx, bool fail) {
  ctx->burst_force_fail = fail;
}

struct ut_trs_rl_stat ut_trs_get_rl_stat(const ut_trs_ctx* ctx) {
  const struct st_tx_video_rl_stat* rl = &ctx->session.stat_rl;
  struct ut_trs_rl_stat st = {
      .vrx_frames = rl->vrx_frames,
      .vrx_pkt0 = rl->vrx_pkt0,
      .vrx_late_max_ns = rl->vrx_late_max_ns,
      .pre_arm_behind = rl->pre_arm_behind,
      .pads_left_out = rl->pads_left_out,
  };
  return st;
}

void ut_trs_set_burst_refuse_window(ut_trs_ctx* ctx, uint64_t from, uint64_t to) {
  ctx->refuse_from = from;
  ctx->refuse_to = to;
}

void ut_trs_set_burst_refuse(ut_trs_ctx* ctx, uint32_t call, uint32_t calls) {
  ctx->refuse_call = call;
  ctx->refuse_calls = calls;
}

void ut_trs_set_burst_accept_limit(ut_trs_ctx* ctx, uint16_t limit) {
  ctx->burst_accept_limit = limit;
}

void ut_trs_set_burst_stall(ut_trs_ctx* ctx, uint32_t call, uint64_t stall_ns,
                            bool after_doorbell) {
  ctx->stall_call = call;
  ctx->stall_ns = stall_ns;
  ctx->stall_after_doorbell = after_doorbell;
}

void ut_trs_set_frame_burst_stall(ut_trs_ctx* ctx, uint32_t nth, uint64_t stall_ns,
                                  bool after_doorbell) {
  ut_trs_set_burst_stall(ctx, 0, stall_ns, after_doorbell);
  ctx->stall_by_frame = true;
  ctx->stall_nth = nth;
  ctx->pad_calls = 0;
}

uint64_t ut_trs_burst_stall_end_tsc(const ut_trs_ctx* ctx) {
  return ctx->stall_end_tsc;
}

uint32_t ut_trs_burst_call_count(const ut_trs_ctx* ctx) {
  return ctx->burst_call_count;
}

void ut_trs_set_pmd_done_batches(ut_trs_ctx* ctx, uint16_t rs_thresh, uint32_t batches,
                                 uint64_t free_ns) {
  ctx->impl.inf[MTL_PORT_P].tx_reclaim_rs_thresh = rs_thresh;
  if (rs_thresh) ctx->impl.inf[MTL_PORT_P].nb_tx_desc = MT_DEV_TX_DESC_DEEP;
  ut_trs_reclaim_batch_reset(ctx);
  ctx->pmd_groups = 0;
  ut_trs_add_pmd_done_batches(ctx, batches, free_ns);
}

void ut_trs_add_pmd_done_batches(ut_trs_ctx* ctx, uint32_t batches, uint64_t free_ns) {
  if (!batches) return;
  if (ctx->pmd_groups && ctx->pmd_done[ctx->pmd_groups - 1].free_ns == free_ns) {
    ctx->pmd_done[ctx->pmd_groups - 1].batches += batches;
    return;
  }
  if (ctx->pmd_groups == (int)RTE_DIM(ctx->pmd_done)) {
    fprintf(stderr, "%s: more than %d groups of done batches\n", __func__,
            (int)RTE_DIM(ctx->pmd_done));
    abort();
  }
  ctx->pmd_done[ctx->pmd_groups].batches = batches;
  ctx->pmd_done[ctx->pmd_groups].free_ns = free_ns;
  ctx->pmd_groups++;
}

uint64_t ut_trs_reclaim_tsc(const ut_trs_ctx* ctx) {
  return ctx->session.trs_reclaim_tsc[MTL_SESSION_PORT_P];
}

long double ut_trs_rl_pads_end(const ut_trs_ctx* ctx) {
  return ctx->session.trs_rl_pads_end[MTL_SESSION_PORT_P];
}

uint32_t ut_trs_pmd_frees(const ut_trs_ctx* ctx) {
  return ctx->pmd_frees;
}

uint32_t ut_trs_rl_kept_batches(void) {
  return UT_TRS_RECLAIM_KEPT;
}

uint32_t ut_trs_pmd_pad_burst_frees(const ut_trs_ctx* ctx) {
  return ctx->pmd_pad_burst_frees;
}

uint32_t ut_trs_reclaim_calls(const ut_trs_ctx* ctx) {
  return ctx->reclaim_calls;
}

uint64_t ut_trs_rl_stall_ns(void) {
  return (uint64_t)ST_TX_VIDEO_RL_STALL_NS;
}

uint32_t ut_trs_max_refcnt_updates_before_burst(const ut_trs_ctx* ctx) {
  return ctx->max_refcnt_before_burst;
}

uint32_t ut_trs_real_send_count(const ut_trs_ctx* ctx) {
  return ctx->real_send_count;
}

uint32_t ut_trs_sent_pkt_idx(const ut_trs_ctx* ctx, uint32_t pos) {
  if (pos >= ctx->send_history_count) return UINT32_MAX;
  return ctx->send_history[pos];
}

uint64_t ut_trs_last_pad_send_tsc(const ut_trs_ctx* ctx) {
  return ctx->last_pad_send_tsc;
}

uint32_t ut_trs_last_pad_len(const ut_trs_ctx* ctx) {
  return ctx->last_pad_len;
}

uint32_t ut_trs_pad_inflight_len(const ut_trs_ctx* ctx) {
  const struct rte_mbuf* pad = ctx->session.trs_pad_inflight[MTL_SESSION_PORT_P];
  return pad ? pad->pkt_len : 0;
}

uint64_t ut_trs_last_real_send_tsc(const ut_trs_ctx* ctx) {
  return ctx->last_real_send_tsc;
}

uint16_t ut_trs_pad_refcnt(const ut_trs_ctx* ctx) {
  return rte_mbuf_refcnt_read(ctx->pad_mbuf);
}

unsigned int ut_trs_pad_inflight_num(const ut_trs_ctx* ctx) {
  return ctx->session.trs_pad_inflight_num[MTL_SESSION_PORT_P];
}

unsigned int ut_trs_inflight_num(const ut_trs_ctx* ctx) {
  return ctx->session.trs_inflight_num[MTL_SESSION_PORT_P];
}

uint64_t ut_trs_target_tsc(const ut_trs_ctx* ctx) {
  return ctx->session.trs_target_tsc[MTL_SESSION_PORT_P];
}

int ut_trs_rl_state(const ut_trs_ctx* ctx) {
  return ctx->session.rl_state[MTL_SESSION_PORT_P];
}

bool ut_trs_rl_tail(const ut_trs_ctx* ctx) {
  return ctx->session.trs_rl_tail[MTL_SESSION_PORT_P];
}

void ut_trs_set_rl_tail(ut_trs_ctx* ctx, long double drained_tsc) {
  ctx->session.trs_rl_tail[MTL_SESSION_PORT_P] = true;
  ctx->session.trs_rl_drained[MTL_SESSION_PORT_P] = drained_tsc;
}

bool ut_trs_recovery_pending(const ut_trs_ctx* ctx) {
  return ctx->session.tx_queue_recovery_pending[MTL_SESSION_PORT_P];
}

int ut_trs_rl_state_port(const ut_trs_ctx* ctx, int port) {
  return ctx->session.rl_state[port];
}

void ut_trs_set_rl_state_port(ut_trs_ctx* ctx, int port, int state) {
  ctx->session.rl_state[port] = state;
}

bool ut_trs_recovery_pending_port(const ut_trs_ctx* ctx, int port) {
  return ctx->session.tx_queue_recovery_pending[port];
}

void ut_trs_set_recovery_pending_port(ut_trs_ctx* ctx, int port, bool pending) {
  ctx->session.tx_queue_recovery_pending[port] = pending;
}

bool ut_trs_process_recovery_cleanup(ut_trs_ctx* ctx, int port) {
  if (!ctx->session.tx_queue_recovery_pending[port]) return false;

  ctx->session.tx_queue_recovery_pending[port] = false;
  ut_trs_call_recovery_cleanup(ctx);
  return true;
}

void ut_trs_call_recovery_cleanup(ut_trs_ctx* ctx) {
  bool owns_inflight = ctx->session.trs_inflight_num[MTL_SESSION_PORT_P] > 0;
  bool owns_inflight2 = ctx->session.trs_inflight_num2[MTL_SESSION_PORT_P] > 0;
  bool owns_redundant = ctx->session.trs_inflight_num[MTL_SESSION_PORT_R] > 0;

  st_tx_video_transmitter_state_cleanup(&ctx->session);
  if (owns_inflight) ctx->inflight_mbuf = NULL;
  if (owns_inflight2) ctx->inflight2_mbuf = NULL;
  if (owns_redundant) ctx->redundant_inflight_mbuf = NULL;
}

void ut_trs_set_pad_inflight_num(ut_trs_ctx* ctx, unsigned int n) {
  for (unsigned int i = 0; i < n; i++) rte_mbuf_refcnt_update(ctx->pad_mbuf, 1);
  ctx->session.trs_pad_inflight_num[MTL_SESSION_PORT_P] = n;
  ctx->session.trs_pad_inflight[MTL_SESSION_PORT_P] = ctx->pad_mbuf;
}

void ut_trs_set_inflight_num(ut_trs_ctx* ctx, unsigned int n) {
  struct st_tx_video_session_impl* s = &ctx->session;
  s->trs_inflight_num[MTL_SESSION_PORT_P] = n;
  s->trs_inflight_idx[MTL_SESSION_PORT_P] = 0;
  for (unsigned int i = 0; i < n; i++)
    s->trs_inflight[MTL_SESSION_PORT_P][i] = ctx->inflight_mbuf;
}

void ut_trs_set_inflight_num2(ut_trs_ctx* ctx, unsigned int n) {
  struct st_tx_video_session_impl* s = &ctx->session;
  s->trs_inflight_num2[MTL_SESSION_PORT_P] = n;
  s->trs_inflight_idx2[MTL_SESSION_PORT_P] = 0;
  for (unsigned int i = 0; i < n; i++)
    s->trs_inflight2[MTL_SESSION_PORT_P][i] = ctx->inflight_mbuf;
}

static bool ut_trs_alloc_cleanup_mbufs(ut_trs_ctx* ctx) {
  struct rte_mempool* pool = ut_trs_priv_pool();

  if (!ctx->inflight_mbuf) {
    ctx->inflight_mbuf = rte_pktmbuf_alloc(pool);
    if (!ctx->inflight_mbuf) return false;
    st_tx_mbuf_set_idx(ctx->inflight_mbuf, 1);
  }
  if (!ctx->inflight2_mbuf) {
    ctx->inflight2_mbuf = rte_pktmbuf_alloc(pool);
    if (!ctx->inflight2_mbuf) return false;
    st_tx_mbuf_set_idx(ctx->inflight2_mbuf, 1);
  }
  if (!ctx->redundant_inflight_mbuf) {
    ctx->redundant_inflight_mbuf = rte_pktmbuf_alloc(pool);
    if (!ctx->redundant_inflight_mbuf) return false;
    st_tx_mbuf_set_idx(ctx->redundant_inflight_mbuf, 1);
  }
  return true;
}

bool ut_trs_prepare_cleanup_state(ut_trs_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;

  if (!ut_trs_alloc_cleanup_mbufs(ctx)) return false;

  s->trs_inflight[MTL_SESSION_PORT_P][0] = ctx->inflight_mbuf;
  s->trs_inflight_num[MTL_SESSION_PORT_P] = 1;
  s->trs_inflight_idx[MTL_SESSION_PORT_P] = 0;
  s->trs_inflight2[MTL_SESSION_PORT_P][0] = ctx->inflight2_mbuf;
  s->trs_inflight_num2[MTL_SESSION_PORT_P] = 1;
  s->trs_inflight_idx2[MTL_SESSION_PORT_P] = 0;
  rte_mbuf_refcnt_update(ctx->pad_mbuf, 2);
  s->trs_pad_inflight_num[MTL_SESSION_PORT_P] = 2;
  s->trs_pad_inflight[MTL_SESSION_PORT_P] = ctx->pad_mbuf;
  s->trs_target_tsc[MTL_SESSION_PORT_P] = 10000;
  s->rl_state[MTL_SESSION_PORT_P] = ST_TX_VIDEO_RL_STATE_WAIT_TARGET;
  return true;
}

bool ut_trs_prepare_redundant_cleanup_state(ut_trs_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;

  if (!ut_trs_prepare_cleanup_state(ctx)) return false;
  s->trs_inflight[MTL_SESSION_PORT_R][0] = ctx->redundant_inflight_mbuf;
  s->trs_inflight_num[MTL_SESSION_PORT_R] = 1;
  s->trs_inflight_idx[MTL_SESSION_PORT_R] = 0;
  s->rl_state[MTL_SESSION_PORT_R] = ST_TX_VIDEO_RL_STATE_WAIT_TARGET;
  s->tx_queue_recovery_pending[MTL_SESSION_PORT_R] = true;
  return true;
}

void ut_trs_cleanup_state(ut_trs_ctx* ctx) {
  bool owns_inflight = ctx->session.trs_inflight_num[MTL_SESSION_PORT_P] > 0;
  bool owns_inflight2 = ctx->session.trs_inflight_num2[MTL_SESSION_PORT_P] > 0;

  st_tx_video_transmitter_state_cleanup(&ctx->session);
  if (owns_inflight) ctx->inflight_mbuf = NULL;
  if (owns_inflight2) ctx->inflight2_mbuf = NULL;
}

unsigned int ut_trs_inflight_num2(const ut_trs_ctx* ctx) {
  return ctx->session.trs_inflight_num2[MTL_SESSION_PORT_P];
}

unsigned int ut_trs_inflight_idx(const ut_trs_ctx* ctx) {
  return ctx->session.trs_inflight_idx[MTL_SESSION_PORT_P];
}

unsigned int ut_trs_inflight_idx2(const ut_trs_ctx* ctx) {
  return ctx->session.trs_inflight_idx2[MTL_SESSION_PORT_P];
}

unsigned int ut_trs_priv_pool_avail(void) {
  return rte_mempool_avail_count(ut_trs_priv_pool());
}

void ut_trs_set_last_burst_succ_tsc(ut_trs_ctx* ctx, uint64_t tsc) {
  ctx->session.last_burst_succ_time_tsc[MTL_SESSION_PORT_P] = tsc;
}

uint64_t ut_trs_get_last_burst_succ_tsc(const ut_trs_ctx* ctx) {
  return ctx->session.last_burst_succ_time_tsc[MTL_SESSION_PORT_P];
}

void ut_trs_set_hang_detect_thresh_ns(ut_trs_ctx* ctx, uint64_t thresh_ns) {
  ctx->session.tx_hang_detect_time_thresh = thresh_ns;
}

void ut_trs_set_stat_trs_ret_code(ut_trs_ctx* ctx, int ret) {
  ctx->session.stat_trs_ret_code[MTL_SESSION_PORT_P] = ret;
}

void ut_trs_set_queue_port(ut_trs_ctx* ctx, int port, bool present) {
  ctx->session.queue[port] = present ? (struct mt_txq_entry*)&ctx->queue_tag[port] : NULL;
}

int ut_trs_get_stat_trs_ret_code(const ut_trs_ctx* ctx) {
  return ctx->session.stat_trs_ret_code[MTL_SESSION_PORT_P];
}

int ut_trs_get_stat_pkts_burst(const ut_trs_ctx* ctx) {
  return ctx->session.stat_pkts_burst;
}

uint16_t ut_trs_call_xmit_pads(ut_trs_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;

  ut_trs_active_ctx = ctx;
  rte_mbuf_refcnt_update(s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL], 1);
  uint16_t tx = video_trs_xmit_pads(&ctx->impl, s, MTL_SESSION_PORT_P,
                                    &s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL], 1);
  if (tx < 1) {
    s->trs_pad_inflight_num[MTL_SESSION_PORT_P]++;
    s->trs_pad_inflight[MTL_SESSION_PORT_P] = ctx->pad_mbuf;
  }
  ut_trs_active_ctx = NULL;
  return tx;
}

uint16_t ut_trs_call_xmit(ut_trs_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mbuf** pad = &s->pad[MTL_SESSION_PORT_P][ST20_PKT_TYPE_NORMAL];

  ut_trs_active_ctx = ctx;
  rte_mbuf_refcnt_update(*pad, 1);
  uint16_t tx = video_trs_xmit(&ctx->impl, s, MTL_SESSION_PORT_P, pad, 1);
  if (!tx) rte_mbuf_refcnt_update(*pad, -1);
  ut_trs_active_ctx = NULL;
  return tx;
}

uint16_t ut_trs_call_xmit_pkt0(ut_trs_ctx* ctx, uint64_t tsc) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mbuf* m = rte_pktmbuf_alloc(ut_trs_priv_pool());
  if (!m) return 0;
  st_tx_mbuf_set_idx(m, 0);
  st_tx_mbuf_set_tsc(m, tsc);
  st_tx_mbuf_set_priv(m, NULL);
  rte_mbuf_refcnt_update(m, 1); /* the transmitter may free it, the mock NIC keeps none */

  ut_trs_active_ctx = ctx;
  uint16_t tx = video_trs_xmit(&ctx->impl, s, MTL_SESSION_PORT_P, &m, 1);
  ut_trs_active_ctx = NULL;
  if (rte_mbuf_refcnt_read(m) > 1) rte_pktmbuf_free(m);
  rte_pktmbuf_free(m);
  return tx;
}

/* the xmit helpers' pkts: the mock NIC keeps none, and a link-down drop frees them */
static int ut_trs_rl_pkts_alloc(struct rte_mbuf** pkts, uint32_t pkt_idx, uint16_t n,
                                uint16_t len, uint64_t pkt0_tsc) {
  if (!n || n > UT_TRS_RL_MAX_PKTS ||
      rte_pktmbuf_alloc_bulk(ut_trs_priv_pool(), pkts, n) < 0)
    return -ENOMEM;
  for (uint16_t i = 0; i < n; i++) {
    st_tx_mbuf_set_idx(pkts[i], pkt_idx + i);
    st_tx_mbuf_set_priv(pkts[i], NULL);
    st_tx_mbuf_set_tsc(pkts[i], pkt_idx + i ? 0 : pkt0_tsc);
    /* the mock NIC reads no payload */
    pkts[i]->data_len = len;
    pkts[i]->pkt_len = len;
    rte_mbuf_refcnt_update(pkts[i], 1);
  }
  return 0;
}

/* a transmitter call of its own, which reads its visit time first */
static void ut_trs_rl_call_start(struct ut_trs_ctx* ctx) {
  ut_trs_visit_alone(ctx);
  (void)ut_trs_tsc_time_fn(&ctx->impl);
}

static void ut_trs_rl_pkts_free(struct rte_mbuf** pkts, uint16_t n) {
  for (uint16_t i = 0; i < n; i++) {
    if (rte_mbuf_refcnt_read(pkts[i]) > 1) rte_pktmbuf_free(pkts[i]);
    rte_pktmbuf_free(pkts[i]);
  }
}

void ut_trs_start_call(ut_trs_ctx* ctx) {
  ut_trs_rl_call_start(ctx);
}

uint16_t ut_trs_rl_xmit(ut_trs_ctx* ctx, int port, uint32_t pkt_idx, uint16_t n,
                        uint16_t len, uint64_t pkt0_tsc) {
  ut_trs_rl_call_start(ctx);
  return ut_trs_rl_xmit_in_call(ctx, port, pkt_idx, n, len, pkt0_tsc);
}

uint16_t ut_trs_rl_xmit_in_call(ut_trs_ctx* ctx, int port, uint32_t pkt_idx, uint16_t n,
                                uint16_t len, uint64_t pkt0_tsc) {
  struct rte_mbuf* pkts[UT_TRS_RL_MAX_PKTS];

  if (ut_trs_rl_pkts_alloc(pkts, pkt_idx, n, len, pkt0_tsc) < 0) return 0;
  ut_trs_active_ctx = ctx;
  uint16_t tx = video_trs_rl_xmit(&ctx->impl, &ctx->session, port, pkts, n);
  ut_trs_active_ctx = NULL;
  ut_trs_rl_pkts_free(pkts, n);
  return tx;
}

uint32_t ut_trs_rl_bulk(ut_trs_ctx* ctx, uint32_t pkt_idx, uint16_t n) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mbuf* pkts[UT_TRS_RL_MAX_PKTS];
  uint32_t pads = ctx->pad_send_count;

  if (ut_trs_rl_pkts_alloc(pkts, pkt_idx, n, UT_TRS_PAD_SIZE, 0) < 0) return UINT32_MAX;
  ut_trs_rl_call_start(ctx);
  ut_trs_active_ctx = ctx;
  video_trs_rl_send_bulk(&ctx->impl, s, MTL_SESSION_PORT_P, pkts, n, false);
  ut_trs_active_ctx = NULL;
  bool refused = s->trs_inflight_num[MTL_SESSION_PORT_P] > 0;
  s->trs_inflight_num[MTL_SESSION_PORT_P] = 0;
  ut_trs_rl_pkts_free(pkts, n);
  return refused ? UINT32_MAX : ctx->pad_send_count - pads;
}

void ut_trs_set_line_tails(ut_trs_ctx* ctx, uint32_t normal, uint32_t tails,
                           uint16_t tail_size) {
  struct st20_packet_group_info* info = ctx->session.st20_pkt_info;

  info[ST20_PKT_TYPE_NORMAL].number = normal;
  info[ST20_PKT_TYPE_LINE_TAIL].number = tails;
  info[ST20_PKT_TYPE_LINE_TAIL].size = tail_size;
}

uint16_t ut_trs_pad_size(void) {
  return UT_TRS_PAD_SIZE;
}

int ut_trs_call_rl_burst(ut_trs_ctx* ctx) {
  ut_trs_active_ctx = ctx;
  ut_trs_visit_alone(ctx);
  int ret = video_trs_rl_burst(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P);
  ut_trs_active_ctx = NULL;
  /* the return to the scheduler takes the g of the last burst */
  const uint64_t from = ctx->last_tsc;
  ut_trs_advance(ctx, ctx->cost_g_pending);
  ut_trs_cpu_stalls(ctx, from);
  ctx->cost_g_pending = 0;
  ctx->cost_stamp_pending = false;
  return ret;
}

void ut_trs_set_visit_lag_ns(ut_trs_ctx* ctx, uint64_t lag_ns) {
  ctx->visit_lag_ns = lag_ns;
}

void ut_trs_set_burst_cost(ut_trs_ctx* ctx, const uint64_t* d_ns, const uint64_t* g_ns,
                           int n) {
  if (n > UT_TRS_MAX_BURST_COST) n = UT_TRS_MAX_BURST_COST;
  for (int i = 0; i < n; i++) {
    ctx->cost_d_ns[i] = d_ns[i];
    ctx->cost_g_ns[i] = g_ns[i];
  }
  ctx->cost_n = n;
  ctx->cost_i = 0;
}

void ut_trs_advance_mock_tsc(ut_trs_ctx* ctx, uint64_t ns) {
  ut_trs_advance(ctx, ns);
  /* the thread was elsewhere: its stalls in that time are not this tasklet's */
  while (ctx->cpu_stall_next < ctx->cpu_stalls &&
         ctx->cpu_stall_at[ctx->cpu_stall_next] <= ctx->last_tsc)
    ctx->cpu_stall_next++;
}

void ut_trs_set_cpu_stalls(ut_trs_ctx* ctx, const uint64_t* at_tsc, const uint64_t* ns,
                           int n) {
  if (n > UT_TRS_MAX_CPU_STALLS) n = UT_TRS_MAX_CPU_STALLS;
  for (int i = 0; i < n; i++) {
    ctx->cpu_stall_at[i] = at_tsc[i];
    ctx->cpu_stall_ns[i] = ns[i];
  }
  ctx->cpu_stalls = n;
  ctx->cpu_stall_next = 0;
}

void ut_trs_enqueue_ring_pkt(ut_trs_ctx* ctx) {
  void* obj = ctx->inflight_mbuf;
  rte_ring_sp_enqueue_bulk(ctx->session.ring[MTL_SESSION_PORT_P], &obj, 1, NULL);
}

void ut_trs_enqueue_mid_pkt(ut_trs_ctx* ctx) {
  st_tx_mbuf_set_idx(ctx->inflight_mbuf, 1);
  ut_trs_enqueue_ring_pkt(ctx);
}

void ut_trs_set_pkt0_tsc(ut_trs_ctx* ctx, uint64_t tsc) {
  ctx->session.trs_pkt0_tsc[MTL_SESSION_PORT_P] = tsc;
}

void ut_trs_set_rl_port(ut_trs_ctx* ctx, int port) {
  ctx->session.pacing_way[port] = ST21_TX_PACING_WAY_RL;
}

void ut_trs_set_num_port(ut_trs_ctx* ctx, int num_port) {
  ctx->session.ops.num_port = num_port;
}

void ut_trs_set_rtp_level(ut_trs_ctx* ctx) {
  ctx->session.ops.type = ST20_TYPE_RTP_LEVEL;
}

void ut_trs_set_st22(ut_trs_ctx* ctx) {
  ctx->session.s_type = MT_ST22_HANDLE_TX_VIDEO;
}

void ut_trs_enqueue_first_pkt(ut_trs_ctx* ctx, uint64_t target_tsc) {
  st_tx_mbuf_set_idx(ctx->inflight_mbuf, 0);
  st_tx_mbuf_set_tsc(ctx->inflight_mbuf, target_tsc);
  ut_trs_enqueue_ring_pkt(ctx);
}

int ut_trs_enqueue_first_bulk(ut_trs_ctx* ctx, uint16_t bulk, uint64_t target_tsc) {
  struct st_tx_video_session_impl* s = &ctx->session;
  static unsigned int ring_seq;
  char name[32];

  if (bulk > RTE_DIM(ctx->bulk_pkts) || ctx->bulk_pkts_n) return -EINVAL;
  (void)snprintf(name, sizeof(name), "ut_trs_bulk_ring_%u", ring_seq++);
  struct rte_ring* ring = ut_ring_create(name, 2 * ST_TX_VIDEO_MAX_BULK);
  if (!ring) return -ENOMEM;
  if (ut_trs_rl_pkts_alloc(ctx->bulk_pkts, 0, bulk, 0, target_tsc) < 0) {
    rte_ring_free(ring);
    return -ENOMEM;
  }
  ctx->bulk_pkts_n = bulk;
  rte_ring_free(s->ring[MTL_SESSION_PORT_P]);
  s->ring[MTL_SESSION_PORT_P] = ring;
  s->bulk = bulk;
  rte_ring_sp_enqueue_bulk(ring, (void**)ctx->bulk_pkts, bulk, NULL);
  return 0;
}

uint64_t ut_trs_pkt0_queued_tsc(const ut_trs_ctx* ctx) {
  return ctx->train[MTL_SESSION_PORT_P].real_tsc;
}

void ut_trs_enqueue_frame_boundary(ut_trs_ctx* ctx, uint64_t target_tsc) {
  struct st_tx_video_session_impl* s = &ctx->session;
  void* pkts[2] = {ctx->inflight_mbuf, ctx->inflight2_mbuf};

  s->bulk = 2;
  st_tx_mbuf_set_idx(ctx->inflight_mbuf, 1);
  st_tx_mbuf_set_idx(ctx->inflight2_mbuf, 0);
  st_tx_mbuf_set_tsc(ctx->inflight2_mbuf, target_tsc);
  rte_ring_sp_enqueue_bulk(s->ring[MTL_SESSION_PORT_P], pkts, 2, NULL);
}

uint16_t ut_trs_deep_nb_tx_desc(void) {
  return MT_DEV_TX_DESC_DEEP;
}

int ut_trs_setup_stream(ut_trs_ctx* ctx, long double trs_ns, uint16_t nic_desc,
                        uint16_t segs_per_pkt) {
  static unsigned int pool_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  char name[RTE_MEMPOOL_NAMESIZE];

  (void)snprintf(name, sizeof(name), "ut_trs_stream_%u", pool_idx);
  ctx->stream_pool =
      /* no payload: a stream pkt stands for one the NIC model never reads */
      rte_pktmbuf_pool_create(name, 2048, 0, sizeof(struct mt_muf_priv_data),
                              RTE_PKTMBUF_HEADROOM, (int)rte_socket_id());
  (void)snprintf(name, sizeof(name), "ut_trs_stream_ring_%u", pool_idx++);
  struct rte_ring* ring = ut_ring_create(name, 1024);
  if (!ctx->stream_pool || !ring) return -ENOMEM;
  rte_ring_free(s->ring[MTL_SESSION_PORT_P]);
  s->ring[MTL_SESSION_PORT_P] = ring;

  s->bulk = ST_SESSION_MAX_BULK;
  s->pacing.trs = trs_ns;
  st_tx_video_pacing_sync(&s->pacing);
  ut_trs_reclaim_batch_reset(ctx);
  /* no in-frame pads, < 1 % of the wire */
  s->pacing.pad_interval = 1e9f;
  ctx->nic_desc = nic_desc;
  ctx->stream_segs = segs_per_pkt;
  ctx->stream_idx = 1;
  ctx->stream_min_late_ns = LDBL_MAX;
  ctx->tsc_script_len = 0;
  return 0;
}

void ut_trs_stream(ut_trs_ctx* ctx, uint64_t duration_ns, uint64_t call_ns) {
  struct rte_ring* ring = ctx->session.ring[MTL_SESSION_PORT_P];
  uint64_t end = ctx->last_tsc + duration_ns;

  ut_trs_active_ctx = ctx;
  while (ctx->last_tsc < end) {
    /* the builder keeps the ring full of mid-frame pkts, or adds stream_build a call */
    for (uint32_t built = 0;
         rte_ring_free_count(ring) && (!ctx->stream_build || built < ctx->stream_build);
         built++) {
      struct rte_mbuf* m = rte_pktmbuf_alloc(ctx->stream_pool);
      if (!m) break;
      st_tx_mbuf_set_idx(m, ctx->stream_idx);
      st_tx_mbuf_set_tsc(m,
                         ctx->stream_target_tsc
                             ? ctx->stream_target_tsc +
                                   (uint64_t)(ctx->stream_idx * ctx->session.pacing.trs)
                             : 0);
      ctx->stream_idx++;
      rte_ring_sp_enqueue(ring, m);
    }
    ctx->last_tsc += call_ns;
    ut_trs_visit_alone(ctx);
    video_trs_rl_burst(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P);
  }
  ut_trs_active_ctx = NULL;
}

void ut_trs_set_stream_shaper(ut_trs_ctx* ctx, long double bucket_ns) {
  ctx->nic_bucket_ns = bucket_ns;
}

void ut_trs_set_stream_cinst(ut_trs_ctx* ctx, long double drain_ns) {
  ctx->cinst_drain_ns = drain_ns;
  ctx->cinst = 0;
  ctx->cinst_max = 0;
  ctx->cinst_drains = 0;
  ctx->stream_pkts_left = 0;
}

uint32_t ut_trs_stream_cinst_max(const ut_trs_ctx* ctx) {
  return ctx->cinst_max;
}

uint64_t ut_trs_stream_pkts_left(const ut_trs_ctx* ctx) {
  return ctx->stream_pkts_left;
}

long double ut_trs_stream_pkt0_late_ns(const ut_trs_ctx* ctx) {
  return ctx->stream_pkt0_late_ns;
}

long double ut_trs_stream_min_late_ns(const ut_trs_ctx* ctx) {
  return ctx->stream_min_late_ns;
}

void ut_trs_set_stream_nic_pkt_ns(ut_trs_ctx* ctx, long double ns) {
  ctx->nic_pkt_ns = ns;
}

void ut_trs_set_stream_pkt0_stall(ut_trs_ctx* ctx, uint64_t ns) {
  ctx->stream_pkt0_stall_ns = ns;
}

void ut_trs_stream_link(ut_trs_ctx* ctx, bool up) {
  ut_trs_set_link_down(ctx, !up);
  if (up) return;
  /* the wire stops: what the queue holds never leaves */
  ctx->nic_head = ctx->nic_tail;
  ctx->nic_used = 0;
  ctx->nic_last_done = ctx->last_tsc;
  ctx->nic_full_tsc = ctx->last_tsc;
}

void ut_trs_stream_frames(ut_trs_ctx* ctx, uint64_t duration_ns, uint64_t call_ns,
                          uint32_t frame_pkts, uint64_t frame_ns, uint64_t first_tsc) {
  struct rte_ring* ring = ctx->session.ring[MTL_SESSION_PORT_P];
  uint64_t end = ctx->last_tsc + duration_ns;

  if (ctx->stream_frame_pkts != frame_pkts) {
    ctx->stream_frame_pkts = frame_pkts;
    ctx->stream_frame_ns = frame_ns;
    ctx->stream_first_tsc = first_tsc;
    ctx->stream_frame = 0;
    ctx->stream_idx = 0;
  }
  ut_trs_active_ctx = ctx;
  while (ctx->last_tsc < end) {
    for (uint32_t built = 0;
         rte_ring_free_count(ring) && (!ctx->stream_build || built < ctx->stream_build);
         built++) {
      struct rte_mbuf* m = rte_pktmbuf_alloc(ctx->stream_pool);
      if (!m) break;
      uint64_t pkt0 = ctx->stream_first_tsc + ctx->stream_frame * ctx->stream_frame_ns;
      st_tx_mbuf_set_idx(m, ctx->stream_idx);
      st_tx_mbuf_set_tsc(m, pkt0 + (uint64_t)(ctx->stream_idx * ctx->session.pacing.trs));
      if (++ctx->stream_idx == frame_pkts) {
        ctx->stream_idx = 0;
        ctx->stream_frame++;
      }
      rte_ring_sp_enqueue(ring, m);
    }
    ctx->last_tsc += call_ns;
    ut_trs_visit_alone(ctx);
    video_trs_rl_burst(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P);
  }
  ut_trs_active_ctx = NULL;
}

int ut_trs_call_tsn_burst(ut_trs_ctx* ctx) {
  ut_trs_active_ctx = ctx;
  int ret = video_trs_tsn_burst(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P);
  ut_trs_active_ctx = NULL;
  return ret;
}

int ut_trs_call_ptp_burst(ut_trs_ctx* ctx) {
  ut_trs_active_ctx = ctx;
  int ret = video_trs_ptp_burst(&ctx->impl, &ctx->session, MTL_SESSION_PORT_P);
  ut_trs_active_ctx = NULL;
  return ret;
}

/* a stream pkt of index idx, its TSC and PTP stamps both stamp, of no frame */
static void ut_trs_stream_stamp(struct rte_mbuf* m, uint32_t idx, uint64_t stamp) {
  st_tx_mbuf_set_idx(m, idx);
  st_tx_mbuf_set_tsc(m, stamp);
  st_tx_mbuf_set_ptp(m, stamp);
  st_tx_mbuf_set_priv(m, NULL);
}

int ut_trs_enqueue_stream_bulk(ut_trs_ctx* ctx, const uint32_t* idx, int n,
                               uint64_t stamp) {
  struct rte_mbuf* pkts[ST_SESSION_MAX_BULK];

  if (n > ST_SESSION_MAX_BULK || rte_pktmbuf_alloc_bulk(ctx->stream_pool, pkts, n) < 0)
    return -ENOMEM;
  for (int i = 0; i < n; i++) ut_trs_stream_stamp(pkts[i], idx[i], stamp);
  if (!rte_ring_sp_enqueue_bulk(ctx->session.ring[MTL_SESSION_PORT_P], (void**)pkts, n,
                                NULL)) {
    rte_pktmbuf_free_bulk(pkts, n);
    return -ENOSPC;
  }
  return 0;
}

int ut_trs_call_way_burst(ut_trs_ctx* ctx, int way) {
  struct st_tx_video_session_impl* s = &ctx->session;

  s->pacing_way[MTL_SESSION_PORT_P] = (enum st21_tx_pacing_way)way;
  if (ut_trs_select_pacing_burst(s, MTL_SESSION_PORT_P) < 0) return -EIO;
  ut_trs_active_ctx = ctx;
  int ret = s->pacing_burst[MTL_SESSION_PORT_P](&ctx->impl, s, MTL_SESSION_PORT_P);
  ut_trs_active_ctx = NULL;
  return ret;
}

static uint32_t ut_trs_fuzz_rand(uint64_t* state) {
  *state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
  return (uint32_t)(*state >> 33);
}

/* the builder's next bulk of the fuzz stream: pkts of frames of frame_pkts, the frame's
 * last bulk filled up with dummies, each stamped from its frame's packet 0 */
static int ut_trs_fuzz_build(struct ut_trs_ctx* ctx, uint32_t frame_pkts, uint64_t* seq,
                             uint64_t* frame_tsc, uint64_t frame_ns) {
  struct st_tx_video_session_impl* s = &ctx->session;
  struct rte_mbuf* pkts[ST_SESSION_MAX_BULK];
  unsigned int bulk = s->bulk;

  if (rte_ring_free_count(s->ring[MTL_SESSION_PORT_P]) < bulk) return 0;
  if (rte_pktmbuf_alloc_bulk(ctx->stream_pool, pkts, bulk) < 0) return 0;
  for (unsigned int i = 0; i < bulk; i++) {
    bool dummy = ctx->stream_idx >= frame_pkts;
    uint64_t stamp = *frame_tsc + (uint64_t)(ctx->stream_idx * s->pacing.trs);
    ut_trs_stream_stamp(pkts[i], dummy ? ST_TX_DUMMY_PKT_IDX : ctx->stream_idx, stamp);
    pkts[i]->hash.usr = (uint32_t)(++(*seq));
    ctx->stream_idx++;
  }
  if (ctx->stream_idx >= frame_pkts) {
    ctx->stream_idx = 0;
    /* a late builder resyncs its next frame to now, as the epoch pacing does */
    *frame_tsc = RTE_MAX(*frame_tsc + frame_ns, ctx->last_tsc + frame_ns / 2);
  }
  rte_ring_sp_enqueue_bulk(s->ring[MTL_SESSION_PORT_P], (void**)pkts, bulk, NULL);
  return 1;
}

/* what the transmitter holds must add up: each stream mbuf is in the pool, the ring or
 * inflight, and each pad reference is the pad's own or one a refused pad keeps */
static const char* ut_trs_fuzz_check(struct ut_trs_ctx* ctx) {
  struct st_tx_video_session_impl* s = &ctx->session;
  const int p = MTL_SESSION_PORT_P;
  unsigned int held = rte_mempool_avail_count(ctx->stream_pool) +
                      rte_ring_count(s->ring[p]) + s->trs_inflight_num[p] +
                      s->trs_inflight_num2[p];

  if (ctx->fuzz_violation) {
    snprintf(ctx->fuzz_msg, sizeof(ctx->fuzz_msg), "%s: %s", ctx->fuzz_violation,
             ctx->fuzz_detail);
    return ctx->fuzz_msg;
  }
  if (held < ctx->stream_pool->size) return "a stream mbuf leaked";
  if (held > ctx->stream_pool->size)
    return "a stream mbuf was freed twice or is held twice";
  if (rte_mempool_avail_count(ctx->stream_pool) < ctx->stream_pool->size && tv_drained(s))
    return "a free of the session would not wait for a pkt the transmitter holds";
  struct rte_mbuf* pads[] = {s->pad[p][ST20_PKT_TYPE_NORMAL], s->pre_arm_pad[p]};
  if (s->trs_pad_inflight_num[p] && s->trs_pad_inflight[p] != pads[0] &&
      s->trs_pad_inflight[p] != pads[1])
    return "the refused pads retry as no pad of the port";
  for (size_t k = 0; k < RTE_DIM(pads); k++) {
    unsigned int refused =
        pads[k] == s->trs_pad_inflight[p] ? s->trs_pad_inflight_num[p] : 0;
    if (pads[k] && rte_mbuf_refcnt_read(pads[k]) != 1 + refused)
      return "the pad references do not match the refused pads";
  }
  for (int j = 0; j < ST_TX_VIDEO_RL_TRIM_PAD_MAX; j++)
    if (rte_mbuf_refcnt_read(s->trim_pad[p][j]) != 1)
      return "a trim pad reference leaked";
  return NULL;
}

void ut_trs_set_bulk(ut_trs_ctx* ctx, unsigned int bulk) {
  ctx->session.bulk = bulk;
}

int ut_trs_fuzz(ut_trs_ctx* ctx, int way, uint64_t seed, uint32_t steps,
                uint32_t frame_pkts, const char** what) {
  struct st_tx_video_session_impl* s = &ctx->session;
  const int p = MTL_SESSION_PORT_P;
  const long double trs = s->pacing.trs;
  const uint64_t frame_ns = (uint64_t)(frame_pkts * trs * 1.2);
  uint64_t rnd = seed * 2654435761ULL + 1, seq = 0;
  uint64_t frame_tsc = ctx->last_tsc + frame_ns;
  uint32_t down_steps = 0;
  int ret = 0;

  *what = NULL;
  s->pacing_way[p] = (enum st21_tx_pacing_way)way;
  if (ut_trs_select_pacing_burst(s, p) < 0) return -EIO;
  s->ops.num_port = 1;
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME; /* tv_drained(): no pkt to build */
  ctx->impl.inf[MTL_PORT_P].ptp_get_time_fn = ut_trs_ptp_time_fn;
  ctx->stream_idx = 0;
  ctx->fuzz_accept = -1;
  ctx->fuzz_last_seq = 0;
  ctx->fuzz_clock_max = 0;
  ctx->fuzz_violation = NULL;
  ctx->fuzz_detail[0] = 0;
  for (uint32_t step = 1; step <= steps + 4000 && !ret; step++) {
    bool drain = step > steps;
    uint32_t r = ut_trs_fuzz_rand(&rnd);

    if (!drain) {
      for (uint32_t b = r % 4; b; b--)
        ut_trs_fuzz_build(ctx, frame_pkts, &seq, &frame_tsc, frame_ns);
      r = ut_trs_fuzz_rand(&rnd);
      switch (r % 64) {
        case 0: /* the clock steps back */
          ctx->last_tsc -= RTE_MIN(ctx->last_tsc, (uint64_t)(r % 100000));
          break;
        case 1: /* it jumps on, past any target */
          ctx->last_tsc += (uint64_t)NS_PER_S + r % 1000;
          break;
        case 2: /* a frame stamped over a second ahead, or one far behind */
          frame_tsc = r & 1 ? ctx->last_tsc + 2 * (uint64_t)NS_PER_S : ctx->last_tsc / 2;
          break;
        case 3: /* the link goes down for a few visits */
          if (!down_steps) {
            down_steps = 1 + r % 8;
            ut_trs_set_link_down(ctx, true);
          }
          break;
        default:
          break;
      }
      if (down_steps && !--down_steps) ut_trs_set_link_down(ctx, false);
      r = ut_trs_fuzz_rand(&rnd);
      /* the NIC takes all, or 0 to bulk + pads - 1 of a call */
      ctx->fuzz_accept = r % 4 ? -1 : (int)(r / 4 % (ST_SESSION_MAX_BULK + 3));
      ctx->last_tsc += r % (uint64_t)(3 * s->bulk * trs + 1);
    } else {
      if (down_steps) ut_trs_set_link_down(ctx, (down_steps = 0));
      /* first the NIC still refuses some, as the last pkts then wait on their own */
      ctx->fuzz_accept =
          step > steps + 1000 || r % 4 ? -1 : (int)(r / 4 % (ST_SESSION_MAX_BULK + 3));
      ctx->last_tsc += (uint64_t)(s->bulk * trs) + 1;
      if (step == steps + 1) frame_tsc = ctx->last_tsc; /* the rest is due */
    }
    s->tx_queue_recovery_pending[p] = false; /* the session's job, not under test */
    ut_trs_visit_alone(ctx);
    ut_trs_active_ctx = ctx;
    s->pacing_burst[p](&ctx->impl, s, p);
    ut_trs_active_ctx = NULL;
    /* a pkt the port released stays due when the clock steps back after */
    ctx->fuzz_clock_max = RTE_MAX(ctx->fuzz_clock_max, ctx->last_tsc);
    *what = ut_trs_fuzz_check(ctx);
    if (*what) ret = (int)step;
    if (drain && !rte_ring_count(s->ring[p]) && !s->trs_inflight_num[p] &&
        !s->trs_inflight_num2[p] && !s->trs_pad_inflight_num[p])
      break;
  }
  if (!ret && (rte_ring_count(s->ring[p]) || s->trs_inflight_num[p] ||
               s->trs_inflight_num2[p] || s->trs_pad_inflight_num[p])) {
    *what = "the transmitter never sent what it held, once the NIC took all";
    ret = (int)(steps + 4000);
  }
  ctx->fuzz_accept = INT32_MIN;
  return ret;
}

void ut_trs_set_poison(ut_trs_ctx* ctx, bool on, uint32_t idx, uint64_t tsc) {
  ctx->poison = on;
  ctx->poison_idx = idx;
  ctx->poison_tsc = tsc;
}

uint32_t ut_trs_nic_pads(const ut_trs_ctx* ctx) {
  return ctx->nic_pads;
}

void ut_trs_clock_reads(uint32_t* tsc, uint32_t* ptp) {
  *tsc = ut_trs_tsc_reads;
  *ptp = ut_trs_ptp_reads;
}

uint64_t ut_trs_stat_pkts_burst_dummy(const ut_trs_ctx* ctx) {
  return ctx->session.stat_pkts_burst_dummy;
}

void ut_trs_set_nic_burst_ns(ut_trs_ctx* ctx, uint32_t ns) {
  ctx->nic_burst_ns = ns;
}

void ut_trs_set_sch_schedule_ns(ut_trs_ctx* ctx, uint32_t ns) {
  ctx->impl.sch_schedule_ns = ns;
}

static void ut_trs_transmitter_session(struct st_tx_video_session_impl* s) {
  s->ops.num_port = 1;
  s->pacing_way[MTL_SESSION_PORT_P] = ST21_TX_PACING_WAY_RL;
  s->pacing_burst[MTL_SESSION_PORT_P] = video_trs_rl_burst;
}

int ut_trs_call_transmitter(ut_trs_ctx** ctx, int n) {
  static struct st_tx_video_sessions_mgr mgr;
  struct st_video_transmitter_impl trs = {.parent = &ctx[0]->impl, .mgr = &mgr};

  memset(&mgr, 0, sizeof(mgr));
  mgr.max_idx = n;
  for (int i = 0; i < n; i++) {
    rte_spinlock_init(&mgr.mutex[i]);
    mgr.sessions[i] = &ctx[i]->session;
    ctx[i]->session.mgr = &mgr;
    ut_trs_transmitter_session(&ctx[i]->session);
  }
  ut_trs_active_ctx = ctx[0];
  int pending = video_trs_tasklet_handler(&trs);
  ut_trs_active_ctx = NULL;
  for (int i = 0; i < n; i++) ctx[i]->session.mgr = &ctx[i]->mgr;
  return pending;
}

void ut_trs_stream_fill(ut_trs_ctx* ctx) {
  struct rte_ring* ring = ctx->session.ring[MTL_SESSION_PORT_P];

  while (rte_ring_free_count(ring)) {
    struct rte_mbuf* m = rte_pktmbuf_alloc(ctx->stream_pool);
    if (!m) break;
    st_tx_mbuf_set_idx(m, ctx->stream_idx++);
    rte_ring_sp_enqueue(ring, m);
  }
}

void ut_trs_stream_frame_end(ut_trs_ctx* ctx, uint32_t pkts, uint64_t target_tsc) {
  struct rte_ring* ring = ctx->session.ring[MTL_SESSION_PORT_P];

  /* the builder queues whole bulks: packet 0 and the next frame's first pkts */
  for (uint32_t i = 0; i < pkts + ctx->session.bulk; i++) {
    struct rte_mbuf* m = rte_pktmbuf_alloc(ctx->stream_pool);
    if (!m) break;
    if (i == pkts) ctx->stream_idx = 0;
    if (i == pkts) st_tx_mbuf_set_tsc(m, target_tsc);
    st_tx_mbuf_set_idx(m, ctx->stream_idx++);
    if (rte_ring_sp_enqueue(ring, m) < 0) rte_pktmbuf_free(m);
  }
}

void ut_trs_stream_rounds(ut_trs_ctx* ctx, uint64_t duration_ns, uint64_t round_ns) {
  uint64_t end = ctx->last_tsc + duration_ns;

  while (ctx->last_tsc < end) {
    ut_trs_stream_fill(ctx);
    ut_trs_call_transmitter(&ctx, 1);
    ctx->last_tsc += round_ns;
  }
}

void ut_trs_stall_stream(ut_trs_ctx* ctx, uint64_t stall_ns) {
  ctx->last_tsc += stall_ns;
}

void ut_trs_stall_stream_wire(ut_trs_ctx* ctx, uint64_t stall_ns) {
  for (uint32_t i = ctx->nic_head; i != ctx->nic_tail; i++)
    if (ctx->nic_done[i % UT_TRS_NIC_FIFO] > ctx->last_tsc)
      ctx->nic_done[i % UT_TRS_NIC_FIFO] += stall_ns;
  if (ctx->nic_last_done > ctx->last_tsc) ctx->nic_last_done += stall_ns;
}

void ut_trs_pause_stream_wire(ut_trs_ctx* ctx, uint64_t pause_ns) {
  long double tokens = RTE_MIN(ctx->nic_bucket_ns, (long double)pause_ns);
  long double t0 = ctx->last_tsc;

  /* the shaper spends the tokens of the pause on the queued pkts at once */
  for (uint32_t i = ctx->nic_head; i != ctx->nic_tail; i++) {
    long double* done = &ctx->nic_done[i % UT_TRS_NIC_FIFO];
    if (*done > t0) *done = t0 + pause_ns + RTE_MAX(0.0L, *done - t0 - tokens);
  }
  if (ctx->nic_last_done > t0)
    ctx->nic_last_done = t0 + pause_ns + RTE_MAX(0.0L, ctx->nic_last_done - t0 - tokens);
  ctx->nic_full_tsc += pause_ns - tokens;
}

void ut_trs_set_stream_build(ut_trs_ctx* ctx, uint32_t pkts) {
  ctx->stream_build = pkts;
}

void ut_trs_set_stream_target(ut_trs_ctx* ctx, uint64_t target_tsc) {
  ctx->stream_target_tsc = target_tsc;
}

long double ut_trs_stream_max_late_vs_target_ns(const ut_trs_ctx* ctx) {
  return ctx->nic_max_late_vs_target;
}

long double ut_trs_stream_max_late_ns(const ut_trs_ctx* ctx) {
  return ctx->nic_max_late;
}

long double ut_trs_stream_ahead_ns(const ut_trs_ctx* ctx) {
  return RTE_MAX(ctx->nic_last_done - ctx->last_tsc, 0.0L);
}

void ut_trs_set_link_down(ut_trs_ctx* ctx, bool down) {
  for (int i = 0; i < MTL_PORT_MAX; i++)
    rte_atomic32_set(&ctx->impl.inf[i].link_down, down);
}

int ut_trs_link_calls(void) {
  return ut_trs_link_get_calls;
}

int ut_trs_link_down_drops(const ut_trs_ctx* ctx) {
  return ctx->session.stat_pkts_link_down_drop;
}

void ut_trs_hold_pkt(ut_trs_ctx* ctx) {
  rte_mbuf_refcnt_update(ctx->inflight_mbuf, 1);
}

uint16_t ut_trs_pkt_refcnt(const ut_trs_ctx* ctx) {
  return rte_mbuf_refcnt_read(ctx->inflight_mbuf);
}

uint32_t ut_trs_stream_nic_desc_used(const ut_trs_ctx* ctx) {
  return ctx->nic_used;
}

void ut_trs_set_mixed_accept(ut_trs_ctx* ctx, uint16_t n) {
  ctx->mixed_accept = n;
}

void ut_trs_set_mixed_stall(ut_trs_ctx* ctx, uint64_t ns) {
  ctx->mixed_stall_ns = ns;
}

void ut_trs_set_rtcp(ut_trs_ctx* ctx, bool on) {
  /* never dereferenced: the transmitter only hands it to the buffer mock */
  ctx->session.rtcp_tx[MTL_SESSION_PORT_P] = on ? (struct mt_rtcp_tx*)ctx : NULL;
}

void ut_trs_set_first_pkt_frame(ut_trs_ctx* ctx, void* frame, uint16_t len) {
  st_tx_mbuf_set_priv(ctx->inflight_mbuf, frame);
  ctx->inflight_mbuf->pkt_len = len;
  ctx->inflight_mbuf->data_len = len;
}

uint32_t ut_trs_frame_starts(const ut_trs_ctx* ctx, void** frame) {
  if (frame) *frame = ctx->frame_start_frame;
  return ctx->frame_starts;
}

uint32_t ut_trs_rtcp_buffered(const ut_trs_ctx* ctx, uint32_t* pads) {
  if (pads) *pads = ctx->rtcp_buffered_pads;
  return ctx->rtcp_buffered;
}

uint32_t ut_trs_mixed_calls(const ut_trs_ctx* ctx) {
  return ctx->mixed_calls;
}

uint64_t ut_trs_port_bytes(const ut_trs_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].bytes;
}

uint64_t ut_trs_port_packets(const ut_trs_ctx* ctx) {
  return ctx->session.port_user_stats.common.port[MTL_SESSION_PORT_P].packets;
}

struct ut_trs_sch {
  struct ut_trs_ctx clock;
  struct st_tx_video_sessions_mgr mgr;
  struct st_video_transmitter_impl trs;
  ut_trs_ctx* ctxs[ST_SCH_MAX_TX_VIDEO_SESSIONS];
  uint64_t last[ST_SCH_MAX_TX_VIDEO_SESSIONS]; /* where each one's last visit ended */
  uint64_t* now;
  ut_trs_visit_fn before, after, burst;
  void* arg;
  void* burst_arg;
  uint32_t dp_gets;
  uint32_t tsc_reads;
  uint32_t trylocks;
  uint32_t unguarded;
  pthread_t writer;
  int writer_idx;
  atomic_bool writer_in;
};

static struct ut_trs_sch* ut_trs_active_sch;

/* a session's pacing call or burst: a writer that took its lock now, as after the scan
 * read it, waits only while the tasklet is in its slot */
static void ut_trs_sch_access(int idx, bool burst) {
  struct ut_trs_sch* sch = ut_trs_active_sch;
  if (!sch) return;
  if (atomic_load(&sch->mgr.dp_slot.idx) != idx ||
      rte_spinlock_is_locked(&sch->mgr.mutex[idx]))
    sch->unguarded++;
  if (burst && sch->burst) sch->burst(idx, sch->burst_arg);
}

static struct ut_trs_ctx* ut_trs_sch_burst_ctx(struct mt_txq_entry* entry) {
  struct ut_trs_sch* sch = ut_trs_active_sch;
  if (!sch) return NULL;
  for (int i = 0; i < sch->mgr.max_idx; i++) {
    ut_trs_ctx* ctx = sch->ctxs[i];
    if (entry != (struct mt_txq_entry*)&ctx->queue_tag[MTL_SESSION_PORT_P] &&
        entry != (struct mt_txq_entry*)&ctx->queue_tag[MTL_SESSION_PORT_R])
      continue;
    if (*sch->now > ctx->last_tsc)
      ut_trs_advance_mock_tsc(ctx, *sch->now - ctx->last_tsc);
    return ctx;
  }
  return NULL;
}

static void ut_trs_sch_burst_done(struct ut_trs_ctx* ctx) {
  struct ut_trs_sch* sch = ut_trs_active_sch;
  sch->last[ctx->session.idx] = ctx->last_tsc;
  if (ctx->last_tsc > *sch->now) *sch->now = ctx->last_tsc;
}

/* the pacing tasklet of a scheduler's session: its visit starts at the lcore clock, which
 * then moves to where the visit ended */
static int ut_trs_sch_visit(struct mtl_main_impl* impl,
                            struct st_tx_video_session_impl* s,
                            enum mtl_session_port s_port) {
  struct ut_trs_sch* sch = ut_trs_active_sch;
  ut_trs_ctx* ctx = sch->ctxs[s->idx];
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(s_port);

  ut_trs_sch_access(s->idx, false);
  if (sch->before && !sch->before(s->idx, sch->arg)) return MTL_TASKLET_ALL_DONE;
  if (*sch->now > sch->last[s->idx])
    ut_trs_advance_mock_tsc(ctx, *sch->now - sch->last[s->idx]);
  int ret = ut_trs_call_rl_burst(ctx);
  ut_trs_sch_access(s->idx, false);
  sch->last[s->idx] = ctx->last_tsc;
  if (ctx->last_tsc > *sch->now) *sch->now = ctx->last_tsc;
  if (sch->after) sch->after(s->idx, sch->arg);
  return ret;
}

ut_trs_sch* ut_trs_sch_create(ut_trs_ctx** ctxs, int n, uint64_t* now) {
  if (n > ST_SCH_MAX_TX_VIDEO_SESSIONS) return NULL;
  ut_trs_sch* sch = calloc(1, sizeof(*sch));
  if (!sch) return NULL;
  sch->now = now;
  sch->clock.clock = now;
  sch->trs.parent = &sch->clock.impl;
  sch->trs.mgr = &sch->mgr;
  sch->mgr.parent = &sch->clock.impl;
  sch->mgr.max_idx = n;
  mt_sch_dp_slot_init(&sch->mgr.dp_slot);
  /* the caller is the scheduler's thread, which no writer waits for */
  mt_sch_instance(&sch->clock.impl, 0)->t_pid = rte_gettid();
  for (int i = 0; i < n; i++) {
    struct st_tx_video_session_impl* s = &ctxs[i]->session;
    sch->ctxs[i] = ctxs[i];
    sch->last[i] = *now;
    rte_spinlock_init(&sch->mgr.mutex[i]);
    sch->mgr.sessions[i] = s;
    s->mgr = &sch->mgr;
    s->idx = i;
    s->ops.num_port = 1;
    s->pacing_way[MTL_SESSION_PORT_P] = ST21_TX_PACING_WAY_RL;
    s->pacing_burst[MTL_SESSION_PORT_P] = ut_trs_sch_visit;
  }
  return sch;
}

void ut_trs_sch_destroy(ut_trs_sch* sch) {
  if (!sch) return;
  for (int i = 0; i < sch->mgr.max_idx; i++)
    sch->ctxs[i]->session.mgr = &sch->ctxs[i]->mgr;
  free(sch);
}

void ut_trs_sch_set_visit(ut_trs_sch* sch, ut_trs_visit_fn before, ut_trs_visit_fn after,
                          void* arg) {
  sch->before = before;
  sch->after = after;
  sch->arg = arg;
}

void ut_trs_sch_set_schedule_ns(ut_trs_sch* sch, uint32_t ns) {
  ut_trs_set_sch_schedule_ns(&sch->clock, ns);
}

int ut_trs_sch_call(ut_trs_sch* sch) {
  ut_trs_active_sch = sch;
  ut_trs_dp_gets = 0;
  ut_trs_tsc_reads = 0;
  ut_trs_trylocks = 0;
  sch->unguarded = 0;
  int ret = video_trs_tasklet_handler(&sch->trs);
  sch->dp_gets = ut_trs_dp_gets;
  sch->tsc_reads = ut_trs_tsc_reads;
  sch->trylocks = ut_trs_trylocks;
  ut_trs_active_sch = NULL;
  return ret;
}

uint32_t ut_trs_sch_dp_gets(const ut_trs_sch* sch) {
  return sch->dp_gets;
}

uint32_t ut_trs_sch_tsc_reads(const ut_trs_sch* sch) {
  return sch->tsc_reads;
}

uint32_t ut_trs_sch_trylocks(const ut_trs_sch* sch) {
  return sch->trylocks;
}

uint32_t ut_trs_sch_unguarded(const ut_trs_sch* sch) {
  return sch->unguarded;
}

int ut_trs_sch_slot(const ut_trs_sch* sch) {
  return atomic_load(&sch->mgr.dp_slot.idx);
}

bool ut_trs_sch_locked(const ut_trs_sch* sch, int i) {
  return rte_spinlock_is_locked((rte_spinlock_t*)&sch->mgr.mutex[i]);
}

void ut_trs_sch_set_burst(ut_trs_sch* sch, ut_trs_visit_fn burst, void* arg) {
  sch->burst = burst;
  sch->burst_arg = arg;
}

void ut_trs_sch_force_fence(ut_trs_sch* sch) {
  sch->mgr.dp_slot.fence = true;
}

static void* ut_trs_sch_writer_thread(void* arg) {
  struct ut_trs_sch* sch = arg;

  tx_video_session_get(&sch->mgr, sch->writer_idx);
  atomic_store(&sch->writer_in, true);
  return NULL;
}

int ut_trs_sch_writer_start(ut_trs_sch* sch, int i) {
  struct mtl_sch_impl* s = mt_sch_instance(&sch->clock.impl, 0);

  sch->writer_idx = i;
  atomic_store(&sch->writer_in, false);
  /* a pass is in flight until ut_trs_sch_writer_put() */
  atomic_store(&s->qs_seen, atomic_load(&s->qs_token));
  return -pthread_create(&sch->writer, NULL, ut_trs_sch_writer_thread, sch);
}

bool ut_trs_sch_writer_in(ut_trs_sch* sch, uint32_t wait_us) {
  uint64_t end = rte_get_tsc_cycles() + rte_get_tsc_hz() * wait_us / US_PER_S;

  while (!atomic_load(&sch->writer_in) && rte_get_tsc_cycles() < end) rte_pause();
  return atomic_load(&sch->writer_in);
}

void ut_trs_sch_writer_put(ut_trs_sch* sch) {
  atomic_store(&mt_sch_instance(&sch->clock.impl, 0)->qs_seen, UINT64_MAX);
  pthread_join(sch->writer, NULL);
  tx_video_session_put(&sch->mgr, sch->writer_idx);
}

int ut_trs_sch_get_stats(ut_trs_sch* sch, int i) {
  struct st_tx_video_session_handle_impl h = {.type = MT_HANDLE_TX_VIDEO,
                                              .impl = &sch->ctxs[i]->session};
  struct st20_tx_user_stats stats;

  return st20_tx_get_session_stats(&h, &stats);
}

void ut_trs_sch_empty_slot(ut_trs_sch* sch, int i) {
  sch->mgr.sessions[i] = NULL;
}

void ut_trs_sch_lock(ut_trs_sch* sch, int i, bool lock) {
  if (lock)
    rte_spinlock_lock(&sch->mgr.mutex[i]);
  else
    rte_spinlock_unlock(&sch->mgr.mutex[i]);
}

/* the next bulk, as tv_tasklet_frame() builds it: dummies past a frame's end, a target
 * on pkt 0 only, and the same pkts for each leg */
static int ut_trs_feed_bulk(ut_trs_ctx* ctx, const struct ut_trs_frames_case* c,
                            int num_port) {
  struct rte_mbuf* pkts[MTL_SESSION_PORT_MAX][ST_TX_VIDEO_MAX_BULK];

  for (int p = 0; p < num_port; p++) {
    if (rte_pktmbuf_alloc_bulk(ctx->frame_pool, pkts[p], c->bulk) < 0) {
      if (p) rte_pktmbuf_free_bulk(pkts[0], c->bulk);
      return -ENOMEM;
    }
  }
  for (unsigned int i = 0; i < c->bulk; i++) {
    int idx = ctx->feed_next < 0 ? ctx->feed_next + c->total_pkts : ctx->feed_next;
    if (!ctx->feed_next) {
      int f = ctx->feed_frame;
      ctx->frame_target[f] = c->hold_ns ? ctx->last_tsc + c->hold_ns : 1;
    }
    for (int p = 0; p < num_port; p++) {
      st_tx_mbuf_set_priv(pkts[p][i], NULL);
      st_tx_mbuf_set_idx(pkts[p][i],
                         idx < c->total_pkts ? (uint32_t)idx : ST_TX_DUMMY_PKT_IDX);
      if (!ctx->feed_next)
        st_tx_mbuf_set_tsc(pkts[p][i], ctx->frame_target[ctx->feed_frame]);
    }
    if (ctx->feed_next < c->total_pkts) ctx->feed_next++;
  }
  if (ctx->feed_next >= c->total_pkts) {
    ctx->feed_frame++;
    ctx->feed_next = 0;
  }
  for (int p = 0; p < num_port; p++) {
    if (!rte_ring_sp_enqueue_bulk(ctx->session.ring[p], (void**)pkts[p], c->bulk, NULL)) {
      for (int q = p; q < num_port; q++) rte_pktmbuf_free_bulk(pkts[q], c->bulk);
      return -ENOSPC;
    }
  }
  return 0;
}

static bool ut_trs_frames_idle(const struct st_tx_video_session_impl* s, int num_port) {
  for (int p = 0; p < num_port; p++) {
    if (!rte_ring_empty(s->ring[p]) || s->trs_inflight_num[p] ||
        s->trs_inflight_num2[p] || s->trs_pad_inflight_num[p])
      return false;
  }
  return true;
}

int ut_trs_log_wire(ut_trs_ctx* ctx) {
  const size_t n = (size_t)UT_TRS_WIRE_MAX * MTL_SESSION_PORT_MAX;

  if (!ctx->wire) ctx->wire = calloc(n, sizeof(*ctx->wire));
  if (!ctx->wire_tsc) ctx->wire_tsc = calloc(n, sizeof(*ctx->wire_tsc));
  return ctx->wire && ctx->wire_tsc ? 0 : -ENOMEM;
}

int ut_trs_run_frames(ut_trs_ctx* ctx, const struct ut_trs_frames_case* c) {
  static unsigned int frames_idx;
  struct st_tx_video_session_impl* s = &ctx->session;
  char name[RTE_MEMPOOL_NAMESIZE];
  int ret = -ETIMEDOUT;
  int num_port = c->redundant ? 2 : 1;

  if (!c->bulk || c->bulk > ST_TX_VIDEO_MAX_BULK || c->lead >= c->bulk ||
      c->frames > UT_TRS_MAX_FRAMES || ctx->frame_pool || ctx->stream_pool)
    return -EINVAL;
  if (ut_trs_log_wire(ctx) < 0) return -ENOMEM;
  (void)snprintf(name, sizeof(name), "ut_trs_frames_%u", frames_idx);
  ctx->frame_pool =
      rte_pktmbuf_pool_create(name, 512, 0, sizeof(struct mt_muf_priv_data),
                              RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
  if (!ctx->frame_pool) return -ENOMEM;
  for (int p = 0; p < num_port; p++) {
    (void)snprintf(name, sizeof(name), "ut_trs_frames_ring_%u_%d", frames_idx, p);
    struct rte_ring* ring = ut_ring_create(name, 64);
    if (!ring) return -ENOMEM;
    if (s->ring[p]) rte_ring_free(s->ring[p]);
    s->ring[p] = ring;
  }
  frames_idx++;
  s->ops.num_port = num_port;

  s->bulk = c->bulk;
  s->pacing.pad_interval = c->pad_interval;
  s->pacing.trs = UT_TRS_FRAME_TRS;
  /* no warm-up pads: packet 0 waits for its target in WAIT_WARMUP */
  s->pacing.warm_pkts = 0;
  st_tx_video_pacing_sync(&s->pacing);
  ctx->burst_accept_limit = c->accept_limit;
  ctx->burst_fail_every = c->fail_every;
  ctx->tsc_script_len = 0;
  ctx->feed_frame = 0;
  ctx->feed_next = -(int)c->lead;

  ut_trs_active_ctx = ctx;
  for (uint32_t step = 0; step < UT_TRS_FRAME_STEPS; step++) {
    while (ctx->feed_frame < c->frames &&
           rte_ring_free_count(s->ring[num_port - 1]) >= c->bulk &&
           rte_ring_free_count(s->ring[MTL_SESSION_PORT_P]) >= c->bulk) {
      ret = ut_trs_feed_bulk(ctx, c, num_port);
      if (ret < 0) goto out;
    }
    if (ctx->feed_frame == c->frames && ut_trs_frames_idle(s, num_port)) {
      ret = 0;
      break;
    }
    ret = -ETIMEDOUT;
    for (int p = 0; p < num_port; p++) video_trs_rl_burst(&ctx->impl, s, p);
    rte_pktmbuf_free_bulk(ctx->sent, ctx->sent_count);
    ctx->sent_count = 0;
  }
out:
  ut_trs_active_ctx = NULL;
  return ret;
}

uint32_t ut_trs_wire_count(const ut_trs_ctx* ctx) {
  return ut_trs_wire_count_port(ctx, MTL_SESSION_PORT_P);
}

uint32_t ut_trs_wire(const ut_trs_ctx* ctx, uint32_t pos) {
  return ut_trs_wire_port(ctx, MTL_SESSION_PORT_P, pos);
}

uint32_t ut_trs_wire_count_port(const ut_trs_ctx* ctx, int port) {
  return ctx->wire_count[port];
}

uint32_t ut_trs_wire_port(const ut_trs_ctx* ctx, int port, uint32_t pos) {
  return pos < ctx->wire_count[port] ? ctx->wire[port * UT_TRS_WIRE_MAX + pos]
                                     : UINT32_MAX;
}

uint64_t ut_trs_wire_tsc(const ut_trs_ctx* ctx, uint32_t pos) {
  return pos < ctx->wire_count[MTL_SESSION_PORT_P] ? ctx->wire_tsc[pos] : 0;
}

uint64_t ut_trs_frame_target(const ut_trs_ctx* ctx, int frame) {
  return frame < UT_TRS_MAX_FRAMES ? ctx->frame_target[frame] : 0;
}

unsigned int ut_trs_frame_pkts_in_use(const ut_trs_ctx* ctx) {
  return ctx->frame_pool ? rte_mempool_in_use_count(ctx->frame_pool) : 0;
}
