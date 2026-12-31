/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "main/mt_socket_mac_harness.h"

#include <stdlib.h>

#undef MTL_HAS_USDT
#include "mt_main.h"
#include "mt_socket.h"

int ut_socket_get_mac(const uint8_t ip[4], int timeout_ms, bool aborted) {
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  uint8_t dip[MTL_IP_ADDR_LEN];
  struct rte_ether_addr mac;

  if (!impl) return 0;
  impl->type = MT_HANDLE_MAIN;
  if (aborted) mtl_abort(impl);
  memcpy(dip, ip, sizeof(dip));
  int ret = mt_socket_get_mac(impl, "lo", dip, &mac, timeout_ms);
  free(impl);
  return ret;
}
