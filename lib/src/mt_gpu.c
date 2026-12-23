/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "mt_gpu.h"

#include "mt_log.h"
#include "mt_util.h"

#ifdef MTL_HAS_LEVEL_ZERO

#include <level_zero/ze_api.h>
#include <sys/mman.h>

#include "mt_gpu_scatter_spv.h"

/* a NIC maps whole hugepages, see mtl_dma_map() */
#define MT_GPU_ALIGN (2 * 1024 * 1024)

struct mt_gpu_buf {
  void* addr; /* for the CPU */
  void* dev;  /* for the GPU, the same as addr for shared memory */
  size_t size;
  void* map; /* the mapping that holds addr, NULL for shared memory */
  size_t map_size;
  MT_TAILQ_ENTRY(mt_gpu_buf) next;
};

struct mtl_gpu {
  ze_driver_handle_t driver;
  ze_device_handle_t device;
  ze_context_handle_t context;
  pthread_mutex_t mutex; /* protects bufs */
  MT_TAILQ_HEAD(, mt_gpu_buf) bufs;
};

static int gpu_drivers(ze_driver_handle_t** drivers, uint32_t* count) {
  ze_result_t ret = zeInit(ZE_INIT_FLAG_GPU_ONLY);
  if (ret == ZE_RESULT_SUCCESS) {
    *count = 0;
    ret = zeDriverGet(count, NULL);
  }
  if (ret != ZE_RESULT_SUCCESS || !*count) {
    err("%s, no Level Zero GPU driver, 0x%x\n", __func__, ret);
    return -ENODEV;
  }
  *drivers = mt_zmalloc(sizeof(**drivers) * *count);
  if (!*drivers) return -ENOMEM;
  ret = zeDriverGet(count, *drivers);
  if (ret == ZE_RESULT_SUCCESS) return 0;
  err("%s, zeDriverGet fail 0x%x\n", __func__, ret);
  mt_free(*drivers);
  return -EIO;
}

static int gpu_devices(ze_driver_handle_t driver, ze_device_handle_t** devices,
                       uint32_t* count) {
  *count = 0;
  ze_result_t ret = zeDeviceGet(driver, count, NULL);
  if (ret != ZE_RESULT_SUCCESS || !*count) {
    err("%s, no GPU device, 0x%x\n", __func__, ret);
    return -ENODEV;
  }
  *devices = mt_zmalloc(sizeof(**devices) * *count);
  if (!*devices) return -ENOMEM;
  ret = zeDeviceGet(driver, count, *devices);
  if (ret == ZE_RESULT_SUCCESS) return 0;
  err("%s, zeDeviceGet fail 0x%x\n", __func__, ret);
  mt_free(*devices);
  return -EIO;
}

int mtl_gpu_list(void) {
  ze_driver_handle_t* drivers;
  uint32_t nb_drivers;
  int ret = gpu_drivers(&drivers, &nb_drivers);
  if (ret < 0) return ret;

  for (uint32_t i = 0; i < nb_drivers; i++) {
    ze_device_handle_t* devices;
    uint32_t nb_devices;
    if (gpu_devices(drivers[i], &devices, &nb_devices) < 0) continue;
    for (uint32_t j = 0; j < nb_devices; j++) {
      ze_device_properties_t prop = {.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES};
      if (zeDeviceGetProperties(devices[j], &prop) == ZE_RESULT_SUCCESS)
        info("%s, driver %u device %u: %s, id 0x%x\n", __func__, i, j, prop.name,
             prop.deviceId);
    }
    mt_free(devices);
  }
  mt_free(drivers);
  return 0;
}

