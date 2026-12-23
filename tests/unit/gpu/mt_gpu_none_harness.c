/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * lib/src/mt_gpu.c of a build without Level Zero, see mt_gpu_harness.h.
 */

#undef MTL_HAS_USDT
#undef MTL_HAS_LEVEL_ZERO
#define UT_GPU(name) ut_nogpu_##name
#include "gpu/mt_gpu_rename.h"
#include "mt_gpu.c"

bool ut_nogpu_each_call_fails(void) {
  mtl_gpu_handle gpu = (mtl_gpu_handle)(uintptr_t)0x1;
  struct mt_gpu_scatter* sc = (struct mt_gpu_scatter*)(uintptr_t)0x1;
  uint32_t off = 0;

  /* no return value, they must not use the handle */
  mtl_gpu_free(gpu, &off);
  mt_gpu_scatter_free(sc);
  mt_gpu_scatter_release(sc, 0);

  return mtl_gpu_list() == -ENOTSUP && !mtl_gpu_init(0, 0) &&
         mtl_gpu_uninit(gpu) == -ENOTSUP && !mtl_gpu_ze_driver(gpu) &&
         !mtl_gpu_ze_device(gpu) && !mtl_gpu_ze_context(gpu) &&
         !mtl_gpu_malloc_shared(gpu, 4096) && !mtl_gpu_malloc_device(gpu, 4096) &&
         !mtl_gpu_device_ptr(gpu, &off) &&
         !mt_gpu_scatter_create(gpu, &off, 4096, 4096, 1, 1, &off) &&
         !mt_gpu_scatter_pkts(sc, 0) && mt_gpu_scatter_run(sc, 0) == -ENOTSUP;
}
