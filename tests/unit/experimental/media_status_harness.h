/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The numbers that each pipeline takes out of its session for mtl_session_check().
 * Each harness of a pipeline puts a session with known counters below it, all different,
 * and calls the real st*p_*_media_status().
 */
#ifndef _MEDIA_STATUS_HARNESS_H_
#define _MEDIA_STATUS_HARNESS_H_

#include "experimental/mtl_session_harness.h"
#include "pipeline/st20p_harness.h"
#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st22p_harness.h"
#include "pipeline/st22p_tx_harness.h"
#include "pipeline/st30p_harness.h"
#include "pipeline/st30p_tx_harness.h"
#include "pipeline/st40p_harness.h"
#include "pipeline/st40p_tx_harness.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The counters of the session. Leg i has i more. */
enum {
  UT_NUM_PKTS = 100,
  UT_NUM_BYTES = 200,
  UT_NUM_MISSING = 300,
  UT_NUM_ALL_MISSING = 400, /* of all legs, for the statistics only */
  UT_NUM_UNRECOVERED = 500,
  UT_NUM_NO_FRAME = 600, /* no free frame in the session */
  UT_NUM_INCOMPLETE = 700,
  UT_NUM_ERRORS = 60, /* with those that do not fit */
  UT_NUM_MISFITS = 50,
  UT_NUM_BUILT = 80, /* packets of an audio sender, without padding */
  UT_NUM_PKT_SIZE = 10,
};

/* special: video has a second core for the packets, audio paces by rate limit */
void ut20p_media_numbers(ut20p_ctx* ctx, bool special, struct ut_pipe_numbers* n);
void ut22p_media_numbers(ut22p_ctx* ctx, bool special, struct ut_pipe_numbers* n);
void ut30p_media_numbers(ut30p_ctx* ctx, bool special, struct ut_pipe_numbers* n);
void ut40p_media_numbers(ut40p_ctx* ctx, bool special, struct ut_pipe_numbers* n);
void ut20p_tx_media_numbers(ut20p_tx_ctx* ctx, bool special, struct ut_pipe_numbers* n);
void ut22p_tx_media_numbers(ut22p_tx_ctx* ctx, bool special, struct ut_pipe_numbers* n);
void ut30p_tx_media_numbers(ut30p_tx_ctx* ctx, bool special, struct ut_pipe_numbers* n);
void ut40p_tx_media_numbers(ut40p_tx_ctx* ctx, bool special, struct ut_pipe_numbers* n);

/* The plugin gives the only frame that it can have back with this result. */
int ut22p_decode(ut22p_ctx* ctx, int result);
int ut22p_tx_encode(ut22p_tx_ctx* ctx, int result);
/* Counts the results of the frames, as for a session of mtl_session.h. */
void ut20p_tx_count_ends(ut20p_tx_ctx* ctx);
void ut22p_tx_count_ends(ut22p_tx_ctx* ctx);
uint64_t ut20p_tx_ended(const ut20p_tx_ctx* ctx, enum mtl_cause cause);
uint64_t ut22p_tx_ended(const ut22p_tx_ctx* ctx, enum mtl_cause cause);

#ifdef __cplusplus
}
#else

static inline void ut_numbers_rx(struct st_rx_user_stats* s) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    s->port[i].packets = UT_NUM_PKTS + i;
    s->port[i].bytes = UT_NUM_BYTES + i;
    s->port[i].lost_packets = UT_NUM_MISSING + i;
    s->port[i].err_packets = UT_NUM_ERRORS + i;
  }
  s->stat_lost_packets = UT_NUM_ALL_MISSING;
  s->stat_pkts_unrecovered = UT_NUM_UNRECOVERED;
}

static inline void ut_numbers_misfits(uint64_t* misfits) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) misfits[i] = UT_NUM_MISFITS + i;
}

static inline void ut_numbers_tx(struct st_tx_user_stats* s) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    s->port[i].packets = UT_NUM_PKTS + i;
    s->port[i].bytes = UT_NUM_BYTES + i;
  }
}

static inline void ut_numbers_out(const struct st_media_status* m,
                                  struct ut_pipe_numbers* n) {
  *n = (struct ut_pipe_numbers){.ready = m->frames_ready,
                                .no_buffer = m->frames_no_buffer,
                                .incomplete = m->frames_incomplete,
                                .unseen = m->frames_unseen,
                                .codec = m->frames_codec,
                                .lost = m->pkts_lost,
                                .uncounted = m->uncounted,
                                .no_room = m->no_room,
                                .leg = {m->leg[0], m->leg[1]}};
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) n->arrived[i] = m->arrived[i];
}

/* fill: sets the counters of the session s, see special above */
#define UT_MEDIA_NUMBERS(name, ctx_type, pipe_status, handle_type, session_type, fill) \
  void name(ctx_type* ctx, bool special, struct ut_pipe_numbers* n) {                  \
    static handle_type handle;                                                         \
    static session_type session;                                                       \
    session_type* s = &session;                                                        \
    struct st_media_status m;                                                          \
    memset(s, 0, sizeof(*s));                                                          \
    (void)special;                                                                     \
    fill;                                                                              \
    handle.impl = s;                                                                   \
    void* old = ctx->pipeline.transport;                                               \
    ctx->pipeline.transport = (void*)&handle;                                          \
    memset(&m, 0, sizeof(m)); /* what is not for this direction */                     \
    pipe_status(&ctx->pipeline, &m);                                                   \
    ctx->pipeline.transport = old;                                                     \
    ut_numbers_out(&m, n);                                                             \
  }

#endif
#endif
