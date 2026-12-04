/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _ST_LIB_TX_VIDEO_RL_HEAD_H_
#define _ST_LIB_TX_VIDEO_RL_HEAD_H_

#include <math.h>
#include <rte_common.h>
#include <rte_ether.h>
#include <stdbool.h>
#include <stdint.h>

/* a pad burst returning later than this past its plan stalled: a healthy one returns
 * well within it, a timer tick costs 2-10 us */
#define ST_TX_VIDEO_RL_STALL_NS (2 * NS_PER_US)
/* the longest such tick measured: the anchor's cover is this and a healthy burst */
#define ST_TX_VIDEO_RL_TICK_NS (10 * (uint64_t)NS_PER_US)
#define ST_TX_VIDEO_RL_MAX_PADS_PER_BURST (32)
/* bytes, ICE_SCHED_DFLT_BURST_SIZE of the out-of-tree ice that RL requires; the 15 KB
 * bucket of an unpatched ice before 2.7.6 would launch packet 0 ~10 pkts early */
#define ST_TX_VIDEO_RL_VF_BURST_SIZE (2048)
/* the last pre-arm pads are cut by up to TRIM_COARSE bytes each, in TRIM_FINE steps, as
 * the shaper drains a pad that short by its bytes */
#define ST_TX_VIDEO_RL_TRIM_COARSE (64)
#define ST_TX_VIDEO_RL_TRIM_FINE (8)
/* bytes, the shortest pkt measured that an E830 from NVM 2.x never sent in pairs: it
 * paired 1214-1274 B ones, which run ahead of the byte model; 1275-1291 B unmeasured */
#define ST_TX_VIDEO_RL_PAD_MIN (1292)
/* bytes, the shortest uncut pre-arm pad: cut by TRIM_COARSE it is still PAD_MIN, so no
 * pad of a pre-arm pairs */
#define ST_TX_VIDEO_RL_PRE_ARM_PAD (ST_TX_VIDEO_RL_PAD_MIN + ST_TX_VIDEO_RL_TRIM_COARSE)
/* bytes of the wire around a frame: preamble with SFD, and inter-frame gap */
#define ST_TX_VIDEO_RL_PREAMBLE (8)
#define ST_TX_VIDEO_RL_IFG (12)
/* bytes, the most a shaper charges per frame on top of its pkt: its FCS and wire */
#define ST_TX_VIDEO_RL_FRAME_CHARGE \
  (RTE_ETHER_CRC_LEN + ST_TX_VIDEO_RL_PREAMBLE + ST_TX_VIDEO_RL_IFG)

/* the bytes of the uncut pre-arm pad of a port whose NORMAL pkt is normal bytes */
static inline uint16_t st_tx_video_rl_pad_size(uint32_t normal) {
  return (uint16_t)RTE_MAX(normal, (uint32_t)ST_TX_VIDEO_RL_PRE_ARM_PAD);
}

/* scales ns, the shaper time of a pad of from bytes, to one of to bytes. It charges each
 * frame the most, FRAME_CHARGE: for a longer pad that is the shortest time, so a plan of
 * longer pads can only end later than the shaper, never earlier. */
static inline long double st_tx_video_rl_pad_ns(long double ns, uint32_t from,
                                                uint32_t to) {
  return ns * ((long double)(to + ST_TX_VIDEO_RL_FRAME_CHARGE) /
               (from + ST_TX_VIDEO_RL_FRAME_CHARGE));
}

/* the trim_pad[] of a port: the uncut pre-arm pad less TRIM_COARSE or TRIM_FINE bytes */
enum st_tx_video_rl_trim {
  ST_TX_VIDEO_RL_TRIM_PAD_COARSE = 0,
  ST_TX_VIDEO_RL_TRIM_PAD_FINE,
  ST_TX_VIDEO_RL_TRIM_PAD_MAX,
};

/* ice_sched_bw_to_rl_profile() picks the shortest timeslot, 32 << encode psm_clk cycles,
 * that adds more than 128 B of tokens. That is twice what the next shorter one adds, so
 * under 2 * 128.5 B, unless even the shortest (encode 0) adds more. */
#define ST_TX_VIDEO_RL_TOKENS_MAX (257)
/* ICE_PSM_CLK_367MHZ_IN_HZ, the slowest psm_clk ice reads */
#define ST_TX_VIDEO_RL_PSM_CLK_MIN (367647059)
/* ice's other ICE_PSM_CLK_*_IN_HZ */
#define ST_TX_VIDEO_RL_PSM_CLK_390MHZ (390625000)
#define ST_TX_VIDEO_RL_PSM_CLK_416MHZ (416666667)
#define ST_TX_VIDEO_RL_PSM_CLK_446MHZ (446428571)
/* what the NIC and the wire add between the shaper's release and the receiver: 4.4-4.9 us
 * measured on E810 TX to E830 RX, plus margin */
#define ST_TX_VIDEO_RL_WIRE_NS (5500)
/* The latest packet 0 may leave past its target, the TX side's share of the 0..+10 us
 * launch bound. It covers the timeslot grid's aim and timeslot, a trim cut and a kept
 * stall or what a late entry's tail leaves short. */
#define ST_TX_VIDEO_RL_GRID_LATE_MAX_NS (4 * NS_PER_US)

/* the most bytes ice adds per token timeslot on a queue programmed at bps bytes/s */
static inline long double st_tx_video_rl_tokens(uint64_t bps) {
  return RTE_MAX((long double)ST_TX_VIDEO_RL_TOKENS_MAX,
                 (long double)bps / (ST_TX_VIDEO_RL_PSM_CLK_MIN / 32.0L) + 0.5L);
}

