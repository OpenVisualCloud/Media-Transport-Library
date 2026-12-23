/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/**
 * @file mtl_gpu_api.h
 *
 * GPU memory for the frames of a session, on oneAPI Level Zero. Each call fails if the
 * library was built without Level Zero.
 */

#ifndef _MTL_GPU_API_HEAD_H_
#define _MTL_GPU_API_HEAD_H_

#include <stddef.h>
#include <stdint.h>

#include "mtl_api.h"

#if defined(__cplusplus)
extern "C" {
#endif

/** Handle to a GPU device. */
typedef struct mtl_gpu* mtl_gpu_handle;

/** Log the driver index and the device index of each GPU. Returns 0 or a negative value.
 */
int mtl_gpu_list(void);

/**
 * Open a GPU device.
 *
 * @param driver_index
 *   The index of the Level Zero driver, see mtl_gpu_list().
 * @param device_index
 *   The index of the device in the driver.
 * @return
 *   - NULL on error.
 *   - Otherwise, the handle.
 */
mtl_gpu_handle mtl_gpu_init(uint32_t driver_index, uint32_t device_index);

/** Close the device. Free the sessions that use it, and each buffer, first. */
int mtl_gpu_uninit(mtl_gpu_handle gpu);

/** The ze_driver_handle_t of the device. */
void* mtl_gpu_ze_driver(mtl_gpu_handle gpu);
/** The ze_device_handle_t of the device. */
void* mtl_gpu_ze_device(mtl_gpu_handle gpu);
/** The ze_context_handle_t of the buffers. Create the kernels of the application in it.
 */
void* mtl_gpu_ze_context(mtl_gpu_handle gpu);

/**
 * Allocate shared memory: the driver moves it between the host and the GPU on access. The
 * CPU and the GPU use the same address. A NIC cannot write it.
 */
void* mtl_gpu_malloc_shared(mtl_gpu_handle gpu, size_t size);

/**
 * Allocate memory on the GPU and map it for the CPU through the PCIe BAR. A NIC can write
 * it after mtl_dma_map(). A CPU read of the mapping is slow: it goes over PCIe.
 * Needs a GPU with a resizable BAR over all its memory.
 *
 * @return
 *   - NULL on error.
 *   - Otherwise, the CPU address, aligned to 2 MB. mtl_gpu_device_ptr() gives the address
 *     for a GPU kernel.
 */
void* mtl_gpu_malloc_device(mtl_gpu_handle gpu, size_t size);

/**
 * The GPU address of a CPU address in a buffer of this device, for example of
 * st_frame.addr[0]. Returns NULL if no buffer of mtl_gpu_malloc_device() or
 * mtl_gpu_malloc_shared() holds it.
 */
void* mtl_gpu_device_ptr(mtl_gpu_handle gpu, const void* addr);

/** Free a buffer of mtl_gpu_malloc_shared() or mtl_gpu_malloc_device(). */
void mtl_gpu_free(mtl_gpu_handle gpu, void* addr);

#if defined(__cplusplus)
}
#endif

#endif
