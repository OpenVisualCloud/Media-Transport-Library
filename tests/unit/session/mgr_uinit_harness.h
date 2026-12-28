/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef _UT_MGR_UINIT_HARNESS_H_
#define _UT_MGR_UINIT_HARNESS_H_

#ifdef __cplusplus
extern "C" {
#endif

enum ut_mgr_family {
  UT_MGR_TX_VIDEO,
  UT_MGR_RX_VIDEO,
  UT_MGR_TX_AUDIO,
  UT_MGR_RX_AUDIO,
  UT_MGR_TX_ANCILLARY,
  UT_MGR_RX_ANCILLARY,
};

int ut_mgr_uinit_init(void);
/* uninit of a manager that has one session attached; 0 if its slot is empty after */
int ut_mgr_uinit_attached(enum ut_mgr_family family);

#ifdef __cplusplus
}
#endif

#endif
