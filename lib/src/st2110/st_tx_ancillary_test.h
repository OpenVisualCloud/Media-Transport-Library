/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * ST40 TX test-mutation hooks.
 *
 * In debug builds (MTL_SIMULATE_PACKET_DROPS defined) the macros below expand to real
 * fault-injection logic (seq-gap, bad-parity, no-marker, paced bursts).
 * In release builds they collapse to no-ops / constant defaults so the hot
 * path carries zero test overhead.
 *
 * The hot-path source (st_tx_ancillary_session.c) includes this file and
 * uses *only* the macro names — no #ifdef/#endif blocks leak into the
 * datapath code.
 */

#ifndef _ST_TX_ANCILLARY_TEST_H
#define _ST_TX_ANCILLARY_TEST_H

#include "../mt_log.h"
#include "st_header.h"

/* Number of entries in the redundant-path seq-gap schedule table. */
#define ST40_SEQ_GAP_SCHEDULE_LEN 8

/**
 * Corrupt the parity bits of an already-encoded RFC 8331 sub-packet in place,
 * recomputing the checksum so only parity (not checksum) validation fails on
 * RX. Operates on the wire buffer alone; unconditional so it can be unit
 * tested without MTL_SIMULATE_PACKET_DROPS.
 * @p buf points at the sub-packet's st40_rfc8331_payload_hdr, @p udw_size is
 * the packet's UDW count.
 */
static inline void tx_ancillary_corrupt_parity(uint8_t* buf, uint16_t udw_size) {
  uint8_t* udw_dst = (uint8_t*)&((struct st40_rfc8331_payload_hdr*)buf)->second_hdr_chunk;
  /* Top 2 of each 10-bit word are parity (st40_add_parity_bits()); & 0xFF strips them. */
  for (uint16_t i = 0; i < (uint16_t)(3 + udw_size); i++)
    st40_set_udw(i, st40_get_udw(i, udw_dst) & 0xFF, udw_dst);
  uint16_t cksum = st40_calc_checksum(3 + udw_size, udw_dst);
  st40_set_udw(3 + udw_size, cksum, udw_dst);
}

/* ------------------------------------------------------------------ */
#ifdef MTL_SIMULATE_PACKET_DROPS
/* ========================  DEBUG BUILD  =========================== */

/* -- helpers (static inline, visible only inside the TU) ----------- */

static inline bool tx_ancillary_test_frame_active(
    struct st_tx_ancillary_session_impl* s) {
  return s->test.pattern != ST40_TX_TEST_NONE && s->test_frame_active;
}

/* -- hot-path macros ---------------------------------------------- */

/**
 * Override the RTP sequence step for single-port seq-gap injection.
 * @p _step is an lvalue (uint16_t) mutated in place.
 */
#define TX_ANC_TEST_SEQ_STEP(_s, _step)                                          \
  do {                                                                           \
    if (tx_ancillary_test_frame_active(_s) &&                                    \
        (_s)->test.pattern == ST40_TX_TEST_SEQ_GAP && (_s)->ops.num_port <= 1 && \
        !(_s)->test_seq_gap_fired) {                                             \
      (_step) = 2;                                                               \
      (_s)->test_seq_gap_fired = true;                                           \
    }                                                                            \
  } while (0)

/**
 * Apply tx_ancillary_corrupt_parity() to @p _buf when the BAD_PARITY pattern
 * is active. No-op otherwise.
 */
#define TX_ANC_TEST_CORRUPT_PARITY(_s, _buf, _udw_size)           \
  do {                                                            \
    if (tx_ancillary_test_frame_active(_s) &&                     \
        (_s)->test.pattern == ST40_TX_TEST_BAD_PARITY)            \
      tx_ancillary_corrupt_parity((uint8_t*)(_buf), (_udw_size)); \
  } while (0)

/**
 * Plan the next redundant-path seq-gap (port + size).
 * Full implementation lives here to keep the hot-path source clean.
 */
