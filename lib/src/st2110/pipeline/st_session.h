/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* What the parts of mtl_session.h share: st_session_config.c reads the configuration,
 * st_session.c has the calls for sessions and frames, st_session_check.c the watcher. */

#ifndef _ST_LIB_SESSION_HEAD_H_
#define _ST_LIB_SESSION_HEAD_H_

#include "../../mt_futex.h"
#include "../../mt_log.h"
#include "../../mt_main.h"
#include "experimental/mtl_session.h"
#include "st_media_status.h"
#include "st_media_time.h"

#define SESSION_BAD(...) mt_set_last_error(-EINVAL, __VA_ARGS__)

#define SESSION_IP_LEN (16)
/* No struct of this API gets so large: the program gave something else. */
#define SESSION_SIZE_MAX (4096)
/* The structs of the first release: programs that were built with them stay valid. */
#define SESSION_CONFIG_SIZE_MIN (304)
#define SESSION_STATUS_SIZE_MIN (576)
#define SESSION_INFO_SIZE_MIN (224)
_Static_assert(sizeof(struct mtl_session_config) >= SESSION_CONFIG_SIZE_MIN, "shrunk");
_Static_assert(sizeof(struct mtl_session_status) >= SESSION_STATUS_SIZE_MIN, "shrunk");
_Static_assert(sizeof(struct mtl_session_info) >= SESSION_INFO_SIZE_MIN, "shrunk");
/* bits of enum mtl_problem */
#define SESSION_PROBLEMS (10)

/* ---- the configuration ---- */

/* As the program gave it, with all defaults. Its text is never NULL, and is below. */
struct st_session_config {
  struct mtl_session_config c;
  char ip[MTL_SESSION_PORT_MAX][SESSION_IP_LEN];
  char source_ip[MTL_SESSION_PORT_MAX][SESSION_IP_LEN];
  char port[MTL_SESSION_PORT_MAX][MTL_PORT_MAX_LEN];
  char name[ST_MAX_NAME_LEN];
};

static inline int st_session_num_leg(const struct mtl_session_config* c) {
  return c->leg[MTL_SESSION_PORT_R].ip[0] ? 2 : 1;
}

/* Copy what the program gave into s, fill in the defaults, and check all. */
int st_session_read_config(struct mtl_main_impl* impl,
                           const struct mtl_session_config* config,
                           struct st_session_config* s);
void st_session_copy_config(struct st_session_config* to,
                            const struct st_session_config* from);
/* After a create that failed. -ENOTSUP: MTL does not convert between these formats, and
 * no plugin did it. */
int st_session_check_conversion(const struct mtl_session_config* c);
/* The first field that mtl_session_update() cannot change, or NULL. */
const char* st_session_fixed_field(const struct mtl_session_config* a,
                                   const struct mtl_session_config* b);
bool st_session_same_legs(const struct mtl_session_config* a,
                          const struct mtl_session_config* b);
/* mtl_frame.buffer_size of all frames */
size_t st_session_buffer_size(const struct mtl_session_config* c);
/* The names of the old API. ST_FPS_MAX: there is no such rate. */
enum st_fps st_session_fps(struct mtl_rate rate);
enum st30_fmt st_session_audio_fmt(const struct mtl_session_audio* a);
enum st30_sampling st_session_sampling(const struct mtl_session_audio* a);
enum st30_ptime st_session_ptime(const struct mtl_session_audio* a);

/* ---- a session ---- */

enum session_frame_state {
  SESSION_FRAME_FREE = 0,
  SESSION_FRAME_FILLED, /* an acquire works on it */
  SESSION_FRAME_YOURS,
  SESSION_FRAME_SUBMITTED, /* and still yours */
};

/* mtl_frame.opaque, by the memory of the frame: a receiver gives the same memory each
 * time in another frame of the pipeline. */
struct session_opaque {
  _Atomic(void*) memory;
  void* opaque;
};

