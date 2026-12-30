/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef TESTS_UNIT_SESSION_ARP_WAIT_HARNESS_H
#define TESTS_UNIT_SESSION_ARP_WAIT_HARNESS_H

/*
 * C API that creates a session, or changes its address, for a unicast address on the
 * interface lo that nobody answers for, and looks at the locks while the call waits.
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the RX sessions send RTCP to the unicast address */
enum ut_arp_session {
  UT_ARP_TX_ST20,
  UT_ARP_TX_ST22,
  UT_ARP_TX_ST30,
  UT_ARP_TX_ST40,
  UT_ARP_RX_ST20,
  UT_ARP_RX_ST22,
};

#define UT_ARP_TIMEOUT_MS 400

struct ut_arp_result {
  bool failed;       /* the call returned an error */
  int ms;            /* how long it took */
  bool lock_free;    /* in the wait another session could be created or freed */
  bool tasklet_runs; /* in the wait of an update the tasklet could take the session */
  bool address_kept; /* the session still has the address from before the update */
};

/* The *_create(). 0, or -ENOMEM. */
int ut_arp_create(enum ut_arp_session session, struct ut_arp_result* result);

/* The *_update_destination(), or for RX the *_update_source(). 0, or -ENOMEM. */
int ut_arp_update(enum ut_arp_session session, struct ut_arp_result* result);

#ifdef __cplusplus
}
#endif

#endif /* TESTS_UNIT_SESSION_ARP_WAIT_HARNESS_H */
