/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "common/ut_fault.h"

#include <rte_lcore.h>
#include <rte_malloc.h>
#include <string.h>

#define UT_FAULT_HELD_MAX (256)

struct ut_fault_held {
  enum ut_res kind;
  const void* p;
};

static struct {
  bool on;
  int fail_at;
  struct ut_res_count count;
  struct ut_fault_held held[UT_FAULT_HELD_MAX];
  int nb_held;
  long heap_elems;
  long heap_bytes;
} ut_fault;

static void ut_fault_heap(long* elems, long* bytes) {
  *elems = 0;
  *bytes = 0;
  for (unsigned int i = 0; i < rte_socket_count(); i++) {
    struct rte_malloc_socket_stats st;
    if (rte_malloc_get_socket_stats(rte_socket_id_by_idx(i), &st) < 0) continue;
    *elems += st.alloc_count;
    *bytes = (long)(*bytes + st.heap_allocsz_bytes);
  }
}

void ut_fault_arm(int fail_at) {
  memset(&ut_fault, 0, sizeof(ut_fault));
  ut_fault.fail_at = fail_at;
  ut_fault_heap(&ut_fault.heap_elems, &ut_fault.heap_bytes);
  ut_fault.on = true;
}

void ut_fault_disarm(struct ut_res_count* out) {
  long elems, bytes;

  ut_fault.on = false;
  ut_fault_heap(&elems, &bytes);
  *out = ut_fault.count;
  out->heap_elems = elems - ut_fault.heap_elems;
  out->heap_bytes = bytes - ut_fault.heap_bytes;
}

bool ut_fault_on(void) {
  return ut_fault.on;
}

bool ut_fault_hit(void) {
  if (!ut_fault.on) return false;
  return ++ut_fault.count.calls == ut_fault.fail_at;
}

void ut_res_take(enum ut_res kind, const void* p) {
  if (!ut_fault.on || !p) return;
  ut_fault.count.takes[kind]++;
  if (ut_fault.nb_held >= UT_FAULT_HELD_MAX) {
    ut_fault.count.strays[kind]++; /* untracked: fail rather than miss a free */
    return;
  }
  ut_fault.held[ut_fault.nb_held++] = (struct ut_fault_held){kind, p};
}

void ut_res_give(enum ut_res kind, const void* p) {
  if (!ut_fault.on || !p) return;
  for (int i = 0; i < ut_fault.nb_held; i++) {
    if (ut_fault.held[i].kind != kind || ut_fault.held[i].p != p) continue;
    ut_fault.held[i] = ut_fault.held[--ut_fault.nb_held];
    ut_fault.count.gives[kind]++;
    return;
  }
  ut_fault.count.strays[kind]++;
}

int ut_res_unbalanced(const struct ut_res_count* c) {
  for (int k = 0; k < UT_RES_MAX; k++)
    if (c->takes[k] != c->gives[k] || c->strays[k]) return k;
  return -1;
}

const char* ut_res_name(int kind) {
  static const char* const names[UT_RES_MAX] = {"mem", "pool", "ring", "txq",
                                                "rxq", "rtcp", "pad",  "dma"};
  return kind >= 0 && kind < UT_RES_MAX ? names[kind] : "none";
}
