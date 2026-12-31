/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Joins a st*p TX pipeline to the TX session it would create: the pipeline's real
 * create_transport() gives the transport ops, the session takes its flags and callbacks
 * from them. Both share the clock of the session harness, where TSC equals TAI.
 * Covered: st*p_tx_put_frame() to the packets the session hands to its transmitter.
 */
#ifndef _MEDIA_TIME_HARNESS_H_
#define _MEDIA_TIME_HARNESS_H_

#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st22p_tx_harness.h"
#include "pipeline/st30p_tx_harness.h"
#include "pipeline/st40p_tx_harness.h"
#include "session/st20_tx_harness.h"
#include "session/st30_tx_harness.h"
#include "session/st40_tx_harness.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { UT_APP_FRAMES = 4 };

struct ut_app_pkt {
  uint32_t rtp; /* host order, read from the packet bytes */
  uint64_t tsc; /* when the transmitter has to send it */
  int field;    /* ANC: the F bits */
};

/* Runs the real create_transport() of the pipeline, whose st*_tx_create() makes the
 * session in session, a ut_tx*_ctx (its first member is the struct mtl_main_impl).
 * Returns its result. pkts per frame, 1 for st22p and st40p. media: as mtl_session.h
 * creates it. false: as it did before it had a media time. */
int ut20p_tx_app_open(ut20p_tx_ctx* ctx, void* session, bool media, uint64_t delay_ns,
                      enum st_fps fps, bool interlaced, int pkts);
int ut22p_tx_app_open(ut22p_tx_ctx* ctx, void* session, bool media, uint64_t delay_ns,
                      enum st_fps fps, bool interlaced, int pkts);
int ut40p_tx_app_open(ut40p_tx_ctx* ctx, void* session, bool media, uint64_t delay_ns,
                      enum st_fps fps, bool interlaced, int pkts);
int ut30p_tx_app_open(ut30p_tx_ctx* ctx, void* session, bool media, uint64_t delay_ns,
                      enum st30_sampling sampling, enum st30_ptime ptime, int pkts);
/* What mtl_frame_submit() does before the put, and what mtl_frame_acquire() reads. */
struct ut_app_result {
  bool news;
  int cause; /* enum mtl_cause */
  uint64_t index;
  int64_t margin_ns;
  uint64_t start; /* internal: when the first packet should leave */
};
void ut20p_tx_app_submit(ut20p_tx_ctx* ctx, void* frame, uint64_t media_time);
void ut20p_tx_app_result(ut20p_tx_ctx* ctx, int idx, struct ut_app_result* r);
void ut22p_tx_app_submit(ut22p_tx_ctx* ctx, void* frame, uint64_t media_time);
void ut22p_tx_app_result(ut22p_tx_ctx* ctx, int idx, struct ut_app_result* r);
void ut30p_tx_app_submit(ut30p_tx_ctx* ctx, void* frame, uint64_t media_time);
void ut30p_tx_app_result(ut30p_tx_ctx* ctx, int idx, struct ut_app_result* r);
void ut40p_tx_app_submit(ut40p_tx_ctx* ctx, void* frame, uint64_t media_time);
void ut40p_tx_app_result(ut40p_tx_ctx* ctx, int idx, struct ut_app_result* r);

/* After the open: the frames go through a converter. MTL has it for itself, or it is a
 * plugin. The one of MTL takes until TAI until. */
void ut20p_tx_app_converter(ut20p_tx_ctx* ctx, bool plugin, uint64_t until);
/* The plugin converts one frame. */
int ut20p_tx_app_convert(ut20p_tx_ctx* ctx, int result);

/* the st*_tx_create() of the harness sessions, for the pipeline harnesses */
st20_tx_handle ut_txv_app_create_st20(void* session, struct st20_tx_ops* ops, int pkts);
st22_tx_handle ut_txv_app_create_st22(void* session, struct st22_tx_ops* ops, int pkts);
st30_tx_handle ut_txa30_app_create(void* session, struct st30_tx_ops* ops, int pkts);
st40_tx_handle ut_txa_app_create(void* session, struct st40_tx_ops* ops, int pkts);

void ut_txv_app_teardown(ut_txv_ctx* ctx);
/* visits builder passes at TAI now, then takes what they built */
int ut_txv_app_run(ut_txv_ctx* ctx, uint64_t now, int visits, struct ut_app_pkt* pkts,
                   int max);

void ut_txa30_app_teardown(ut_txa30_ctx* ctx);
int ut_txa30_app_run(ut_txa30_ctx* ctx, uint64_t now, int visits, struct ut_app_pkt* pkts,
                     int max);

void ut_txa_app_teardown(ut_txa_ctx* ctx);
int ut_txa_app_run(ut_txa_ctx* ctx, uint64_t now, int visits, struct ut_app_pkt* pkts,
                   int max);

#ifdef __cplusplus
}
#endif
#endif
