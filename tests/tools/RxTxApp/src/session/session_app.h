/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* The sessions of the JSON file on mtl_session.h, for --session_api. */

#include <inttypes.h>
#include <mtl/experimental/mtl_session.h>
#include <stdatomic.h>
#include <sys/stat.h>

#include "../app_base.h"
#include "../log.h"

#ifndef _ST_APP_SESSION_HEAD_H_
#define _ST_APP_SESSION_HEAD_H_

struct st_app_session;

/* What differs between the JSON groups. */
struct st_app_session_type {
  const char* name; /* in JSON and in the log */
  /* from JSON to s->cfg, all but the legs. -ENOTSUP: refused */
  int (*config)(struct st_app_session* s, st_json_context_t* json);
  void (*fill)(struct st_app_session* s, struct mtl_frame* f); /* TX */
  void (*take)(struct st_app_session* s, struct mtl_frame* f); /* RX */
  /* the end of the result line, NULL: " frame received" */
  void (*result)(const struct st_app_session* s, const struct mtl_session_status* t,
                 char* text, size_t size);
};

struct st_app_session {
  struct st_app_context* ctx;
  const struct st_app_session_type* type;
  st_json_session_base_t* base;
  int idx; /* of its type and direction */
  char name[32];
  struct mtl_session_config cfg;
  mtl_session_handle handle;
  enum st_fps fps;   /* of the media time, not of audio */
  double expect_fps; /* 0: any of enum st_fps */

  pthread_t thread;
  bool running;
  atomic_bool stop;
  atomic_bool done; /* --auto_stop: the file is sent, or no more frames come */
  bool auto_stop;
  bool failed;       /* the session, or the content of a frame */
  uint64_t first_ns; /* RX: the first and the last frame */
  uint64_t last_ns;
  uint64_t end_ns;

  /* TX */
  const char* source_url;
  uint8_t* source;
  size_t source_size;
  bool source_on_heap;
  bool source_any_size; /* not at least one frame */
  size_t frame_size;
  uint64_t frames;      /* given to the session */
  bool media_time;      /* the frames have one */
  bool drop_when_late;  /* late frames are no error */
  uint64_t first;       /* the number of the first frame since 1970, of audio: sample */
  uint32_t sample_rate; /* audio */
  size_t anc_offset;    /* of the next ANC data in the source */

  /* RX */
  const char* file_url;
  FILE* file;
  uint64_t file_size;
  uint64_t file_max;  /* 0: no limit */
  bool file_reserved; /* the file has space behind its end */
  bool file_full;
  uint32_t lost_frames;    /* ANC: with a gap in the packets */
  uint32_t invalid_frames; /* ANC: wrong data, or no end */

  bool show;
  struct st_display* display;

  bool measure_latency;
  atomic_int_fast64_t latency_us; /* negative: the media time is ahead */
  atomic_uint_fast64_t latency_frames;
  struct mtl_session_status last; /* of the I/O statistics */
};

extern const struct st_app_session_type st_app_session_st20p;
extern const struct st_app_session_type st_app_session_st22p;
extern const struct st_app_session_type st_app_session_st30p;
extern const struct st_app_session_type st_app_session_st40p;
extern const struct st_app_session_type st_app_session_ancillary;

/* An option that mtl_session.h cannot do */
struct st_app_refusal {
  bool set;
  const char* option;
  const char* why;
};
/* -ENOTSUP and a message for the first one that is set */
int st_app_session_refuse(const char* who, const struct st_app_refusal* list,
                          size_t count);

static inline bool st_app_session_is_tx(const struct st_app_session* s) {
  return s->cfg.dir == MTL_SESSION_TX;
}

/* TX: the next frame of the file */
void st_app_session_read_file(struct st_app_session* s, struct mtl_frame* f);
/* RX: append the frame to the file */
void st_app_session_write_file(struct st_app_session* s, struct mtl_frame* f);

/* For main(), in this order. Before mtl_init(): */
int st_app_sessions_config(struct st_app_context* ctx);
int st_app_sessions_create(struct st_app_context* ctx);
/* after mtl_start() */
int st_app_sessions_start(struct st_app_context* ctx);
bool st_app_sessions_all_done(struct st_app_context* ctx);
void st_app_sessions_stat(struct st_app_context* ctx);
void st_app_sessions_stop(struct st_app_context* ctx);
int st_app_sessions_result(struct st_app_context* ctx);
void st_app_sessions_free(struct st_app_context* ctx);

#endif
