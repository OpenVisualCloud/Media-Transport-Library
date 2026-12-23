/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * lib/src/mt_gpu.c on a fake Level Zero. Device memory is a memfd, so the mapping of the
 * CPU and the GPU address are two views of the same bytes, and the launch of the scatter
 * kernel runs mt_gpu_scatter.cl in C on the GPU address.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/mman.h>
#include <unistd.h>

#undef MTL_HAS_USDT
#ifndef MTL_HAS_LEVEL_ZERO
#define MTL_HAS_LEVEL_ZERO
#endif
#define UT_GPU(name) ut_gpu_##name
#include "gpu/mt_gpu_harness.h"
#include "gpu/mt_gpu_rename.h"
#include "mt_gpu.c"

#define UT_ZE_BUFS 16

struct ut_ze_driver {
  int idx;
};
struct ut_ze_device {
  int idx;
};
struct ut_ze_kernel {
  uint32_t group;
  void* args[3];
};

static struct {
  uint32_t drivers;
  uint32_t devices;
  const char* fail_fn;
  int fail_nth;
  bool bad_dma_buf;
  int live;
  struct {
    void* ptr;
    size_t size;
    int fd;
  } bufs[UT_ZE_BUFS];
} ut_ze;

static struct ut_ze_driver ut_ze_drivers[UT_ZE_DRIVERS];
static struct ut_ze_device ut_ze_devices[UT_ZE_DRIVERS][UT_ZE_DEVICES];

void ut_ze_reset(void) {
  memset(&ut_ze, 0, sizeof(ut_ze));
  ut_ze.drivers = UT_ZE_DRIVERS;
  ut_ze.devices = UT_ZE_DEVICES;
}

void ut_ze_set_drivers(uint32_t nb) {
  ut_ze.drivers = nb;
}

void ut_ze_set_devices(uint32_t nb) {
  ut_ze.devices = nb;
}

void ut_ze_fail(const char* fn, int nth) {
  ut_ze.fail_fn = fn;
  ut_ze.fail_nth = nth;
}

int ut_ze_live(void) {
  return ut_ze.live;
}

void ut_ze_bad_dma_buf(void) {
  ut_ze.bad_dma_buf = true;
}

void* ut_ze_driver(uint32_t driver) {
  return &ut_ze_drivers[driver];
}

void* ut_ze_device(uint32_t driver, uint32_t device) {
  return &ut_ze_devices[driver][device];
}

static bool ut_ze_fails(const char* fn) {
  return ut_ze.fail_fn && !strcmp(fn, ut_ze.fail_fn) && --ut_ze.fail_nth == 0;
}

#define UT_ZE_CALL() \
  if (ut_ze_fails(__func__)) return ZE_RESULT_ERROR_UNKNOWN

ze_result_t zeInit(uint32_t flags) {
  UT_ZE_CALL();
  return flags == ZE_INIT_FLAG_GPU_ONLY ? ZE_RESULT_SUCCESS : ZE_RESULT_ERROR_UNKNOWN;
}

ze_result_t zeDriverGet(uint32_t* count, ze_driver_handle_t* drivers) {
  UT_ZE_CALL();
  *count = ut_ze.drivers;
  for (uint32_t i = 0; drivers && i < ut_ze.drivers; i++) drivers[i] = &ut_ze_drivers[i];
  return ZE_RESULT_SUCCESS;
}

ze_result_t zeDeviceGet(ze_driver_handle_t driver, uint32_t* count,
                        ze_device_handle_t* devices) {
  UT_ZE_CALL();
  *count = ut_ze.devices;
  for (uint32_t i = 0; devices && i < ut_ze.devices; i++)
    devices[i] = &ut_ze_devices[driver - ut_ze_drivers][i];
  return ZE_RESULT_SUCCESS;
}

ze_result_t zeDeviceGetProperties(ze_device_handle_t device,
                                  ze_device_properties_t* prop) {
  MTL_MAY_UNUSED(device);
  UT_ZE_CALL();
  snprintf(prop->name, sizeof(prop->name), "fake GPU");
  return ZE_RESULT_SUCCESS;
}

static ze_result_t ut_ze_object(void** object, size_t size) {
  *object = calloc(1, size);
  ut_ze.live++;
  return ZE_RESULT_SUCCESS;
}