#define TX_ANC_TEST_SEQ_GAP_PLAN(_s)                                        \
  do {                                                                      \
    static const struct {                                                   \
      enum mtl_session_port port;                                           \
      uint16_t size;                                                        \
    } _sched[] = {{MTL_SESSION_PORT_P, 5}, {MTL_SESSION_PORT_R, 4},         \
                  {MTL_SESSION_PORT_P, 4}, {MTL_SESSION_PORT_R, 5},         \
                  {MTL_SESSION_PORT_P, 4}, {MTL_SESSION_PORT_R, 4},         \
                  {MTL_SESSION_PORT_P, 5}, {MTL_SESSION_PORT_R, 5}};        \
    const uint16_t _slen = RTE_DIM(_sched);                                 \
    if (!(tx_ancillary_test_frame_active(_s) &&                             \
          (_s)->test.pattern == ST40_TX_TEST_SEQ_GAP)) {                    \
      (_s)->test_seq_gap_remaining = 0;                                     \
      (_s)->test_seq_gap_size = 0;                                          \
      break;                                                                \
    }                                                                       \
    if ((_s)->test_seq_gap_remaining) break;                                \
    if ((_s)->ops.num_port <= 1) {                                          \
      uint16_t _tp = (_s)->st40_total_pkts > 0 ? (_s)->st40_total_pkts : 1; \
      uint16_t _g = (_tp >= 5) ? 5 : ((_tp >= 4) ? 4 : 2);                  \
      (_s)->test_seq_gap_target_port = MTL_SESSION_PORT_P;                  \
      (_s)->test_seq_gap_size = _g;                                         \
      (_s)->test_seq_gap_remaining = _g;                                    \
      break;                                                                \
    }                                                                       \
    uint16_t _pi = (_s)->test_seq_gap_plan_idx % _slen;                     \
    (_s)->test_seq_gap_plan_idx = (_pi + 1) % _slen;                        \
    (_s)->test_seq_gap_target_port = _sched[_pi].port;                      \
    (_s)->test_seq_gap_size = _sched[_pi].size;                             \
    (_s)->test_seq_gap_remaining = (_s)->test_seq_gap_size;                 \
  } while (0)

/**
 * Reset test state when a frame build is aborted, and before the empty packet of
 * ST 2110-40 §5.5.
 */
#define TX_ANC_TEST_RESET_STATE(_s)   \
  do {                                \
    (_s)->test_frame_active = false;  \
    (_s)->test_seq_gap_fired = false; \
    (_s)->test_seq_gap_remaining = 0; \
    (_s)->test_seq_gap_size = 0;      \
    (_s)->test_seq_gap_plan_idx = 0;  \
  } while (0)

/**
 * Evaluate to true when the NO_MARKER test pattern is active.
 */
#define TX_ANC_TEST_NO_MARKER(_s) \
  (tx_ancillary_test_frame_active(_s) && (_s)->test.pattern == ST40_TX_TEST_NO_MARKER)

/**
 * Clamp @p _idx so it doesn't exceed @p _cnt when test mode forces extra packets.
 */
#define TX_ANC_TEST_CLAMP_ANC_IDX(_s, _idx, _cnt)                                  \
  do {                                                                             \
    if (tx_ancillary_test_frame_active(_s) && (_s)->split_payload && (_cnt) > 0 && \
        (_idx) >= (_cnt))                                                          \
      (_idx) = (_cnt) - 1;                                                         \
  } while (0)

/**
 * At the start of a new frame decide whether test mutation is active.
 * Also overrides st40_total_pkts for the PACED pattern.
 */
#define TX_ANC_TEST_ACTIVATE_FRAME(_s)                                       \
  do {                                                                       \
    if ((_s)->test.pattern != ST40_TX_TEST_NONE && (_s)->test_frames_left) { \
      (_s)->test_frame_active = true;                                        \
      (_s)->test_frames_left--;                                              \
      (_s)->test_seq_gap_fired = false;                                      \
    } else {                                                                 \
      (_s)->test_frame_active = false;                                       \
    }                                                                        \
    if ((_s)->test_frame_active && (_s)->test.paced_pkt_count)               \
      (_s)->st40_total_pkts = RTE_MAX(1, (int)(_s)->test.paced_pkt_count);   \
  } while (0)

/**
 * Try to drop @p _pkt for redundant-path seq-gap injection.
 * Returns true (and frees the mbuf) if the packet was dropped.
 */
