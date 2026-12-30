/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#define mtl_init ut_mtl_init
#define mtl_start ut_mtl_start
#define mtl_stop ut_mtl_stop
#define mtl_uninit ut_mtl_uninit
#include "../gst_mtl_common.c"
#include "gst_st20p_harness.h"

static int mtl; /* its address is the handle */
static gboolean initialized;
static gboolean freed;
static gboolean started;

mtl_handle ut_mtl_init(struct mtl_init_params* p) {
  (void)p;
  if (initialized) return NULL;
  initialized = TRUE;
  return (mtl_handle)&mtl;
}

int ut_mtl_start(mtl_handle mt) {
  (void)mt;
  started = TRUE;
  return 0;
}

int ut_mtl_stop(mtl_handle mt) {
  (void)mt;
  started = FALSE;
  return 0;
}

int ut_mtl_uninit(mtl_handle mt) {
  (void)mt;
  freed = TRUE;
  return 0;
}

mtl_handle ut_gst_common_init(void) {
  GeneralArgs args = {0};

  strcpy(args.port[0], "kernel:lo");
  strcpy(args.local_ip_string[0], "127.0.0.1");
  return gst_mtl_common_init_handle(&args, FALSE);
}

int ut_gst_common_deinit(mtl_handle handle) {
  return gst_mtl_common_deinit_handle(&handle);
}

int ut_gst_common_runs(void) {
  return started && !freed;
}
