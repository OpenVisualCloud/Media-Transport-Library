/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _ST_LIB_SESSION_HEAD_H_
#define _ST_LIB_SESSION_HEAD_H_

#include "../../mt_log.h"
#include "../../mt_main.h"
#include "experimental/mtl_session.h"

#define SESSION_BAD(...) mt_set_last_error(-EINVAL, __VA_ARGS__)

static inline int st_session_num_leg(const struct mtl_session_config* c) {
  return c->leg[MTL_SESSION_PORT_R].ip[0] ? 2 : 1;
}

/* Copy what the program gave into c, fill in the defaults, and check all. */
int st_session_read_config(struct mtl_main_impl* impl,
                           const struct mtl_session_config* config,
                           struct mtl_session_config* c);
/* The first field that mtl_session_update() cannot change, or NULL. */
const char* st_session_fixed_field(const struct mtl_session_config* a,
                                   const struct mtl_session_config* b);
bool st_session_same_legs(const struct mtl_session_config* a,
                          const struct mtl_session_config* b);
/* mtl_frame.buffer_size of all frames */
size_t st_session_buffer_size(const struct mtl_session_config* c);

/* How many sessions of mtl_session_create() mt has, and the name of one of them. */
int st_session_count(mtl_handle mt, char* name, size_t size);

#endif
