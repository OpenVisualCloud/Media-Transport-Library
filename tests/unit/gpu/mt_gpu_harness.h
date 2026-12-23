/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Two copies of lib/src/mt_gpu.c: ut_gpu_* on a fake Level Zero with 2 drivers of 2
 * devices, and ut_nogpu_* as a build without Level Zero has it.
 */

#ifndef _MT_GPU_HARNESS_H_
#define _MT_GPU_HARNESS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mtl_gpu;
struct mt_gpu_scatter;

#define UT_ZE_DRIVERS 2
#define UT_ZE_DEVICES 2

/* no driver and no device below these counts, and no call fails */
void ut_ze_reset(void);
void ut_ze_set_drivers(uint32_t nb);
void ut_ze_set_devices(uint32_t nb);
/* the nth call of fn from now fails, 1 for the next one */
void ut_ze_fail(const char* fn, int nth);
/* contexts, buffers, modules, kernels and command lists that live */
int ut_ze_live(void);
/* the dma-buf that zeMemGetAllocProperties() gives cannot be mapped */
void ut_ze_bad_dma_buf(void);
void* ut_ze_driver(uint32_t driver);
void* ut_ze_device(uint32_t driver, uint32_t device);

int ut_gpu_list(void);
struct mtl_gpu* ut_gpu_init(uint32_t driver_index, uint32_t device_index);
int ut_gpu_uninit(struct mtl_gpu* gpu);
void* ut_gpu_ze_driver(struct mtl_gpu* gpu);
void* ut_gpu_ze_device(struct mtl_gpu* gpu);
void* ut_gpu_ze_context(struct mtl_gpu* gpu);
void* ut_gpu_malloc_shared(struct mtl_gpu* gpu, size_t size);
void* ut_gpu_malloc_device(struct mtl_gpu* gpu, size_t size);
void* ut_gpu_device_ptr(struct mtl_gpu* gpu, const void* addr);
void ut_gpu_free(struct mtl_gpu* gpu, void* addr);
struct mt_gpu_scatter* ut_gpu_scatter_create(struct mtl_gpu* gpu, void* frames,
                                             size_t frame_stride, size_t frame_size,
                                             uint32_t frames_cnt, uint32_t pkts,
                                             const uint32_t* data_offs);
void ut_gpu_scatter_free(struct mt_gpu_scatter* sc);
int ut_gpu_scatter_run(struct mt_gpu_scatter* sc, uint32_t frame);
void ut_gpu_scatter_release(struct mt_gpu_scatter* sc, uint32_t frame);
/* what the RX tasklet does with a packet: its first len bytes, gap bytes before the rest
 */
void ut_gpu_scatter_put(struct mt_gpu_scatter* sc, uint32_t frame, uint32_t pkt,
                        const uint8_t* data, uint8_t len, uint8_t gap);

/* true if each call of the build without Level Zero fails */
bool ut_nogpu_each_call_fails(void);

#ifdef __cplusplus
}
#endif

#endif