static ze_result_t ut_ze_destroy(void* object) {
  free(object);
  ut_ze.live--;
  return ZE_RESULT_SUCCESS;
}

ze_result_t zeContextCreate(ze_driver_handle_t driver, const ze_context_desc_t* desc,
                            ze_context_handle_t* context) {
  MTL_MAY_UNUSED(driver);
  MTL_MAY_UNUSED(desc);
  UT_ZE_CALL();
  return ut_ze_object((void**)context, 1);
}

ze_result_t zeContextDestroy(ze_context_handle_t context) {
  return ut_ze_destroy(context);
}

static ze_result_t ut_ze_alloc(size_t size, void** ptr) {
  for (int i = 0; i < UT_ZE_BUFS; i++) {
    if (ut_ze.bufs[i].ptr) continue;
    int fd = memfd_create("ut_ze", 0);
    if (fd < 0) break;
    if (ftruncate(fd, (off_t)size) < 0) {
      close(fd);
      break;
    }
    void* map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
      close(fd);
      break;
    }
    ut_ze.bufs[i].ptr = map;
    ut_ze.bufs[i].size = size;
    ut_ze.bufs[i].fd = fd;
    ut_ze.live++;
    *ptr = map;
    return ZE_RESULT_SUCCESS;
  }
  return ZE_RESULT_ERROR_UNKNOWN;
}

ze_result_t zeMemAllocShared(ze_context_handle_t context,
                             const ze_device_mem_alloc_desc_t* dev,
                             const ze_host_mem_alloc_desc_t* host, size_t size,
                             size_t align, ze_device_handle_t device, void** ptr) {
  MTL_MAY_UNUSED(context);
  MTL_MAY_UNUSED(dev);
  MTL_MAY_UNUSED(host);
  MTL_MAY_UNUSED(align);
  MTL_MAY_UNUSED(device);
  UT_ZE_CALL();
  return ut_ze_alloc(size, ptr);
}

ze_result_t zeMemAllocDevice(ze_context_handle_t context,
                             const ze_device_mem_alloc_desc_t* dev, size_t size,
                             size_t align, ze_device_handle_t device, void** ptr) {
  const ze_external_memory_export_desc_t* export = dev->pNext;

  MTL_MAY_UNUSED(context);
  MTL_MAY_UNUSED(align);
  MTL_MAY_UNUSED(device);
  UT_ZE_CALL();
  /* without it, the driver gives no dma-buf of the memory */
  if (!export || export->flags != ZE_EXTERNAL_MEMORY_TYPE_FLAG_DMA_BUF)
    return ZE_RESULT_ERROR_UNKNOWN;
  return ut_ze_alloc(size, ptr);
}

ze_result_t zeMemAllocHost(ze_context_handle_t context,
                           const ze_host_mem_alloc_desc_t* host, size_t size,
                           size_t align, void** ptr) {
  MTL_MAY_UNUSED(context);
  MTL_MAY_UNUSED(host);
  MTL_MAY_UNUSED(align);
  UT_ZE_CALL();
  return ut_ze_alloc(size, ptr);
}

ze_result_t zeMemFree(ze_context_handle_t context, void* ptr) {
  MTL_MAY_UNUSED(context);
  for (int i = 0; i < UT_ZE_BUFS; i++) {
    if (ut_ze.bufs[i].ptr != ptr) continue;
    munmap(ptr, ut_ze.bufs[i].size);
    close(ut_ze.bufs[i].fd);
    ut_ze.bufs[i].ptr = NULL;
    ut_ze.live--;
    return ZE_RESULT_SUCCESS;
  }
  return ZE_RESULT_ERROR_UNKNOWN;
}

ze_result_t zeMemGetAllocProperties(ze_context_handle_t context, const void* ptr,
                                    ze_memory_allocation_properties_t* prop,
                                    ze_device_handle_t* device) {
  ze_external_memory_export_fd_t* export = prop->pNext;

  MTL_MAY_UNUSED(context);
  MTL_MAY_UNUSED(device);
  UT_ZE_CALL();
  for (int i = 0; i < UT_ZE_BUFS; i++) {
    if (ut_ze.bufs[i].ptr != ptr) continue;
    export->fd = ut_ze.bad_dma_buf ? -1 : ut_ze.bufs[i].fd;
    return ZE_RESULT_SUCCESS;
  }
  return ZE_RESULT_ERROR_UNKNOWN;
}