/* the bytes of the longest timeslot ice_sched_bw_to_rl_profile() programs, on any psm_clk
 * ice reads, for a queue of bps bytes/s, which iavf or the PMD truncates to kbps */
static inline uint64_t st_tx_video_rl_timeslot_tokens(uint64_t bps) {
  static const uint64_t psm_hz[] = {
      ST_TX_VIDEO_RL_PSM_CLK_MIN, ST_TX_VIDEO_RL_PSM_CLK_390MHZ,
      ST_TX_VIDEO_RL_PSM_CLK_416MHZ, ST_TX_VIDEO_RL_PSM_CLK_446MHZ};
  uint64_t bytes = bps / 1000 * 1000;
  uint64_t most = 0;

  for (unsigned int i = 0; i < RTE_DIM(psm_hz); i++) {
    for (uint64_t ts_rate = psm_hz[i] / 32; ts_rate; ts_rate /= 2) {
      uint64_t tokens = (bytes * 10000 / ts_rate + 5000) / 10000;
      if (tokens > 128) {
        most = RTE_MAX(most, tokens);
        break;
      }
    }
  }
  return most;
}

/* the vrx_room_ns of a frame started past its budget, counted in start_late: check 1
 * does not judge it */
#define ST_TX_VIDEO_RL_ROOM_START_LATE INT32_MIN

/* the RL pre-arm plan of a port, set by tv_rl_plan_init() */
struct st_tx_video_rl_plan {
  long double pad_ns;    /* shaper time of one uncut pre-arm pad, 0 without a plan */
  long double bucket_ns; /* shaper time of a full bucket plus the timeslot aim */
  long double absorb_ns; /* the longest stall or tail shortfall kept, <= 0 for none */
  int64_t trim_pads;     /* st_tx_video_rl_trim_pads() of pad_size */
  uint16_t pad_size;     /* bytes of the uncut pre-arm pad */
  uint16_t anchor_pads;  /* pads of the first burst into an idle shaper */
  bool armed;            /* false: packet 0 is held until its target */
  /* the shaper time of the NIC's full bucket */
  long double refill_ns;
  /* a pkt this plus its vrx_room_ns past its target keeps VRX >= 0; 0: not judged */
  int64_t vrx_budget_ns;
};

/* a pre-arm burst of n uncut pads, the first coarse of them TRIM_COARSE bytes short and
 * the next fine ones TRIM_FINE bytes short */
struct st_tx_video_rl_burst {
  unsigned int n;
  unsigned int coarse;
  unsigned int fine;
  bool last; /* the burst that reaches launch, the only one with cut pads */
};

/* the pads the last burst keeps, enough to cut up to one pad: pad_size / TRIM_COARSE
 * coarse cuts, then TRIM_COARSE / TRIM_FINE fine ones, at most
 * ST_TX_VIDEO_RL_MAX_PADS_PER_BURST */
static inline int64_t st_tx_video_rl_trim_pads(uint16_t pad_size) {
  return RTE_MIN(pad_size / ST_TX_VIDEO_RL_TRIM_COARSE +
                     ST_TX_VIDEO_RL_TRIM_COARSE / ST_TX_VIDEO_RL_TRIM_FINE,
                 ST_TX_VIDEO_RL_MAX_PADS_PER_BURST);
}

/* Plans the next pre-arm burst. drain is the shaper time of one uncut pad, launch when
 * packet 0 should start and drained when the shaper finishes what is queued, all in ns.
 * While more than trim_pads pads are needed, the burst is up to
 * ST_TX_VIDEO_RL_MAX_PADS_PER_BURST of them, keeping trim_pads for the last one, which
 * rounds up to whole pads and cuts the overshoot in whole fine trims. */
static inline struct st_tx_video_rl_burst st_tx_video_rl_next_burst(long double drain,
                                                                    uint16_t pad_size,
                                                                    int64_t trim_pads,
                                                                    long double launch,
                                                                    long double drained) {
  struct st_tx_video_rl_burst b = {0, 0, 0, false};
  int64_t needed = (int64_t)ceill((launch - drained) / drain);
  unsigned int n;

  b.last = needed <= trim_pads;
  n = b.last ? needed : RTE_MIN(needed - trim_pads, ST_TX_VIDEO_RL_MAX_PADS_PER_BURST);
  b.n = n;
  if (b.last) {
    uint32_t cut = (uint32_t)((n * drain - (launch - drained)) * pad_size / drain);

    b.coarse = RTE_MIN(cut / ST_TX_VIDEO_RL_TRIM_COARSE, n);
    b.fine =
        RTE_MIN((cut - b.coarse * ST_TX_VIDEO_RL_TRIM_COARSE) / ST_TX_VIDEO_RL_TRIM_FINE,
                n - b.coarse);
  }
  return b;
}

/* the shaper time a burst adds: a cut pad drains by its bytes */
static inline long double st_tx_video_rl_burst_ns(const struct st_tx_video_rl_burst* b,
                                                  long double drain, uint16_t pad_size) {
  unsigned int n = b->n;
  uint32_t cut =
      b->coarse * ST_TX_VIDEO_RL_TRIM_COARSE + b->fine * ST_TX_VIDEO_RL_TRIM_FINE;

  return n * drain - cut * drain / pad_size;
}

/* how late past its target packet 0 starts behind burst b, planned from drained */
static inline long double st_tx_video_rl_cut_short(const struct st_tx_video_rl_burst* b,
                                                   long double drain, uint16_t pad_size,
                                                   long double target,
                                                   long double drained) {
  return st_tx_video_rl_burst_ns(b, drain, pad_size) - (target - drained);
}

#endif
