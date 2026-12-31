/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * mtl_open() with a stub for mtl_init(): DPDK starts only once per process.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int ut_open_atexit(void (*fn)(void));
pid_t ut_open_getpid(void);
bool ut_open_eal_started(void);
bool ut_open_in_child(void);
int ut_open_clock_gettime(clockid_t id, struct timespec* ts);

#undef MTL_HAS_USDT
#define mtl_init ut_open_mtl_init
#define mtl_uninit ut_open_mtl_uninit
#define atexit ut_open_atexit
#define getpid ut_open_getpid
#define mt_dev_eal_started ut_open_eal_started
#define st_session_count ut_open_session_count
#define st_session_check_none ut_open_check_none
#define st_session_in_child ut_open_in_child
#define clock_gettime ut_open_clock_gettime
#include "mt_open.c"
#undef clock_gettime
#undef st_session_in_child
#undef st_session_check_none
#undef st_session_count
#undef mt_dev_eal_started
#undef getpid
#undef atexit
#undef mtl_uninit
#undef mtl_init

#include "experimental/mtl_open_harness.h"

static void (*g_at_exit)(void);
static int g_uninit_calls;
static bool g_forked;
static bool g_eal_started;

int ut_open_clock_gettime(clockid_t id, struct timespec* ts) {
  *ts = (struct timespec){.tv_sec = id == CLOCK_TAI ? 1700000037 : 1700000000,
                          .tv_nsec = 5};
  return 0;
}

bool ut_open_in_child(void) {
  if (g_forked) mt_set_last_error(-EINVAL, "a child of fork()");
  return g_forked;
}

int ut_open_atexit(void (*fn)(void)) {
  g_at_exit = fn;
  return 0;
}

pid_t ut_open_getpid(void) {
  return g_forked ? 2 : 1;
}

bool ut_open_eal_started(void) {
  return g_eal_started;
}

int ut_open_mtl_uninit(mtl_handle mt) {
  (void)mt;
  g_uninit_calls++;
  return 0;
}

bool ut_open_keeps_errors(void) {
  return mt_get_log_printer() != NULL;
}

const char* ut_open_keep_errors(int lines) {
  mt_keep_errors();
  for (int i = 0; i < lines; i++) err("a line\n");
  return mt_kept_errors();
}

enum mtl_log_level ut_open_set_log_level(enum mtl_log_level level) {
  enum mtl_log_level before = mt_get_log_global_level();
  mt_set_log_global_level(level);
  return before;
}

void ut_open_fork(void) {
  g_forked = true;
}

void ut_open_exit(void) {
  if (g_at_exit) g_at_exit();
}

int ut_open_uninit_calls(void) {
  return g_uninit_calls;
}

void ut_open_set_eal_started(bool started) {
  g_eal_started = started;
}

static const char* g_fail_line;
static int g_init_calls;
static int g_sessions;
static struct mtl_init_params g_params;

int ut_open_session_count(mtl_handle mt, char* name, size_t size) {
  (void)mt;
  if (g_sessions) snprintf(name, size, "camera 1");
  return g_sessions;
}

int ut_open_check_none(mtl_handle mt) {
  (void)mt;
  return g_sessions ? mt_set_last_error(-EBUSY, "\"camera 1\"") : 0;
}

void ut_open_set_sessions(int count) {
  g_sessions = count;
}

mtl_handle ut_open_mtl_init(struct mtl_init_params* p) {
  g_init_calls++;
  g_params = *p;
  info("%s, no error\n", __func__);
  g_eal_started = true;
  if (g_fail_line) {
    err("%s\n", g_fail_line);
    err("%s, a later line\n", __func__);
    return NULL;
  }
  return (mtl_handle)&g_params;
}

int ut_open_parse(const char* ports, struct mtl_init_params* p) {
  memset(p, 0, sizeof(*p));
  return open_parse(p, ports);
}

int ut_open_start(const char* ports, mtl_handle* mt) {
  struct mtl_init_params p;
  int ret = ut_open_parse(ports, &p);
  return ret < 0 ? ret : open_start(&p, mt);
}

void ut_open_reset(void) {
  g_open.mt = NULL;
  g_open.users = 0;
  g_open.failed = false;
  g_at_exit = NULL;
  g_uninit_calls = 0;
  g_forked = false;
  g_eal_started = false;
  g_fail_line = NULL;
  g_init_calls = 0;
  g_sessions = 0;
}

void ut_open_fail_init(const char* log_line) {
  g_fail_line = log_line;
}

int ut_open_init_calls(void) {
  return g_init_calls;
}

const struct mtl_init_params* ut_open_init_params(void) {
  return &g_params;
}
