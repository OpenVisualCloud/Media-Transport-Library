/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef TESTS_UNIT_SESSION_TX_FREE_PIPELINE_H
#define TESTS_UNIT_SESSION_TX_FREE_PIPELINE_H

/* A TX pipeline session on top of a session of tx_free_harness.c. The app holds its frame
 * when the free starts, and a callback gives it back. */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

struct mtl_main_impl;

struct ut_tx_pipeline {
  void* ctx;
  void** frames; /* where ctx has its frames, NULL once they are freed */
  _Atomic uint32_t* destroying;
  _Atomic uint32_t* refcnt;
  int (*free)(void* ctx);
  bool (*idle)(void* ctx);
  int (*drop)(void* ctx); /* stXXp_tx_drop_at_free() */
  /* the calls that read the handle; false if one failed */
  bool (*read)(void* ctx);
  /* gives back what the app holds; false if a call failed */
  bool (*give_back)(void* ctx);
  /* the transport takes one of the waiting frames; false if none is left */
  bool (*take)(void* ctx);
};

/* media: 20, 22, 30 or 40; transport: its handle; waiting: how many frames the app has
 * put that the transport did not take yet, the app then holds none. 0, or -ENOMEM. */
int ut_tx_pipeline_create(struct ut_tx_pipeline* p, int media, struct mtl_main_impl* impl,
                          void* transport, int waiting);

#endif /* TESTS_UNIT_SESSION_TX_FREE_PIPELINE_H */
