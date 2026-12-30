/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * C harness API for the TSC calibration unit tests: mt_calibrate_tsc() runs against
 * a simulated TSC and monotonic clock, so no real time passes. It is the harness that
 * includes mt_main.c, so the mtl_init() parameter tests use it too.
 */

#ifndef _UT_TSC_CALIBRATE_HARNESS_H_
#define _UT_TSC_CALIBRATE_HARNESS_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Run mt_calibrate_tsc() on a simulated TSC ticking at tsc_hz, where each clock read
 * takes read_ns and the first read after a sleep takes cold_read_ns more. Returns the
 * tsc_hz it calibrated. */
uint64_t ut_tsc_calibrate(uint64_t tsc_hz, uint64_t read_ns, uint64_t cold_read_ns);

/* Run mtl_init() with num_ports ports and otherwise zeroed parameters. Returns true if
 * it fails. */
bool ut_mtl_init_fails_with_num_ports(int num_ports);

/* Check the parameters of one valid DPDK port with flags, as mtl_init() does before it
 * inits the device. Returns 0 or the error. */
int ut_mtl_params_check_flags(uint64_t flags);

/* Check the parameters of num_ports valid DPDK ports with pacing and per-port TX queue
 * counts (0 for every port when tx_queues_cnt is NULL). Returns 0 or the error. */
int ut_mtl_params_check_pacing(int num_ports, int pacing, const uint16_t* tx_queues_cnt);

/* Check the parameters of one valid DPDK port with TSN pacing, no TX queue and the
 * deprecated tx_sessions_cnt_max. Returns 0 or the error. */
int ut_mtl_params_check_tsn_sessions_max(uint16_t tx_sessions_cnt_max);

/* Limit a new thread to cpu, bind it to a NUMA node as mtl_init() does with lcores (or
 * NULL), and return how many CPUs it can use after it. *still gets whether cpu is one. */
int ut_mtl_bind_numa(int cpu, int node, char* lcores, bool* still);

/* Whether mtl_init() turns the Sapphire Rapids tuning on for flags on this host. */
bool ut_mtl_spr_tuning(uint64_t flags);

/* What the DMA calls of the application return for one page. */
struct ut_dma_api {
  uint64_t map_iova;
  int unmap;
  bool mem_alloc;
  bool udma_create;
};

/* Make the DMA calls on a kernel socket port, with a DMA device free, in IOVA PA or VA
 * mode. Returns false when the setup fails. */
bool ut_mtl_dma_api(bool iova_pa, struct ut_dma_api* result);

#ifdef __cplusplus
}
#endif

#endif