static inline bool tx_ancillary_test_drop_pkt(struct st_tx_ancillary_session_impl* s,
                                              enum mtl_session_port s_port,
                                              struct rte_mbuf* pkt) {
  if (!(tx_ancillary_test_frame_active(s) && s->test.pattern == ST40_TX_TEST_SEQ_GAP &&
        s->ops.num_port > 1 && s_port == s->test_seq_gap_target_port &&
        s->test_seq_gap_remaining))
    return false;
  dbg("%s(%d), drop pkt %u on %s gap=%u/%u frame=%u\n", __func__, s->idx,
      st_tx_mbuf_get_idx(pkt), s_port == MTL_SESSION_PORT_P ? "P" : "R",
      s->test_seq_gap_size, s->test_seq_gap_remaining, s->st40_frame_idx);
  s->test_seq_gap_remaining--;
  rte_pktmbuf_free(pkt);
  return true;
}
#define TX_ANC_TEST_DROP_PKT(_s, _s_port, _pkt) \
  tx_ancillary_test_drop_pkt((_s), (_s_port), (_pkt))

/**
 * Override pacing interval for the PACED test pattern.
 * @p _pkt_time is an lvalue (double) mutated in place.
 */
#define TX_ANC_TEST_PACING_OVERRIDE(_s, _pkt_time)                           \
  do {                                                                       \
    if (tx_ancillary_test_frame_active(_s) &&                                \
        (_s)->test.pattern == ST40_TX_TEST_PACED && (_s)->test.paced_gap_ns) \
      (_pkt_time) = (_s)->test.paced_gap_ns;                                 \
  } while (0)

/**
 * Clear per-frame test flags at the end of a frame.
 */
#define TX_ANC_TEST_FRAME_DONE(_s)    \
  do {                                \
    (_s)->test_frame_active = false;  \
    (_s)->test_seq_gap_fired = false; \
  } while (0)

/**
 * Initialise test fields from ops at session create time.
 */
#define TX_ANC_TEST_INIT(_s, _ops)                                            \
  do {                                                                        \
    (_s)->test = (_ops)->test;                                                \
    if ((_s)->test.pattern != ST40_TX_TEST_NONE && !(_s)->test.frame_count)   \
      (_s)->test.frame_count = 1;                                             \
    if ((_s)->test.pattern == ST40_TX_TEST_SEQ_GAP && (_ops)->num_port > 1 && \
        (_s)->test.frame_count < ST40_SEQ_GAP_SCHEDULE_LEN)                   \
      (_s)->test.frame_count = ST40_SEQ_GAP_SCHEDULE_LEN;                     \
    (_s)->test_frames_left = (_s)->test.frame_count;                          \
    (_s)->test_frame_active = false;                                          \
    (_s)->test_seq_gap_fired = false;                                         \
    (_s)->test_seq_gap_target_port = MTL_SESSION_PORT_P;                      \
    (_s)->test_seq_gap_remaining = 0;                                         \
    (_s)->test_seq_gap_size = 0;                                              \
    (_s)->test_seq_gap_plan_idx = 0;                                          \
    if ((_s)->test.pattern != ST40_TX_TEST_NONE) (_s)->split_payload = true;  \
  } while (0)

/* ------------------------------------------------------------------ */
#else /* !MTL_SIMULATE_PACKET_DROPS */
/* ======================== RELEASE BUILD =========================== */

static inline bool tx_ancillary_test_frame_active(
    struct st_tx_ancillary_session_impl* s __rte_unused) {
  return false;
}

#define TX_ANC_TEST_SEQ_STEP(_s, _step) \
  do {                                  \
  } while (0)
#define TX_ANC_TEST_CORRUPT_PARITY(_s, _buf, _udw_size) \
  do {                                                  \
  } while (0)
#define TX_ANC_TEST_SEQ_GAP_PLAN(_s) \
  do {                               \
  } while (0)
#define TX_ANC_TEST_RESET_STATE(_s) \
  do {                              \
  } while (0)
#define TX_ANC_TEST_NO_MARKER(_s) false
#define TX_ANC_TEST_CLAMP_ANC_IDX(_s, _idx, _cnt) \
  do {                                            \
  } while (0)
#define TX_ANC_TEST_ACTIVATE_FRAME(_s) \
  do {                                 \
  } while (0)
#define TX_ANC_TEST_DROP_PKT(_s, _s_port, _pkt) false
#define TX_ANC_TEST_PACING_OVERRIDE(_s, _pkt_time) \
  do {                                             \
  } while (0)
#define TX_ANC_TEST_FRAME_DONE(_s) \
  do {                             \
  } while (0)
#define TX_ANC_TEST_INIT(_s, _ops) \
  do {                             \
  } while (0)

#endif /* MTL_SIMULATE_PACKET_DROPS */
/* ------------------------------------------------------------------ */

#endif /* _ST_TX_ANCILLARY_TEST_H */