mtl_gpu_handle mtl_gpu_init(uint32_t driver_index, uint32_t device_index) {
  ze_driver_handle_t* drivers = NULL;
  ze_device_handle_t* devices = NULL;
  uint32_t nb_drivers, nb_devices;
  ze_device_properties_t prop = {.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES};
  ze_context_desc_t desc = {.stype = ZE_STRUCTURE_TYPE_CONTEXT_DESC};
  ze_result_t ret;

  if (gpu_drivers(&drivers, &nb_drivers) < 0) return NULL;
  struct mtl_gpu* gpu = mt_zmalloc(sizeof(*gpu));
  if (!gpu) goto fail;
  if (driver_index >= nb_drivers) {
    err("%s, driver %u out of range, %u drivers\n", __func__, driver_index, nb_drivers);
    goto fail;
  }
  gpu->driver = drivers[driver_index];
  if (gpu_devices(gpu->driver, &devices, &nb_devices) < 0) {
    devices = NULL;
    goto fail;
  }
  if (device_index >= nb_devices) {
    err("%s, device %u out of range, %u devices\n", __func__, device_index, nb_devices);
    goto fail;
  }
  gpu->device = devices[device_index];
  ret = zeContextCreate(gpu->driver, &desc, &gpu->context);
  if (ret != ZE_RESULT_SUCCESS) {
    err("%s, zeContextCreate fail 0x%x\n", __func__, ret);
    goto fail;
  }
  mt_pthread_mutex_init(&gpu->mutex, NULL);
  MT_TAILQ_INIT(&gpu->bufs);
  zeDeviceGetProperties(gpu->device, &prop);
  info("%s, driver %u device %u: %s\n", __func__, driver_index, device_index, prop.name);
  mt_free(devices);
  mt_free(drivers);
  return gpu;

fail:
  if (devices) mt_free(devices);
  if (gpu) mt_free(gpu);
  mt_free(drivers);
  return NULL;
}

int mtl_gpu_uninit(mtl_gpu_handle gpu) {
  if (!gpu) return -EINVAL;
  if (MT_TAILQ_FIRST(&gpu->bufs)) {
    err("%s, a buffer is still in use\n", __func__);
    return -EBUSY;
  }
  zeContextDestroy(gpu->context);
  mt_pthread_mutex_destroy(&gpu->mutex);
  mt_free(gpu);
  return 0;
}

void* mtl_gpu_ze_driver(mtl_gpu_handle gpu) {
  return gpu ? gpu->driver : NULL;
}

void* mtl_gpu_ze_device(mtl_gpu_handle gpu) {
  return gpu ? gpu->device : NULL;
}

void* mtl_gpu_ze_context(mtl_gpu_handle gpu) {
  return gpu ? gpu->context : NULL;
}

static void* gpu_buf_add(struct mtl_gpu* gpu, struct mt_gpu_buf* buf) {
  mt_pthread_mutex_lock(&gpu->mutex);
  MT_TAILQ_INSERT_TAIL(&gpu->bufs, buf, next);
  mt_pthread_mutex_unlock(&gpu->mutex);
  return buf->addr;
}

/* the caller holds the mutex */
static struct mt_gpu_buf* gpu_buf_find(struct mtl_gpu* gpu, const void* addr) {
  struct mt_gpu_buf* buf;
  MT_TAILQ_FOREACH(buf, &gpu->bufs, next) {
    if ((addr >= buf->addr) && ((uint8_t*)addr < (uint8_t*)buf->addr + buf->size))
      return buf;
  }
  return NULL;
}

void* mtl_gpu_malloc_shared(mtl_gpu_handle gpu, size_t size) {
  ze_device_mem_alloc_desc_t dev = {.stype = ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC};
  ze_host_mem_alloc_desc_t host = {.stype = ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC};

  if (!gpu) {
    err("%s, no GPU device\n", __func__);
    return NULL;
  }
  struct mt_gpu_buf* buf = mt_zmalloc(sizeof(*buf));
  if (!buf) return NULL;
  ze_result_t ret = zeMemAllocShared(gpu->context, &dev, &host, size, RTE_PGSIZE_4K,
                                     gpu->device, &buf->dev);
  if (ret != ZE_RESULT_SUCCESS) {
    err("%s, zeMemAllocShared of %" PRIu64 " fail 0x%x\n", __func__, size, ret);
    mt_free(buf);
    return NULL;
  }
  buf->addr = buf->dev;
  buf->size = size;
  return gpu_buf_add(gpu, buf);
}

