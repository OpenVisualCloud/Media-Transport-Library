/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _UT_MTL_SESSION_HARNESS_H_
#define _UT_MTL_SESSION_HARNESS_H_

#include "experimental/mtl_session.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UT_PIPE_FRAMES (20)
#define UT_PIPE_BYTES (64)

/* What the stub of a pipeline saw. */
struct ut_pipe_calls {
  int create;
  int get;
  int put;
  int abort;
  int free;
  int update;
  int wake;
  uint64_t max_block_ns;  /* the longest wait that the layer asked for */
  uint64_t last_block_ns; /* the last wait that it asked for */
  uint64_t block_ns;      /* of the last get that found nothing at first */
};

int st_session_count(mtl_handle mt, char* name, size_t size); /* of st_session.h */

/* MTL has a converter from the network to memory, and one from memory to the network. */
bool ut_session_converts(enum st_frame_fmt fmt, enum st20_fmt wire);
bool ut_session_converts_back(enum st_frame_fmt fmt, enum st20_fmt wire);
/* The frame that has the bytes of the network. */
enum st_frame_fmt ut_session_wire_frame_fmt(enum st20_fmt wire);

/* An instance with the ports 0000:af:01.0 and 0000:af:01.1, or only the first. */
mtl_handle ut_session_mt(int num_ports);
/* The number of DMA engines and the flags that mtl_init() got. ut_session_mt() sets both
 * to 0. */
void ut_session_set_dma(int num, uint64_t flags);
/* The time that mtl_ptp_read_time() would give. */
void ut_session_set_clock(uint64_t now);
/* A handle that is no instance. */
mtl_handle ut_session_not_mt(void);

void ut_pipe_reset(void);
const struct ut_pipe_calls* ut_pipe_calls(void);
/* calls.get, while other threads wait */
int ut_pipe_gets(void);
/* The next create fails and writes this to the log. */
void ut_pipe_fail_create(const char* log_line);
/* The next updates fail, so many times. */
void ut_pipe_fail_update(int ret, int times);
/* TX: frames that were put are back. RX: frames have arrived. At most count. */
int ut_pipe_done(int count);
/* TX: a put frame is back at once. RX: its buffer has the next frame at once. */
void ut_pipe_auto_done(bool on);
/* The pipeline reports ST_EVENT_FATAL_ERROR. */
void ut_pipe_fatal(void);
/* The same, inside the next create. */
void ut_pipe_fatal_in_create(void);
/* The frame that the pipeline has at this place, as its own struct. */
void* ut_pipe_frame(int i);
/* What the pipeline got: the settings of the session, and the last submit of frame i. */
struct ut_pipe_media {
  bool on;
  bool any;
  uint32_t delay_slots;
  uint32_t frame_samples;
  uint64_t delay_ns;
  uint64_t time;
  uint64_t index;
};
struct ut_pipe_media ut_pipe_media_of(int i);
/* What became of frame i. */
void ut_pipe_result(int i, enum mtl_cause cause, int64_t margin_ns);
/* The numbers that the pipeline gives for the status. */
struct ut_pipe_numbers {
  uint64_t ready, no_buffer, incomplete, codec, pkts_no_buffer, unrecovered;
  struct mtl_leg_status leg[MTL_SESSION_PORT_MAX];
};
void ut_pipe_set_numbers(const struct ut_pipe_numbers* n);
/* Runs in the middle of the next read of the numbers, after the pipeline gave its own, or
 * at the end of the next put, while the layer still waits for it. Once. */
void ut_pipe_on_status(void (*hook)(void* arg), void* arg);
void ut_pipe_on_put(void (*hook)(void* arg), void* arg);
/* Runs in the next get that finds nothing, before it waits, or as soon as a wake can
 * reach it, or in the next wake. Once. */
void ut_pipe_on_get(void (*hook)(void* arg), void* arg);
void ut_pipe_on_wait(void (*hook)(void* arg), void* arg);
void ut_pipe_on_wake(void (*hook)(void* arg), void* arg);
/* How many threads wait. */
int ut_pipe_waiters(void);
/* The next put fails. */
void ut_pipe_fail_put(void);
const struct st_tx_dest_info* ut_pipe_dest(void);
const struct st_rx_source_info* ut_pipe_source(void);

/* The parameters of the last create. */
const struct st20p_tx_ops* ut_pipe_st20p_tx_ops(void);
const struct st20p_rx_ops* ut_pipe_st20p_rx_ops(void);
const struct st22p_tx_ops* ut_pipe_st22p_tx_ops(void);
const struct st22p_rx_ops* ut_pipe_st22p_rx_ops(void);
const struct st30p_tx_ops* ut_pipe_st30p_tx_ops(void);
const struct st30p_rx_ops* ut_pipe_st30p_rx_ops(void);
const struct st40p_tx_ops* ut_pipe_st40p_tx_ops(void);
const struct st40p_rx_ops* ut_pipe_st40p_rx_ops(void);

#ifdef __cplusplus
}
#endif

#endif
