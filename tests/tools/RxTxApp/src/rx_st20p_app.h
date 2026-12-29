/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "app_base.h"
#include "log.h"
#include "player.h"

#ifndef _RX_APP_ST20P_HEAD_H_
#define _RX_APP_ST20P_HEAD_H_

int st_app_rx_st20p_sessions_init(struct st_app_context* ctx);
int st_app_rx_st20p_sessions_uinit(struct st_app_context* ctx);

/* Create the first standby session, or free the last one that was created so. Both return
 * its index, or -ENOENT when there is none. */
int st_app_rx_st20p_session_start(struct st_app_context* ctx);
int st_app_rx_st20p_session_stop(struct st_app_context* ctx);
int st_app_rx_st20p_sessions_stat(struct st_app_context* ctx);
int st_app_rx_st20p_sessions_result(struct st_app_context* ctx);
int st_app_rx_st20p_sessions_pcap(struct st_app_context* ctx);
int st_app_rx_st20p_io_stat(struct st_app_context* ctx);
bool st_app_rx_st20p_sessions_all_timeout(struct st_app_context* ctx);

#endif