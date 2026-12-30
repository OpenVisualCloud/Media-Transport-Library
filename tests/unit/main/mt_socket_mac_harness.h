/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C API that looks up a MAC through the kernel, on the interface lo.
 */

#ifndef TESTS_UNIT_MAIN_MT_SOCKET_MAC_HARNESS_H
#define TESTS_UNIT_MAIN_MT_SOCKET_MAC_HARNESS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* mt_socket_get_mac(), after mtl_abort() if aborted. */
int ut_socket_get_mac(const uint8_t ip[4], int timeout_ms, bool aborted);

#ifdef __cplusplus
}
#endif

#endif /* TESTS_UNIT_MAIN_MT_SOCKET_MAC_HARNESS_H */
