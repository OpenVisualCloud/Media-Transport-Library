/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_LIB_TX_ANCILLARY_SESSION_HEAD_H_
#define _ST_LIB_TX_ANCILLARY_SESSION_HEAD_H_

#include "st_main.h"

#define ST_TX_ANCILLARY_PREFIX "TC_"

int st_ancillary_queue_fatal_error(struct mtl_main_impl* impl,
                                   struct st_tx_ancillary_sessions_mgr* mgr,
                                   enum mtl_port port);
/* the hung queue of port takes pkts again */
void st_ancillary_queue_back(struct st_tx_ancillary_sessions_mgr* mgr,
                             enum mtl_port port);

int st_tx_ancillary_sessions_sch_uinit(struct mtl_sch_impl* sch);

#endif
