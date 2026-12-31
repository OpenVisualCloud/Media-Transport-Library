/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the MtlManager IPC unit tests. The manager is either gone, one end of
 * a socketpair whose peer has already closed, or a thread of the test on a real socket.
 */

#ifndef TESTS_UNIT_MAIN_MT_INSTANCE_HARNESS_H
#define TESTS_UNIT_MAIN_MT_INSTANCE_HARNESS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the time that the library gives the manager in this test */
#define UT_INSTANCE_TIMEOUT_MS 200
/* The manager of the test closes all after this time, so a wait without end fails a test
 * rather than hang it. */
#define UT_MANAGER_LIFE_MS 2000

typedef struct ut_instance_ctx ut_instance_ctx;

/* A main handle connected to a manager that has gone away; NULL on failure. */
ut_instance_ctx* ut_instance_create_orphan(void);
/* The same, but the manager reads nothing and lives until *manager is closed. */
ut_instance_ctx* ut_instance_create_unread(int* manager);
void ut_instance_destroy(ut_instance_ctx* ctx);

int ut_instance_put_lcore(ut_instance_ctx* ctx, unsigned int lcore);
int ut_instance_request_xsks_map_fd(ut_instance_ctx* ctx, unsigned int ifindex);

typedef struct ut_manager ut_manager;

/* Listens on a socket in a new directory. accepts: else nobody serves the socket and its
 * queue is full. NULL on failure. */
ut_manager* ut_manager_start(bool accepts);
void ut_manager_stop(ut_manager* m);
/* Nobody has the right to connect to its socket, but root. */
void ut_manager_deny(ut_manager* m);
/* It closes all and takes no new client, as after it exited. */
void ut_manager_exit(ut_manager* m);
/* While silent it reads the requests; the answers go out, in order, when that ends. It
 * answers 0 to a register, the lcore to a put_lcore and a fd to a xsks map request. */
void ut_manager_set_silent(ut_manager* m, bool silent);

/* mt_instance_init() with that manager, or with none; *ret is its return value */
ut_instance_ctx* ut_instance_create(int* ret);
bool ut_instance_connected(ut_instance_ctx* ctx);

#ifdef __cplusplus
}
#endif

#endif /* TESTS_UNIT_MAIN_MT_INSTANCE_HARNESS_H */
