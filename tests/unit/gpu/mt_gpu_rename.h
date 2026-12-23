/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Gives the copy of lib/src/mt_gpu.c of a harness its own names, UT_GPU(name).
 */

#define mtl_gpu_list UT_GPU(list)
#define mtl_gpu_init UT_GPU(init)
#define mtl_gpu_uninit UT_GPU(uninit)
#define mtl_gpu_ze_driver UT_GPU(ze_driver)
#define mtl_gpu_ze_device UT_GPU(ze_device)
#define mtl_gpu_ze_context UT_GPU(ze_context)
#define mtl_gpu_malloc_shared UT_GPU(malloc_shared)
#define mtl_gpu_malloc_device UT_GPU(malloc_device)
#define mtl_gpu_device_ptr UT_GPU(device_ptr)
#define mtl_gpu_free UT_GPU(free)
#define mt_gpu_scatter_create UT_GPU(scatter_create)
#define mt_gpu_scatter_free UT_GPU(scatter_free)
#define mt_gpu_scatter_pkts UT_GPU(scatter_pkts)
#define mt_gpu_scatter_run UT_GPU(scatter_run)
#define mt_gpu_scatter_release UT_GPU(scatter_release)
