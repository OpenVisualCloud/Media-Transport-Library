/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _UT_MTL_SESSION_HARNESS_H_
#define _UT_MTL_SESSION_HARNESS_H_

#include "experimental/mtl_session.h"
#include "st30_pipeline_api.h"
#include "st40_pipeline_api.h"
#include "st_pipeline_api.h"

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
  int drop;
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
/* The monotonic clock of the layer makes a jump, so that no test waits. */
void ut_session_skip(uint64_t ns);
/* A receiver at a unicast address answers after ms. < 0: there is no way to it. */
void ut_session_set_arp(int ms);
/* The netmask of port 0: so many bytes. ut_session_mt() sets both to 0. */
void ut_session_set_mask(uint8_t bytes, const char* gateway);
int ut_session_arps(void); /* the questions since then */
void ut_session_set_link(int port, bool up);
/* The admin thread looks at all sessions, now or after this time. */
void ut_session_watch(void);
/* All ports are kernel sockets. */
void ut_session_set_kernel(bool on);
/* The next wait for a receiver has no answer until its session is freed. */
void ut_session_block_arp(void);
bool ut_session_arp_waits(void);
void ut_session_look_after(uint64_t ns);
/* This process is a child of fork(), or no more. */
void ut_session_fork(bool child);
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
/* ST_EVENT_RECOVERY_ERROR: it goes on. */
void ut_pipe_recovered(void);
/* The same, inside the next create. */
void ut_pipe_fatal_in_create(void);
/* The frame that the pipeline has at this place, as its own struct. */
void* ut_pipe_frame(int i);
int ut_pipe_count(void);
/* RX: these two frames, which the program does not have, get the memory of each other. */
void ut_pipe_swap_memory(int a, int b);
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
  uint64_t ready, no_buffer, incomplete, unseen, codec, lost;
  uint64_t no_room;
  uint32_t restarts;
  bool uncounted;
  bool hung[MTL_SESSION_PORT_MAX]; /* TX */
  struct mtl_leg_status leg[MTL_SESSION_PORT_MAX];
  uint64_t arrived[MTL_SESSION_PORT_MAX]; /* packets, also late ones */
};
void ut_pipe_set_numbers(const struct ut_pipe_numbers* n);
/* Runs in the middle of the next read of the numbers, after the pipeline gave its own, or
 * at the end of the next put, while the layer still waits for it. Once. */
void ut_pipe_on_status(void (*hook)(void* arg), void* arg);
void ut_pipe_on_put(void (*hook)(void* arg), void* arg);
/* Runs in the next get that finds nothing: the layer waits after it. Once. */
void ut_pipe_on_get(void (*hook)(void* arg), void* arg);
/* The next frees say that the pipeline is busy. */
void ut_pipe_fail_free(int times);
/* RX: what the pipeline notes for the frame at this place, and what it knows. */
struct ut_pipe_arrival {
  uint64_t missing;
  uint32_t pkts_missing;
  bool new_start;
};
void ut_pipe_set_arrival(int i, const struct ut_pipe_arrival* a);
struct ut_pipe_news_of {
  uint32_t clock, mul, den, samples;
};
struct ut_pipe_news_of ut_pipe_news(void);
/* Frames that the layer did not give to the program, and samples or frames in them. */
uint64_t ut_pipe_hidden(void);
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
