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
  enum mtl_session_media media;
  /* from JSON to s->cfg, all but the legs. -ENOTSUP: refused */
  int (*config)(struct st_app_session* s, st_json_context_t* json);
  void (*fill)(struct st_app_session* s, struct mtl_frame* f); /* TX */
  void (*take)(struct st_app_session* s, struct mtl_frame* f); /* RX */
  /* the end of the result line, NULL: " frame received" */
  void (*result)(const struct st_app_session* s, char* text, size_t size);
};

struct st_app_session {
  struct st_app_context* ctx;
  const struct st_app_session_type* type;
  st_json_session_base_t* base;
  int idx; /* of its type and direction */
  char name[32];
  struct mtl_session_config cfg;
  char ip[MTL_SESSION_PORT_MAX][INET_ADDRSTRLEN];
  char source_ip[MTL_SESSION_PORT_MAX][INET_ADDRSTRLEN];
  mtl_session_handle handle;
  struct mtl_session_info info;
  double fps;   /* of the frames */
  bool any_fps; /* RX: any of enum st_fps is right */

  pthread_t thread;
  bool running;
  atomic_bool done; /* the thread has ended, and what follows is valid */
  int problems;     /* of the whole run, with status */
  struct mtl_session_status status;
  bool failed;
  bool off_rate;   /* because of its rate */
  char error[256]; /* why */

  bool auto_stop;
  bool file_sent;    /* TX: this is the end */
  bool silent;       /* RX: no more frames came */
  uint64_t first_ns; /* the rate counts from here. RX: the first frame */
  uint64_t last_ns;  /* RX: the last frame */
  uint64_t end_ns;   /* TX: the last submit is over. RX: the program wants to stop */

  /* TX */
  const char* source_url;
  uint8_t* source;
  size_t source_size;
  bool source_on_heap;
  bool source_any_size; /* not at least one frame */
  size_t frame_size;
  uint64_t frames;     /* given to the session */
  bool media_time;     /* the frames have one */
  bool drop_when_late; /* late frames are no error */
  uint64_t first;      /* the number of the first frame since 1970, of audio: sample */
  size_t anc_offset;   /* of the next ANC data in the source */

  /* RX */
  const char* file_url;
  FILE* file;
  uint64_t file_size;
  uint64_t file_max;  /* 0: no limit */
  bool file_reserved; /* the file has space behind its end */
  bool file_full;

  bool show;
  struct st_display* display;

  bool measure_latency;
  atomic_int_fast64_t latency_us; /* negative: the media time is ahead */
  atomic_uint_fast64_t latency_frames;
  struct mtl_session_status last; /* of the statistics */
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

static inline struct mtl_rate st_app_session_rate(enum st_fps fps) {
  return mtl_rate_nearest(st_frame_rate(fps));
}

static inline bool st_app_session_is_tx(const struct st_app_session* s) {
  return s->cfg.dir == MTL_SESSION_TX;
}

/* TX: the next frame of the file */
void st_app_session_read_file(struct st_app_session* s, struct mtl_frame* f);
/* RX: an error in the content of a frame */
void st_app_session_bad_frame(struct st_app_session* s, const char* why);
/* RX: append the frame to the file */
void st_app_session_write_file(struct st_app_session* s, struct mtl_frame* f);

/* For main(), in this order. Before mtl_init(): */
int st_app_sessions_config(struct st_app_context* ctx);
int st_app_sessions_create(struct st_app_context* ctx);
/* after mtl_start() */
int st_app_sessions_start(struct st_app_context* ctx);
bool st_app_sessions_all_done(struct st_app_context* ctx);
void st_app_sessions_stat(struct st_app_context* ctx);
/* Stops them and prints the results. While MTL runs, so that the last frames leave.
 * -EIO: one has failed. -ERANGE: only the rate is wrong */
int st_app_sessions_finish(struct st_app_context* ctx);
/* After it ctx->sessions is still there: the statistics can come until mtl_uninit() */
void st_app_sessions_free(struct st_app_context* ctx);

#endif
