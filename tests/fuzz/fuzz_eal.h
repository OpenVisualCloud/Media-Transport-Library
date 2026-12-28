/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _FUZZ_EAL_H_
#define _FUZZ_EAL_H_

/** The EAL argument that puts lcore 0 on the first CPU the process may run on. */
char* fuzz_eal_lcores(void);

#endif