/* map the dma-buf of buf->dev at an aligned address */
static int gpu_buf_map(struct mtl_gpu* gpu, struct mt_gpu_buf* buf) {
  ze_external_memory_export_fd_t export = {
      .stype = ZE_STRUCTURE_TYPE_EXTERNAL_MEMORY_EXPORT_FD,
      .flags = ZE_EXTERNAL_MEMORY_TYPE_FLAG_DMA_BUF,
  };
  ze_memory_allocation_properties_t prop = {
      .stype = ZE_STRUCTURE_TYPE_MEMORY_ALLOCATION_PROPERTIES,
      .pNext = &export,
  };
  ze_result_t ret = zeMemGetAllocProperties(gpu->context, buf->dev, &prop, NULL);
  if (ret != ZE_RESULT_SUCCESS) {
    err("%s, no dma-buf of the GPU memory, 0x%x\n", __func__, ret);
    return -EIO;
  }

  size_t map_size = buf->size + MT_GPU_ALIGN;
  void* map = mmap(NULL, map_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (map == MAP_FAILED) return -ENOMEM;
  void* addr = mmap(RTE_PTR_ALIGN(map, MT_GPU_ALIGN), buf->size, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_FIXED, export.fd, 0);
  if (addr == MAP_FAILED) {
    err("%s, mmap of the GPU memory fail, %s\n", __func__, strerror(errno));
    munmap(map, map_size);
    return -EIO;
  }
  buf->map = map;
  buf->map_size = map_size;
  buf->addr = addr;
  return 0;
}

void* mtl_gpu_malloc_device(mtl_gpu_handle gpu, size_t size) {
  ze_external_memory_export_desc_t export = {
      .stype = ZE_STRUCTURE_TYPE_EXTERNAL_MEMORY_EXPORT_DESC,
      .flags = ZE_EXTERNAL_MEMORY_TYPE_FLAG_DMA_BUF,
  };
  ze_device_mem_alloc_desc_t desc = {
      .stype = ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC,
      .pNext = &export,
  };

  if (!gpu) {
    err("%s, no GPU device\n", __func__);
    return NULL;
  }
  struct mt_gpu_buf* buf = mt_zmalloc(sizeof(*buf));
  if (!buf) return NULL;
  buf->size = RTE_ALIGN(size, (size_t)RTE_PGSIZE_4K);
  ze_result_t ret = zeMemAllocDevice(gpu->context, &desc, buf->size, MT_GPU_ALIGN,
                                     gpu->device, &buf->dev);
  if (ret != ZE_RESULT_SUCCESS) {
    err("%s, zeMemAllocDevice of %" PRIu64 " fail 0x%x\n", __func__, buf->size, ret);
    mt_free(buf);
    return NULL;
  }
  if (gpu_buf_map(gpu, buf) < 0) {
    zeMemFree(gpu->context, buf->dev);
    mt_free(buf);
    return NULL;
  }
  info("%s, %" PRIu64 " bytes at %p, GPU %p\n", __func__, buf->size, buf->addr, buf->dev);
  return gpu_buf_add(gpu, buf);
}

void* mtl_gpu_device_ptr(mtl_gpu_handle gpu, const void* addr) {
  void* dev = NULL;

  if (!gpu) return NULL;
  mt_pthread_mutex_lock(&gpu->mutex);
  struct mt_gpu_buf* buf = gpu_buf_find(gpu, addr);
  if (buf) dev = (uint8_t*)buf->dev + ((uint8_t*)addr - (uint8_t*)buf->addr);
  mt_pthread_mutex_unlock(&gpu->mutex);
  return dev;
}

void mtl_gpu_free(mtl_gpu_handle gpu, void* addr) {
  if (!gpu || !addr) return;
  mt_pthread_mutex_lock(&gpu->mutex);
  struct mt_gpu_buf* buf = gpu_buf_find(gpu, addr);
  if (buf) MT_TAILQ_REMOVE(&gpu->bufs, buf, next);
  mt_pthread_mutex_unlock(&gpu->mutex);
  if (!buf) {
    err("%s, unknown buffer %p\n", __func__, addr);
    return;
  }
  if (buf->map) munmap(buf->map, buf->map_size);
  zeMemFree(gpu->context, buf->dev);
  mt_free(buf);
}

#define MT_GPU_SCATTER_GROUP (64)

struct mt_gpu_scatter {
  struct mtl_gpu* gpu;
  uint8_t* frames;
  size_t frame_stride;
  /* mark lies in each frame at mark_off, where the NIC writes packet mark_pkt */
  uint64_t mark;
  uint32_t mark_off;
  uint32_t mark_pkt;
  bool moved;
  uint32_t pkts;
  struct mt_gpu_scatter_pkt* table;
  uint32_t* data_offs;
  ze_module_handle_t module;
  ze_kernel_handle_t kernel;
  ze_command_list_handle_t list;
  pthread_mutex_t mutex; /* one consumer at a time sets the arguments */
};

void mt_gpu_scatter_free(struct mt_gpu_scatter* sc) {
  if (!sc) return;
  if (sc->list) zeCommandListDestroy(sc->list);
  if (sc->kernel) zeKernelDestroy(sc->kernel);
  if (sc->module) zeModuleDestroy(sc->module);
  if (sc->data_offs) zeMemFree(sc->gpu->context, sc->data_offs);
  if (sc->table) zeMemFree(sc->gpu->context, sc->table);
  mt_pthread_mutex_destroy(&sc->mutex);
  mt_free(sc);
}

struct mt_gpu_scatter* mt_gpu_scatter_create(mtl_gpu_handle gpu, void* frames,
                                             size_t frame_stride, size_t frame_size,
                                             uint32_t frames_cnt, uint32_t pkts,
                                             const uint32_t* data_offs) {
  ze_host_mem_alloc_desc_t host = {.stype = ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC};
  ze_module_desc_t module = {
      .stype = ZE_STRUCTURE_TYPE_MODULE_DESC,
      .format = ZE_MODULE_FORMAT_IL_SPIRV,
      .inputSize = sizeof(mt_gpu_scatter_spv),
      .pInputModule = (const uint8_t*)mt_gpu_scatter_spv,
  };
  ze_kernel_desc_t kernel = {.stype = ZE_STRUCTURE_TYPE_KERNEL_DESC,
                             .pKernelName = "scatter"};
  ze_command_queue_desc_t queue = {.stype = ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC,
                                   .mode = ZE_COMMAND_QUEUE_MODE_SYNCHRONOUS};
  /* whole groups: the entries after the last packet keep len 0 */
  uint32_t entries = RTE_ALIGN(pkts, MT_GPU_SCATTER_GROUP);
  size_t table_size = sizeof(struct mt_gpu_scatter_pkt) * frames_cnt * entries;
  size_t offs_size = sizeof(*data_offs) * entries;

  struct mt_gpu_scatter* sc = mt_zmalloc(sizeof(*sc));
  if (!sc) return NULL;
  sc->gpu = gpu;
  sc->frames = frames;
  sc->frame_stride = frame_stride;
  sc->mark = rte_rand();
  /* the last packet with 8 bytes, it arrives last */
  sc->mark_pkt = pkts;
  do {
    sc->mark_off = RTE_ALIGN(data_offs[--sc->mark_pkt], sizeof(sc->mark));
  } while (sc->mark_pkt && (sc->mark_off + sizeof(sc->mark) > frame_size));
  sc->pkts = entries;
  mt_pthread_mutex_init(&sc->mutex, NULL);

  ze_result_t ret =
      zeMemAllocHost(gpu->context, &host, table_size, RTE_PGSIZE_4K, (void**)&sc->table);
  if (ret == ZE_RESULT_SUCCESS)
    ret = zeMemAllocHost(gpu->context, &host, offs_size, RTE_PGSIZE_4K,
                         (void**)&sc->data_offs);
  if (ret == ZE_RESULT_SUCCESS)
    ret = zeModuleCreate(gpu->context, gpu->device, &module, &sc->module, NULL);
  if (ret == ZE_RESULT_SUCCESS) ret = zeKernelCreate(sc->module, &kernel, &sc->kernel);
  if (ret == ZE_RESULT_SUCCESS)
    ret = zeKernelSetGroupSize(sc->kernel, MT_GPU_SCATTER_GROUP, 1, 1);
  if (ret == ZE_RESULT_SUCCESS)
    ret = zeCommandListCreateImmediate(gpu->context, gpu->device, &queue, &sc->list);
  if (ret != ZE_RESULT_SUCCESS) {
    err("%s, fail 0x%x\n", __func__, ret);
    mt_gpu_scatter_free(sc);
    return NULL;
  }
  memset(sc->table, 0, table_size);
  memset(sc->data_offs, 0, offs_size);
  memcpy(sc->data_offs, data_offs, sizeof(*data_offs) * pkts);
  for (uint32_t i = 0; i < frames_cnt; i++) mt_gpu_scatter_release(sc, i);
  return sc;
}

struct mt_gpu_scatter_pkt* mt_gpu_scatter_pkts(struct mt_gpu_scatter* sc,
                                               uint32_t frame) {
  return &sc->table[(size_t)frame * sc->pkts];
}

void mt_gpu_scatter_release(struct mt_gpu_scatter* sc, uint32_t frame) {
  mt_gpu_scatter_pkts(sc, frame)[sc->mark_pkt].len = 0;
  *(volatile uint64_t*)(sc->frames + frame * sc->frame_stride + sc->mark_off) = sc->mark;
  rte_wmb();
}

int mt_gpu_scatter_run(struct mt_gpu_scatter* sc, uint32_t frame) {
  struct mt_gpu_scatter_pkt* pkts = mt_gpu_scatter_pkts(sc, frame);
  uint8_t* addr = sc->frames + frame * sc->frame_stride;
  void* dev = mtl_gpu_device_ptr(sc->gpu, addr);
  ze_group_count_t groups = {sc->pkts / MT_GPU_SCATTER_GROUP, 1, 1};

  if (!dev) return -EINVAL;
  /* The GPU driver moves the frames when its memory is full, and VFIO does not follow.
   * Then the packet came and the mark is still there. The read of the BAR also cannot
   * pass the writes of the NIC before it. */
  uint64_t mark = *(volatile uint64_t*)(addr + sc->mark_off);
  if (pkts[sc->mark_pkt].len && (mark == sc->mark)) {
    if (!sc->moved)
      err("%s, the pixels are not in the frame. If this repeats, the GPU memory is full "
          "and "
          "the driver moved the frames: free the session\n",
          __func__);
    sc->moved = true;
    return -EFAULT;
  }

  mt_pthread_mutex_lock(&sc->mutex);
  ze_result_t ret = zeKernelSetArgumentValue(sc->kernel, 0, sizeof(dev), &dev);
  if (ret == ZE_RESULT_SUCCESS)
    ret = zeKernelSetArgumentValue(sc->kernel, 1, sizeof(pkts), &pkts);
  if (ret == ZE_RESULT_SUCCESS)
    ret = zeKernelSetArgumentValue(sc->kernel, 2, sizeof(sc->data_offs), &sc->data_offs);
  if (ret == ZE_RESULT_SUCCESS)
    ret = zeCommandListAppendLaunchKernel(sc->list, sc->kernel, &groups, NULL, 0, NULL);
  mt_pthread_mutex_unlock(&sc->mutex);
  if (ret != ZE_RESULT_SUCCESS) {
    err("%s, fail 0x%x\n", __func__, ret);
    return -EIO;
  }
  return 0;
}

#else /* MTL_HAS_LEVEL_ZERO */

int mtl_gpu_list(void) {
  err("%s, built without Level Zero\n", __func__);
  return -ENOTSUP;
}

mtl_gpu_handle mtl_gpu_init(uint32_t driver_index, uint32_t device_index) {
  err("%s, driver %u device %u, built without Level Zero\n", __func__, driver_index,
      device_index);
  return NULL;
}

int mtl_gpu_uninit(mtl_gpu_handle gpu) {
  MTL_MAY_UNUSED(gpu);
  return -ENOTSUP;
}

void* mtl_gpu_ze_driver(mtl_gpu_handle gpu) {
  MTL_MAY_UNUSED(gpu);
  return NULL;
}

void* mtl_gpu_ze_device(mtl_gpu_handle gpu) {
  MTL_MAY_UNUSED(gpu);
  return NULL;
}

void* mtl_gpu_ze_context(mtl_gpu_handle gpu) {
  MTL_MAY_UNUSED(gpu);
  return NULL;
}

void* mtl_gpu_malloc_shared(mtl_gpu_handle gpu, size_t size) {
  MTL_MAY_UNUSED(gpu);
  err("%s, %" PRIu64 " bytes, built without Level Zero\n", __func__, size);
  return NULL;
}

void* mtl_gpu_malloc_device(mtl_gpu_handle gpu, size_t size) {
  MTL_MAY_UNUSED(gpu);
  err("%s, %" PRIu64 " bytes, built without Level Zero\n", __func__, size);
  return NULL;
}

void* mtl_gpu_device_ptr(mtl_gpu_handle gpu, const void* addr) {
  MTL_MAY_UNUSED(gpu);
  MTL_MAY_UNUSED(addr);
  return NULL;
}

void mtl_gpu_free(mtl_gpu_handle gpu, void* addr) {
  MTL_MAY_UNUSED(gpu);
  MTL_MAY_UNUSED(addr);
}

struct mt_gpu_scatter* mt_gpu_scatter_create(mtl_gpu_handle gpu, void* frames,
                                             size_t frame_stride, size_t frame_size,
                                             uint32_t frames_cnt, uint32_t pkts,
                                             const uint32_t* data_offs) {
  MTL_MAY_UNUSED(gpu);
  MTL_MAY_UNUSED(frames);
  MTL_MAY_UNUSED(frame_stride);
  MTL_MAY_UNUSED(frame_size);
  MTL_MAY_UNUSED(frames_cnt);
  MTL_MAY_UNUSED(pkts);
  MTL_MAY_UNUSED(data_offs);
  return NULL;
}

void mt_gpu_scatter_free(struct mt_gpu_scatter* sc) {
  MTL_MAY_UNUSED(sc);
}

struct mt_gpu_scatter_pkt* mt_gpu_scatter_pkts(struct mt_gpu_scatter* sc,
                                               uint32_t frame) {
  MTL_MAY_UNUSED(sc);
  MTL_MAY_UNUSED(frame);
  return NULL;
}

void mt_gpu_scatter_release(struct mt_gpu_scatter* sc, uint32_t frame) {
  MTL_MAY_UNUSED(sc);
  MTL_MAY_UNUSED(frame);
}

int mt_gpu_scatter_run(struct mt_gpu_scatter* sc, uint32_t frame) {
  MTL_MAY_UNUSED(sc);
  MTL_MAY_UNUSED(frame);
  return -ENOTSUP;
}

#endif /* MTL_HAS_LEVEL_ZERO */