ze_result_t zeModuleCreate(ze_context_handle_t context, ze_device_handle_t device,
                           const ze_module_desc_t* desc, ze_module_handle_t* module,
                           ze_module_build_log_handle_t* log) {
  uint32_t magic = 0;

  MTL_MAY_UNUSED(context);
  MTL_MAY_UNUSED(device);
  MTL_MAY_UNUSED(log);
  UT_ZE_CALL();
  if (desc->inputSize >= sizeof(magic)) memcpy(&magic, desc->pInputModule, sizeof(magic));
  if (desc->format != ZE_MODULE_FORMAT_IL_SPIRV || magic != 0x07230203)
    return ZE_RESULT_ERROR_UNKNOWN;
  return ut_ze_object((void**)module, 1);
}

ze_result_t zeModuleDestroy(ze_module_handle_t module) {
  return ut_ze_destroy(module);
}

ze_result_t zeKernelCreate(ze_module_handle_t module, const ze_kernel_desc_t* desc,
                           ze_kernel_handle_t* kernel) {
  MTL_MAY_UNUSED(module);
  UT_ZE_CALL();
  if (strcmp(desc->pKernelName, "scatter")) return ZE_RESULT_ERROR_UNKNOWN;
  return ut_ze_object((void**)kernel, sizeof(struct ut_ze_kernel));
}

ze_result_t zeKernelDestroy(ze_kernel_handle_t kernel) {
  return ut_ze_destroy(kernel);
}

ze_result_t zeKernelSetGroupSize(ze_kernel_handle_t kernel, uint32_t x, uint32_t y,
                                 uint32_t z) {
  UT_ZE_CALL();
  kernel->group = x * y * z;
  return ZE_RESULT_SUCCESS;
}

ze_result_t zeKernelSetArgumentValue(ze_kernel_handle_t kernel, uint32_t index,
                                     size_t size, const void* value) {
  UT_ZE_CALL();
  if (index >= RTE_DIM(kernel->args) || size != sizeof(void*))
    return ZE_RESULT_ERROR_UNKNOWN;
  memcpy(&kernel->args[index], value, size);
  return ZE_RESULT_SUCCESS;
}

ze_result_t zeCommandListCreateImmediate(ze_context_handle_t context,
                                         ze_device_handle_t device,
                                         const ze_command_queue_desc_t* desc,
                                         ze_command_list_handle_t* list) {
  MTL_MAY_UNUSED(context);
  MTL_MAY_UNUSED(device);
  UT_ZE_CALL();
  /* mt_gpu_scatter_run() waits for nothing after the launch */
  if (desc->mode != ZE_COMMAND_QUEUE_MODE_SYNCHRONOUS) return ZE_RESULT_ERROR_UNKNOWN;
  return ut_ze_object((void**)list, 1);
}

ze_result_t zeCommandListDestroy(ze_command_list_handle_t list) {
  return ut_ze_destroy(list);
}

ze_result_t zeCommandListAppendLaunchKernel(ze_command_list_handle_t list,
                                            ze_kernel_handle_t kernel,
                                            const ze_group_count_t* groups,
                                            ze_event_handle_t signal, uint32_t nb_wait,
                                            ze_event_handle_t* wait) {
  uint8_t* frame = kernel->args[0];
  const struct mt_gpu_scatter_pkt* pkts = kernel->args[1];
  const uint32_t* data_offs = kernel->args[2];

  MTL_MAY_UNUSED(list);
  MTL_MAY_UNUSED(signal);
  MTL_MAY_UNUSED(nb_wait);
  MTL_MAY_UNUSED(wait);
  UT_ZE_CALL();
  for (uint32_t k = 0; k < groups->groupCountX * kernel->group; k++)
    memcpy(frame + data_offs[k] - pkts[k].gap, pkts[k].data, pkts[k].len);
  return ZE_RESULT_SUCCESS;
}

void ut_gpu_scatter_put(struct mt_gpu_scatter* sc, uint32_t frame, uint32_t pkt,
                        const uint8_t* data, uint8_t len, uint8_t gap) {
  struct mt_gpu_scatter_pkt* p = &mt_gpu_scatter_pkts(sc, frame)[pkt];

  memcpy(p->data, data, len);
  p->len = len;
  p->gap = gap;
}