/* What a program gets. There are more of these than of the pipeline, and they go round:
 * a second release finds a free one, and not that of another thread. */
struct session_frame {
  struct mtl_frame frame; /* first: a mtl_frame is its session_frame */
  struct mtl_session_impl* session;
  void* pipe_frame;
  void** opaque; /* in session_impl.opaques */
  _Atomic uint32_t state;
};

/* What differs between the pipelines. */
struct session_ops {
  void* (*create)(struct mtl_session_impl* s);
  void* (*get)(void* pipe);
  int (*put)(void* pipe, void* pipe_frame);
  int (*abort)(void* pipe, void* pipe_frame);
  int (*free)(void* pipe);
  int (*update)(void* pipe, const struct mtl_session_config* c);
  /* from the frame of the pipeline to that of the program */
  void (*fill)(struct mtl_session_impl* s, void* pipe_frame, struct mtl_frame* f);
  void (*status)(void* pipe, struct st_media_status* m);
  /* TX: and back, at the submit */
  int (*check)(const struct mtl_session_impl* s, const struct mtl_frame* f);
  void (*apply)(const struct mtl_session_impl* s, void* pipe_frame,
                const struct mtl_frame* f);             /* optional */
  struct st_tx_media_frame* (*media)(void* pipe_frame); /* TX */
  /* TX, see stXXp_tx_drop_at_free() and stXXp_tx_idle() */
  int (*drop)(void* pipe);
  bool (*idle)(void* pipe);
  struct st_rx_media* (*news)(void* pipe); /* RX */
  struct st_rx_media_frame* (*arrival)(void* pipe_frame);
  /* RX, optional: a damaged frame that the pipeline does not hold back by itself */
  enum mtl_cause (*damage)(const void* pipe_frame);
};

/* RX: numbers that only show that something happens. */
struct st_session_moves {
  uint64_t arrived[MTL_SESSION_PORT_MAX];
  uint64_t no_room;                /* the program holds all frames */
  bool hung[MTL_SESSION_PORT_MAX]; /* TX: see st_media_status.h */
};

/* What the last look found. Only bits is read without the lock. */
struct session_watch {
  pthread_mutex_t lock; /* also of the addresses in cfg, for a short time */
  uint64_t start;       /* of the create or the last update, monotonic */
  uint64_t looked;      /* monotonic, and each look has its own */
  struct mtl_session_status last;
  struct st_session_moves moves;
  uint64_t moved[MTL_SESSION_PORT_MAX]; /* when it grew, monotonic */
  uint64_t event[SESSION_PROBLEMS];     /* the last one of each bit, monotonic */
  bool link_down[MTL_SESSION_PORT_MAX];
  bool hung[MTL_SESSION_PORT_MAX];
  uint32_t clock_notes;
  uint64_t clock_time; /* when they moved, monotonic */
  bool starves;        /* the last MTL_PROBLEM_LATE was by session_impl.starved */
  uint64_t frames;     /* all, and when they moved or no packets came, monotonic */
  uint64_t framed;
  uint64_t deaf;         /* the last MTL_PROBLEM_LOST was as packets make no frame for so
                            long. 0: it was not */
  int refused_leg;       /* of the last MTL_PROBLEM_REFUSED */
  _Atomic uint32_t bits; /* enum mtl_problem, but FAILED */
};

/* A bit of session_impl.life. The low bits below it count the calls that run. */
#define SESSION_LIFE_GONE (UINT64_C(1) << 31)
#define SESSION_LIFE_CLOSING (UINT64_C(1) << 30)
#define SESSION_LIFE_CALLS (SESSION_LIFE_CLOSING - 1)
#define SESSION_LIFE_GENERATION (UINT64_C(1) << 32)
/* a handle has the generation too, and stop needs an atomic without a lock */
_Static_assert(sizeof(void*) == 8, "mtl_session.h needs 64 bits");

/* Never given back to the system: a call with an old handle or frame must find that it is
 * gone, and no memory of somebody else. */
