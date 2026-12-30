/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _UT_MTL_OPEN_HARNESS_H_
#define _UT_MTL_OPEN_HARNESS_H_

#include "experimental/mtl_session.h"

#ifdef __cplusplus
extern "C" {
#endif

bool mt_open_owns(mtl_handle mt); /* of mt_open.c */

/* The parser alone: it does not look at the ports of this computer. */
int ut_open_parse(const char* ports, struct mtl_init_params* p);

/* mtl_open() without the look at the ports of this computer. */
int ut_open_start(const char* ports, mtl_handle* mt);

/* Forget the running instance, as in a new process. */
void ut_open_reset(void);
/* mtl_init() writes this to the log and fails; NULL: it works. */
void ut_open_fail_init(const char* log_line);
/* Sessions that nobody freed, the first with the name "camera 1". */
void ut_open_set_sessions(int count);
/* From here on getpid() gives another number, as in a child. */
void ut_open_fork(void);
/* The end of the process. */
void ut_open_exit(void);
int ut_open_uninit_calls(void);
/* DPDK runs already, or ran. */
void ut_open_set_eal_started(bool started);
/* This thread keeps its errors for mtl_last_error(). */
bool ut_open_keeps_errors(void);
/* It writes so many lines meanwhile. Returns what it keeps. */
const char* ut_open_keep_errors(int lines);
/* Of the process, as mtl_set_log_level() does it. Returns the one before. */
enum mtl_log_level ut_open_set_log_level(enum mtl_log_level level);
int ut_open_init_calls(void);
const struct mtl_init_params* ut_open_init_params(void);

#ifdef __cplusplus
}
#endif

#endif
