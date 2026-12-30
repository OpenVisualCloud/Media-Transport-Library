/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Includes the production mt_arp.c so the static arp_get_result() is callable, with its
 * sleep renamed onto a simulated clock.
 */

#include "main/mt_arp_harness.h"

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "mt_main.h"

static void ut_arp_sleep_ms(unsigned int ms);
#define mt_sleep_ms ut_arp_sleep_ms
#include "mt_arp.c"
#undef mt_sleep_ms

static struct mtl_main_impl ut_arp_main;
/* the wait ut_arp_wait() runs, NULL outside it */
static struct mt_arp_entry* ut_arp_entry;
static int ut_arp_reply_after_ms;
static int ut_arp_abort_after_ms;
static int ut_arp_waited_ms;

static void ut_arp_sleep_ms(unsigned int ms) {
  if (!ut_arp_entry) {
    mt_sleep_ms(ms);
    return;
  }
  ut_arp_waited_ms += (int)ms;
  if (ut_arp_reply_after_ms >= 0 && ut_arp_waited_ms >= ut_arp_reply_after_ms)
    rte_atomic32_set(&ut_arp_entry->mac_ready, 1);
  if (ut_arp_abort_after_ms >= 0 && ut_arp_waited_ms >= ut_arp_abort_after_ms)
    rte_atomic32_set(&ut_arp_main.instance_aborted, 1);
}

int ut_arp_wait(int reply_after_ms, int abort_after_ms, int timeout_ms, int* waited_ms) {
  struct mt_arp_impl arp = {.port = MTL_PORT_P, .parent = &ut_arp_main};
  int ret;

  rte_atomic32_set(&ut_arp_main.instance_aborted, 0);
  ut_arp_entry = &arp.entries[0];
  ut_arp_reply_after_ms = reply_after_ms;
  ut_arp_abort_after_ms = abort_after_ms;
  ut_arp_waited_ms = 0;
  ret = arp_get_result(&arp, ut_arp_entry, timeout_ms);
  ut_arp_entry = NULL;
  *waited_ms = ut_arp_waited_ms;
  return ret;
}
