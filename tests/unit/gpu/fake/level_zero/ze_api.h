/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The part of the oneAPI Level Zero API that lib/src/mt_gpu.c uses, so that its unit test
 * needs no Level Zero on the build host. mt_gpu_harness.c implements the calls. The names
 * are those of the Level Zero specification, the values are not.
 */

#ifndef _UT_FAKE_ZE_API_H_
#define _UT_FAKE_ZE_API_H_

#include <stddef.h>
#include <stdint.h>

typedef struct ut_ze_driver* ze_driver_handle_t;
typedef struct ut_ze_device* ze_device_handle_t;
typedef struct ut_ze_context* ze_context_handle_t;
typedef struct ut_ze_module* ze_module_handle_t;
typedef struct ut_ze_kernel* ze_kernel_handle_t;
typedef struct ut_ze_list* ze_command_list_handle_t;
typedef struct ut_ze_log* ze_module_build_log_handle_t;
typedef struct ut_ze_event* ze_event_handle_t;

typedef enum {
  ZE_RESULT_SUCCESS = 0,
  ZE_RESULT_ERROR_UNKNOWN = 0x7ffffffe,
} ze_result_t;

enum {
  ZE_INIT_FLAG_GPU_ONLY = 1,
  ZE_EXTERNAL_MEMORY_TYPE_FLAG_DMA_BUF = 2,
  ZE_MODULE_FORMAT_IL_SPIRV = 3,
  ZE_COMMAND_QUEUE_MODE_SYNCHRONOUS = 4,
};

typedef enum {
  ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES = 1,
  ZE_STRUCTURE_TYPE_CONTEXT_DESC,
  ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC,
  ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC,
  ZE_STRUCTURE_TYPE_EXTERNAL_MEMORY_EXPORT_FD,
  ZE_STRUCTURE_TYPE_EXTERNAL_MEMORY_EXPORT_DESC,
  ZE_STRUCTURE_TYPE_MEMORY_ALLOCATION_PROPERTIES,
  ZE_STRUCTURE_TYPE_MODULE_DESC,
  ZE_STRUCTURE_TYPE_KERNEL_DESC,
  ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC,
} ze_structure_type_t;

typedef struct {
  ze_structure_type_t stype;
  void* pNext;
  uint32_t deviceId;
  char name[256];
} ze_device_properties_t;

typedef struct {
  ze_structure_type_t stype;
  const void* pNext;
} ze_context_desc_t;

typedef ze_context_desc_t ze_device_mem_alloc_desc_t;
typedef ze_context_desc_t ze_host_mem_alloc_desc_t;

typedef struct {
  ze_structure_type_t stype;
  const void* pNext;
  uint32_t flags;
} ze_external_memory_export_desc_t;

typedef struct {
  ze_structure_type_t stype;
  const void* pNext;
  uint32_t flags;
  int fd;
} ze_external_memory_export_fd_t;

typedef struct {
  ze_structure_type_t stype;
  void* pNext;
} ze_memory_allocation_properties_t;

typedef struct {
  ze_structure_type_t stype;
  const void* pNext;
  int format;
  size_t inputSize;
  const uint8_t* pInputModule;
} ze_module_desc_t;

typedef struct {
  ze_structure_type_t stype;
  const void* pNext;
  const char* pKernelName;
} ze_kernel_desc_t;

typedef struct {
  ze_structure_type_t stype;
  const void* pNext;
  int mode;
} ze_command_queue_desc_t;

typedef struct {
  uint32_t groupCountX, groupCountY, groupCountZ;
} ze_group_count_t;

ze_result_t zeInit(uint32_t flags);
ze_result_t zeDriverGet(uint32_t* count, ze_driver_handle_t* drivers);
ze_result_t zeDeviceGet(ze_driver_handle_t driver, uint32_t* count,
                        ze_device_handle_t* devices);
ze_result_t zeDeviceGetProperties(ze_device_handle_t device,
                                  ze_device_properties_t* prop);
ze_result_t zeContextCreate(ze_driver_handle_t driver, const ze_context_desc_t* desc,
                            ze_context_handle_t* context);
ze_result_t zeContextDestroy(ze_context_handle_t context);
ze_result_t zeMemAllocShared(ze_context_handle_t context,
                             const ze_device_mem_alloc_desc_t* dev,
                             const ze_host_mem_alloc_desc_t* host, size_t size,
                             size_t align, ze_device_handle_t device, void** ptr);
ze_result_t zeMemAllocDevice(ze_context_handle_t context,
                             const ze_device_mem_alloc_desc_t* dev, size_t size,
                             size_t align, ze_device_handle_t device, void** ptr);
ze_result_t zeMemAllocHost(ze_context_handle_t context,
                           const ze_host_mem_alloc_desc_t* host, size_t size,
                           size_t align, void** ptr);
ze_result_t zeMemFree(ze_context_handle_t context, void* ptr);
ze_result_t zeMemGetAllocProperties(ze_context_handle_t context, const void* ptr,
                                    ze_memory_allocation_properties_t* prop,
                                    ze_device_handle_t* device);
ze_result_t zeModuleCreate(ze_context_handle_t context, ze_device_handle_t device,
                           const ze_module_desc_t* desc, ze_module_handle_t* module,
                           ze_module_build_log_handle_t* log);
ze_result_t zeModuleDestroy(ze_module_handle_t module);
ze_result_t zeKernelCreate(ze_module_handle_t module, const ze_kernel_desc_t* desc,
                           ze_kernel_handle_t* kernel);
ze_result_t zeKernelDestroy(ze_kernel_handle_t kernel);
ze_result_t zeKernelSetGroupSize(ze_kernel_handle_t kernel, uint32_t x, uint32_t y,
                                 uint32_t z);
ze_result_t zeKernelSetArgumentValue(ze_kernel_handle_t kernel, uint32_t index,
                                     size_t size, const void* value);
ze_result_t zeCommandListCreateImmediate(ze_context_handle_t context,
                                         ze_device_handle_t device,
                                         const ze_command_queue_desc_t* desc,
                                         ze_command_list_handle_t* list);
ze_result_t zeCommandListDestroy(ze_command_list_handle_t list);
ze_result_t zeCommandListAppendLaunchKernel(ze_command_list_handle_t list,
                                            ze_kernel_handle_t kernel,
                                            const ze_group_count_t* groups,
                                            ze_event_handle_t signal, uint32_t nb_wait,
                                            ze_event_handle_t* wait);

#endif