struct mtl_session_impl {
  MT_TAILQ_ENTRY(mtl_session_impl) next;
  uint32_t place; /* in the table of sessions */
  bool in_use;    /* from the start of the create to the end of the free */
  /* generation << 32, GONE, CLOSING, and the calls that run. One word, so that a call
   * comes in only while the session is that of its handle. */
  _Atomic uint64_t life;
  _Atomic int held;       /* frames that the program has */
  _Atomic bool stopped;   /* mtl_session_stop() */
  _Atomic uint32_t stops; /* how often: a resume can be faster than a thread that waits */
  _Atomic bool failed;
  struct mt_event event; /* moves for each frame, and for stop and failure */
  int wake_fd;           /* a duplicate, or -1 */

  mtl_handle mt;
  const struct session_ops* ops;
  void* pipe;
  struct st_session_config cfg;
  int num_leg;
  struct st_tx_media media; /* only its settings: the TX pipeline has the rest */
  /* RX: frames that were acquired. TX: that came back */
  _Atomic uint64_t frames_ended[MTL_CAUSE_SLOTS];
  _Atomic uint64_t frames_sent; /* TX: given to the pipeline, before frames_ended */
  _Atomic uint64_t taken;       /* TX: start of the frame that left last, or will */
  _Atomic uint64_t starved; /* since when acquire finds no frame, as the program holds all
                               of them, monotonic. 0: it does not */
  _Atomic uint32_t restarts;
  _Atomic bool closing;         /* its free runs: ends the waits of a call */
  _Atomic int64_t clock_off;    /* of the last frame: media time after the clock, ns */
  _Atomic uint32_t clock_notes; /* moves with each clock_off */
  pthread_mutex_t update_lock;
  struct session_watch watch;

  _Atomic uint32_t turn; /* the next of frames */
  uint32_t capacity;     /* of the pipeline, frames has SESSION_SPARE_FRAMES more */
  struct session_opaque* opaques; /* a hash table with 2 * capacity places */
  struct session_frame frames[];
};

static inline bool session_is_tx(const struct mtl_session_impl* s) {
  return s->cfg.c.dir == MTL_SESSION_TX;
}

/* A call begins, on the session of this handle. -EINVAL: it is gone. -ECANCELED: its free
 * runs. Both have a text. */
int st_session_enter(mtl_session_handle h, struct mtl_session_impl** s);
void st_session_leave(struct mtl_session_impl* s);
/* wake_fd: a new frame, or a problem that comes or goes. */
void st_session_poke(const struct mtl_session_impl* s);
/* All but text, time and what the watcher knows. */
void st_session_read_status(struct mtl_session_impl* s, struct mtl_session_status* t,
                            struct st_session_moves* moves);

/* A program that is newer than this MTL can have a larger struct, an older one a smaller
 * one. */
int st_session_check_size(size_t size, size_t least, size_t ours, const char* name);
/* What the program knows of ours, and 0 for the rest of its struct. */
void st_session_give(void* to, size_t size, const void* ours, size_t our_size);

/* Each 100 ms, from the admin thread, for errors and for wake_fd. */
void st_session_watch_all(struct mtl_main_impl* impl);
void st_session_watch_init(struct mtl_session_impl* s);
/* One sentence for the first problem, for errors. NULL: there is none. */
const char* st_session_reason(struct mtl_session_impl* s);
/* Calls visit for each session of impl that is there, and it stays there meanwhile. */
void st_session_for_each(struct mtl_main_impl* impl,
                         void (*visit)(struct mtl_session_impl* s));

/* How many sessions of mtl_session_create() mt has, and the name of one of them. */
int st_session_count(mtl_handle mt, char* name, size_t size);
/* -EBUSY, with its name: one is not freed. */
int st_session_check_none(mtl_handle mt);

/* A child of fork() has the memory of MTL, but not its threads. */
void st_session_watch_forks(void);
bool st_session_in_child(void); /* and sets the error */

#endif
