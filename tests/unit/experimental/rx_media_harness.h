/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* st_media_status.c with a clock of the test: frames come at any time. */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A new stream. samples: of an audio frame, else 0. mul 0: ANC without fps. */
void ut_media_start(uint32_t clock, uint32_t mul, uint32_t den, uint32_t samples);

struct ut_media_frame {
  uint64_t at;    /* ns since the start: when it is ready */
  uint32_t rtp;   /* RTP timestamp */
  uint64_t known; /* frames that the session counted as lost until now */
  uint64_t no_room;
};
struct ut_media_result {
  uint64_t missing;
  bool new_start;
};
struct ut_media_result ut_media_take(struct ut_media_frame f);
/* The program does not get it. */
void ut_media_drop(struct ut_media_result* f);
void ut_media_give(struct ut_media_result* f);

/* A packet comes on this leg. bits: of its number. samples: of audio, else 0. Returns
 * enum st_rx_media_jump. */
int ut_media_packet(int leg, uint32_t seq, int bits, uint32_t rtp, uint32_t samples);
void ut_media_now(uint64_t ns); /* for the next packets, as .at of a frame */
int ut_media_last_packet(int leg, uint32_t seq, int bits, uint32_t rtp); /* marker */
/* Video: each frame has as many packets. */
void ut_media_same_pkts(void);
uint64_t ut_media_unseen_pkts(void);
uint64_t ut_media_unseen(void);
uint64_t ut_media_no_buffer(void);
uint32_t ut_media_restarts(void);

#ifdef __cplusplus
}
#endif
