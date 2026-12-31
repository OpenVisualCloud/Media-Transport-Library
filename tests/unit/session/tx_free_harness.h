/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef TESTS_UNIT_SESSION_TX_FREE_HARNESS_H
#define TESTS_UNIT_SESSION_TX_FREE_HARNESS_H

/*
 * C API that frees a TX session of each medium while pkts of its last frame are not at
 * the port yet. A thread plays the session's tasklet.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum ut_tx_medium { UT_TX_ST20, UT_TX_ST22, UT_TX_ST30, UT_TX_ST40 };

/* what the session still has when its free starts */
enum ut_tx_left {
  UT_TX_LEFT_NONE,
  UT_TX_LEFT_BUILD,    /* a frame with pkts to build */
  UT_TX_LEFT_INFLIGHT, /* a pkt that the port refused */
  UT_TX_LEFT_RING,     /* a pkt between builder and transmitter, not ST40 */
  UT_TX_LEFT_PACED,    /* a pkt that waits for its time in the transmitter, not ST40 */
  UT_TX_LEFT_PACED2,   /* the same in the second list of the video transmitter */
  UT_TX_LEFT_RTP,      /* a pkt that the app gave to an RTP level session */
  UT_TX_LEFT_RTP_NONE, /* no pkt of an RTP level video session, always in a frame */
  UT_TX_LEFT_SLICE,    /* a slice frame, ST20: the last visit found no new lines */
};

struct ut_tx_free_case {
  enum ut_tx_medium medium;
  enum ut_tx_left left;
  int sent_after_ms;     /* when the tasklet sends what is left, from the free on, or 0 */
  bool lines_never_come; /* then the tasklet finds no new lines (slice) and sends nothing
                          */
  int stop_after_ms;     /* when mtl_stop() runs, or 0 */
  int frame_ms;          /* the time of a frame */
  bool not_started;      /* mtl_start() was not called */
  bool dead;             /* the queue of the session is lost, not ST40 */
  bool own_thread;       /* the free is first called on the scheduler's thread */
  bool pipeline;         /* the app has a pipeline session on top of the session */
  int waiting;           /* frames of the pipeline that the session did not take yet */
  int taken_each_ms;     /* the session takes one of them each time, or 0 for never */
  bool aborts;           /* stop_after_ms is for mtl_abort() */
  bool drops_all;        /* the limit of the session is already over */
  /* the next four give the session a frame, and a callback reads the handle: */
  bool app_calls_back; /* each ms until the session is gone */
  bool app_polls;      /* after a thread of the app polled until a call failed */
  bool call_runs;      /* before a call that runs until the free waits for it */
  bool foreign_thread; /* a thread that is not the session's scheduler sends the pkt, as
                          one that uses the same shared queue may; ST20 and ST22 */
  bool migrates; /* the admin moves the session to another scheduler while the free waits,
                    ST20 and ST22; that one's tasklet sends what is left */
};

struct ut_tx_free_result {
  bool idle;          /* pipeline: what idle() said before the free */
  int dropped;        /* pipeline, drops_all: what drop() said */
  int callbacks;      /* callbacks of the app during the free, see app_calls_back */
  int bad_reads;      /* calls of a callback that failed */
  int frames_done;    /* notify_frame_done calls, ST20 and ST22 */
  bool poll_refused;  /* the free refused the polling thread while it waited */
  bool frames_kept;   /* the free kept the frames while the call still ran */
  int put_ret;        /* of the app's put_mbuf during the free, RTP level */
  int own_thread_ret; /* of the free on the scheduler's thread; after a 0 no other runs */
  int ret;
  uint64_t free_ms;
  int not_taken; /* of the waiting frames */
  bool sent;     /* the tasklet sent what was left before the free took the session */
  int app_calls; /* get_next_frame calls of the app after the free started */
};

/* 0, -ENOMEM, or -EPROTO if this thread stays marked as one that runs callbacks. */
int ut_tx_free_with_pkts_left(const struct ut_tx_free_case* c,
                              struct ut_tx_free_result* result);

/* The same after the free of a session with two legs, of which the second never takes its
 * pkt; c->medium of both. */
int ut_tx_free_after_a_dead_leg(const struct ut_tx_free_case* c,
                                struct ut_tx_free_result* result);

/* An ST30 or ST40 session whose last pkt is in the ring that the sessions of a port
 * share when its free starts. */
struct ut_tx_free_shared_case {
  enum ut_tx_medium medium;
  bool kernel; /* a kernel socket: it frees a pkt when it takes it. Or a NIC: it frees
                  a pkt when it needs its descriptor for a later one */
  bool no_transmitter; /* no pkt leaves the ring, else one each 5 ms */
  bool refused;        /* the session also has a pkt that the port never takes */
  int nb_tx_desc;      /* the ring has room for 63 */
};

struct ut_tx_free_shared_result {
  int free_ms;
  int ring_pkts;   /* pkts that were in the ring: the last pkt and the pads */
  bool pool_freed; /* the port gave back the last pkt before the pool was freed */
};

/* 0, or -ENOMEM. */
int ut_tx_free_shared(const struct ut_tx_free_shared_case* c,
                      struct ut_tx_free_shared_result* result);

#ifdef __cplusplus
}
#endif

#endif /* TESTS_UNIT_SESSION_TX_FREE_HARNESS_H */
