/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#define _GNU_SOURCE /* sched_getaffinity() */
#include "fuzz_eal.h"

#include <sched.h>
#include <stdio.h>

char* fuzz_eal_lcores(void) {
  static char arg[32];
  cpu_set_t set;
  int cpu = 0;

  if (!sched_getaffinity(0, sizeof(set), &set))
    while (cpu < CPU_SETSIZE - 1 && !CPU_ISSET(cpu, &set)) cpu++;
  snprintf(arg, sizeof(arg), "--lcores=0@%d", cpu);
  return arg;
}
