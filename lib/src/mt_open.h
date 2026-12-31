/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _MT_LIB_OPEN_HEAD_H_
#define _MT_LIB_OPEN_HEAD_H_

#include "mtl_api.h"

/* mt is the instance of mtl_open(), which ends it itself. */
bool mt_open_owns(mtl_handle mt);

#endif
