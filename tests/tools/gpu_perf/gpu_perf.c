/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Measures how ST 2110-20 frames get to a GPU kernel:
 *   copy: the CPU copies each packet to a host frame, the GPU copies the frame to VRAM
 *   host: the NIC writes the pixels to the host frame, the GPU copies the frame to VRAM
 *   gpu:  the NIC writes the pixels to VRAM
 * and what the kernel does with them. --tx sends frames that the receiver can check.
 *
 * One thread gives the work of all sessions to the GPU: the copies to a copy engine, the
 * kernels to the compute engine.
 */

#include <arpa/inet.h>
#include <getopt.h>
#include <inttypes.h>
#include <level_zero/ze_api.h>
#include <mtl/mtl_gpu_api.h>
#include <mtl/st30_pipeline_api.h>
#include <mtl/st_pipeline_api.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "reference.h"

#define MAX_SESSIONS 96
#define LAT_BINS 100000 /* us */
#define TX_FRAMES 3
#define SLOTS 3 /* at most, the frames of a session that the GPU has at one time */
#define SPIRV_MAGIC 0x07230203
#define HUGE_2M ((size_t)2 << 20)

enum path { PATH_COPY, PATH_HOST, PATH_GPU };
static const char* const path_names[] = {"copy", "host", "gpu"};
static const char* const work_names[WORK_MAX] = {"none", "csc", "hdr2sdr", "denoise",
                                                 "tile"};

struct cfg {
  bool tx;
  int ports; /* session i uses port i % ports */
  char port[MTL_PORT_MAX][MTL_PORT_MAX_LEN];
  uint8_t sip[MTL_PORT_MAX][MTL_IP_ADDR_LEN], ip[MTL_PORT_MAX][MTL_IP_ADDR_LEN];
  int sessions, width, height, seconds, warmup, udp_port, quota, frames, check, log, numa;
  enum st_fps fps;
  enum st20_packing packing;
  enum path path;
  enum work work;
  const char* lcores;
  const char* kernels;
  const char* dump;
  const char* gate;
};

enum slot_state { SLOT_COPY, SLOT_KERNEL, SLOT_READ };

/* a frame on its way through the GPU */
struct slot {
  enum slot_state state;
  struct st_frame* f; /* NULL: the session has it back */
  bool complete;
  uint64_t ready_ns; /* the last packet of the frame came */
  void* in;          /* the frame in VRAM */
  void* vram;        /* copy and host: where the GPU copies it to */
  void* out;
  ze_event_handle_t ev[3]; /* copy, kernel, read back */
};

struct session {
  int idx;
  pthread_t thread;
  bool thread_up;
  st20p_rx_handle rx;
  st20p_tx_handle tx;
  size_t frame_size;
  void* host;     /* host frames of copy and host */
  void* map_addr; /* host: mapped for the NIC */
  mtl_iova_t map_iova;
  size_t map_size;
  ze_event_pool_handle_t evp;
  ze_kernel_handle_t kernel;
  struct slot slot[SLOTS];
  uint32_t head, tail; /* the slots in use */
  /* the times of the frames that rx_ready() reported */
  _Atomic uint64_t ready_ns[64];
  _Atomic uint32_t ready;
  uint32_t taken;
  /* counted while measuring is set */
  _Atomic uint64_t frames;
  uint64_t incomplete, copy_ticks, kernel_ticks, lat_sum_us, lat_max_us;
  uint32_t* lat;
  void* filled[TX_FRAMES];
};

/* one frame at a time: the compare takes longer than a frame */
struct checker {
  pthread_t thread;
  bool thread_up;
  atomic_bool busy;   /* a slot or the thread owns in and out */
  atomic_bool filled; /* the thread owns them */
  void* in;
  void* out;
  size_t frame_size;
  int turn;      /* the session of the next check */
  size_t origin; /* the first pixel of the session of this check in out */
  uint64_t next;
  _Atomic uint64_t checked, bad_in, bad_out;
};

static struct cfg cfg = {
    .sessions = 1,
    .width = 3840,
    .height = 2160,
    .fps = ST_FPS_P59_94,
    .seconds = 10,
    .warmup = 3,
    .udp_port = 21000,
    .frames = 5,
    .packing = ST20_PACKING_BPM,
    .path = PATH_GPU,
    .work = WORK_CSC,
    .kernels = "kernels.spv",
    .log = MTL_LOG_LEVEL_WARNING,
    .numa = -1,
};
static mtl_handle mt;
static mtl_gpu_handle gpu;
static ze_module_handle_t module;
static double tick_ns;
static uint64_t tick_mask;
static atomic_bool stop, measuring;
static _Atomic uint32_t rounds; /* of rx_thread() */
static ze_command_list_handle_t copy_list, kernel_list;
static struct checker chk;
static uint8_t* ref[TX_FRAMES];
static uint32_t* ref_out[TX_FRAMES];

#define ZE(call)                                     \
  do {                                               \
    ze_result_t ze_ret_ = (call);                    \
    if (ze_ret_ != ZE_RESULT_SUCCESS) {              \
      fprintf(stderr, "%s: 0x%x\n", #call, ze_ret_); \
      exit(1);                                       \
    }                                                \
  } while (0)

static void on_signal(int sig) {
  (void)sig;
  stop = true;
}

static int make_refs(size_t size) {
  for (int i = 0; i < TX_FRAMES; i++) {
    ref[i] = malloc(size);
    if (!ref[i]) return -1;
    ref_frame(ref[i], cfg.width, cfg.height, i);
    if (cfg.tx || !cfg.check || cfg.work == WORK_NONE) continue;
    ref_out[i] = ref_result(cfg.work, ref[i], cfg.width, cfg.height);
    if (!ref_out[i]) return -1;
  }
  return 0;
}

static void* tx_thread(void* arg) {
  struct session* s = arg;
  while (!stop) {
    /* the receiver holds the gate: a switch floods the stream of a silent receiver */
    if (cfg.gate && access(cfg.gate, F_OK)) {
      usleep(10000);
      continue;
    }
    struct st_frame* f = st20p_tx_get_frame(s->tx);
    if (!f) continue;
    for (int i = 0; i < TX_FRAMES; i++) {
      if (s->filled[i] == f->addr[0]) break;
      if (s->filled[i]) continue;
      memcpy(f->addr[0], ref[i], s->frame_size);
      s->filled[i] = f->addr[0];
      break;
    }
    st20p_tx_put_frame(s->tx, f);
    s->frames++;
  }
  return NULL;
}

static uint64_t event_ticks(ze_event_handle_t ev) {
  ze_kernel_timestamp_result_t t;
  ZE(zeEventQueryKernelTimestamp(ev, &t));
  return (t.global.kernelEnd - t.global.kernelStart) & tick_mask;
}

static uint64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static int rx_ready(void* priv) {
  struct session* s = priv;
  s->ready_ns[s->ready % 64] = now_ns();
  s->ready++;
  return 0;
}

static bool slot_done(struct slot* sl) {
  ze_result_t ret = zeEventQueryStatus(sl->ev[sl->state]);
  if (ret == ZE_RESULT_NOT_READY) return false;
  ZE(ret);
  return true;
}

static void put_frame(struct session* s, struct slot* sl) {
  if (sl->f) st20p_rx_put_frame(s->rx, sl->f);
  sl->f = NULL;
}

static bool is_tile(void) {
  return cfg.work == WORK_TILE;
}

/* the first pixel of the tile of s */
static void tile_origin(struct session* s, uint32_t* col, uint32_t* row) {
  *col = s->idx % 4 * (cfg.width / 4);
  *row = s->idx / 4 % 4 * (cfg.height / 4);
}

static void start_kernel(struct session* s, struct slot* sl) {
  sl->state = SLOT_KERNEL;
  if (!s->kernel) {
    ZE(zeEventHostSignal(sl->ev[SLOT_KERNEL]));
    return;
  }
  /* 8 pixels for each work-item, 16 x 4 or 16 x 2 of them in a group */
  ze_group_count_t groups = {cfg.width / 128, cfg.height / (is_tile() ? 8 : 4), 1};
  ZE(zeKernelSetArgumentValue(s->kernel, 0, sizeof(sl->in), &sl->in));
  ZE(zeKernelSetArgumentValue(s->kernel, 1, sizeof(sl->out), &sl->out));
  ZE(zeCommandListAppendLaunchKernel(kernel_list, s->kernel, &groups, sl->ev[SLOT_KERNEL],
                                     0, NULL));
}

static void count_frame(struct session* s, struct slot* sl) {
  uint64_t us = (now_ns() - sl->ready_ns) / 1000;

  if (cfg.path != PATH_GPU) s->copy_ticks += event_ticks(sl->ev[SLOT_COPY]);
  if (s->kernel) s->kernel_ticks += event_ticks(sl->ev[SLOT_KERNEL]);
  if (us >= LAT_BINS) us = LAT_BINS - 1;
  s->lat[us]++;
  s->lat_sum_us += us;
  if (us > s->lat_max_us) s->lat_max_us = us;
  s->frames++;
  if (!sl->complete) s->incomplete++;
}

/* the frame and the result, from the memory of the kernel */
static bool start_check(struct session* s, struct slot* sl) {
  if (!cfg.check || !sl->complete || chk.busy || s->idx != chk.turn) return false;
  if (++chk.next < (uint64_t)cfg.check) return false;
  chk.next = 0;
  chk.busy = true;
  chk.turn = (chk.turn + 1) % cfg.sessions;
  chk.origin = 0;
  if (is_tile()) {
    uint32_t col, row;
    tile_origin(s, &col, &row);
    chk.origin = (size_t)row * cfg.width + col;
  }
  sl->state = SLOT_READ;
  if (sl->out)
    ZE(zeCommandListAppendMemoryCopy(copy_list, chk.out, sl->out,
                                     (size_t)cfg.width * cfg.height * 4, NULL, 0, NULL));
  ZE(zeCommandListAppendBarrier(copy_list, NULL, 0, NULL));
  ZE(zeCommandListAppendMemoryCopy(copy_list, chk.in, sl->in, s->frame_size,
                                   sl->ev[SLOT_READ], 0, NULL));
  return true;
}

static void* check_thread(void* arg) {
  (void)arg;
  while (!stop) {
    if (!chk.filled) {
      usleep(200);
      continue;
    }
    int id = *(uint8_t*)chk.in, div = is_tile() ? 4 : 1;
    int w = cfg.width / div, h = cfg.height / div;
    if (id >= TX_FRAMES || memcmp(chk.in, ref[id], chk.frame_size)) {
      chk.bad_in++;
    } else if (cfg.work != WORK_NONE) {
      /* the math of the GPU is not exact: allow some samples */
      if (ref_compare((uint32_t*)chk.out + chk.origin, cfg.width, ref_out[id], w, h) >
          (uint64_t)w * h / 1000)
        chk.bad_out++;
    }
    chk.checked++;
    chk.filled = false;
    chk.busy = false;
  }
  return NULL;
}

static bool take_frame(struct session* s) {
  struct slot* sl = &s->slot[s->head % SLOTS];
  uint32_t max_slots = cfg.frames - 2 < SLOTS ? cfg.frames - 2 : SLOTS;

  /* the NIC needs two frames that the GPU does not have */
  if (s->head - s->tail == max_slots || s->ready == s->taken) return false;
  sl->f = st20p_rx_get_frame(s->rx);
  if (!sl->f) return false;
  sl->ready_ns = s->ready_ns[s->taken++ % 64];
  sl->complete = sl->f->status != ST_FRAME_STATUS_CORRUPTED;
  s->head++;
  if (cfg.path == PATH_GPU) {
    sl->in = mtl_gpu_device_ptr(gpu, sl->f->addr[0]);
    if (!sl->in) {
      fprintf(stderr, "no GPU address of %p\n", sl->f->addr[0]);
      exit(1);
    }
    start_kernel(s, sl);
    return true;
  }
  sl->in = sl->vram;
  sl->state = SLOT_COPY;
  ZE(zeCommandListAppendMemoryCopy(copy_list, sl->in, sl->f->addr[0], s->frame_size,
                                   sl->ev[SLOT_COPY], 0, NULL));
  return true;
}

/* the next step of each frame of s that has a result */
static bool serve(struct session* s) {
  bool busy = false;

  for (uint32_t i = s->tail; i != s->head; i++) {
    struct slot* sl = &s->slot[i % SLOTS];
    if (sl->state != SLOT_COPY || !slot_done(sl)) continue;
    put_frame(s, sl);
    /* the host starts the kernel: one that waits for its copy holds the engine */
    start_kernel(s, sl);
    busy = true;
  }
  while (s->tail != s->head) {
    struct slot* sl = &s->slot[s->tail % SLOTS];
    if (sl->state == SLOT_COPY || !slot_done(sl)) break;
    busy = true;
    if (sl->state == SLOT_KERNEL) {
      if (measuring) {
        count_frame(s, sl);
        if (start_check(s, sl)) break;
      }
    } else {
      chk.filled = true;
    }
    put_frame(s, sl);
    for (int i = 0; i < 3; i++) ZE(zeEventHostReset(sl->ev[i]));
    s->tail++;
  }
  return take_frame(s) || busy;
}

static void* rx_thread(void* arg) {
  struct session* s = arg;

  while (!stop) {
    bool busy = false;
    for (int i = 0; i < cfg.sessions; i++) busy |= serve(&s[i]);
    rounds++;
    if (!busy) usleep(10);
  }
  ZE(zeCommandListHostSynchronize(copy_list, UINT64_MAX));
  ZE(zeCommandListHostSynchronize(kernel_list, UINT64_MAX));
  for (int i = 0; i < cfg.sessions; i++)
    for (; s[i].tail != s[i].head; s[i].tail++)
      put_frame(&s[i], &s[i].slot[s[i].tail % SLOTS]);
  return NULL;
}

/* an audio stream to the sender, so that the switch knows the port of the receiver */
static void* alive_thread(void* arg) {
  while (!stop) {
    struct st30_frame* f = st30p_tx_get_frame(arg);
    if (f)
      st30p_tx_put_frame(arg, f);
    else
      usleep(1000);
  }
  return NULL;
}

static st30p_tx_handle alive_create(int port) {
  struct st30p_tx_ops ops = {0};
  ops.name = "gpu_alive";
  ops.port.num_port = 1;
  memcpy(ops.port.dip_addr[0], cfg.ip[port], MTL_IP_ADDR_LEN);
  snprintf(ops.port.port[0], MTL_PORT_MAX_LEN, "%s", cfg.port[port]);
  ops.port.udp_port[0] = cfg.udp_port - 1;
  ops.port.payload_type = 111;
  ops.fmt = ST30_FMT_PCM16;
  ops.channel = 2;
  ops.sampling = ST30_SAMPLING_48K;
  ops.ptime = ST30_PTIME_1MS;
  ops.framebuff_cnt = 3;
  ops.framebuff_size =
      st30_get_packet_size(ops.fmt, ops.ptime, ops.sampling, ops.channel) * 10;
  return st30p_tx_create(mt, &ops);
}

/* a queue group with flag and, if there is one, with no other engine type */
static uint32_t queue_group(ze_command_queue_group_property_flags_t flag,
                            ze_command_queue_group_property_flags_t not_flag) {
  ze_command_queue_group_properties_t g[16] = {0};
  uint32_t n = 16, found = 0;

  for (int i = 0; i < 16; i++)
    g[i].stype = ZE_STRUCTURE_TYPE_COMMAND_QUEUE_GROUP_PROPERTIES;
  ZE(zeDeviceGetCommandQueueGroupProperties(mtl_gpu_ze_device(gpu), &n, g));
  for (uint32_t i = 0; i < n; i++)
    if (g[i].flags & flag) {
      found = i;
      if (!(g[i].flags & not_flag)) break;
    }
  return found;
}

static ze_command_list_handle_t command_list(uint32_t group) {
  ze_command_list_handle_t cl;
  ze_command_queue_desc_t qd = {.stype = ZE_STRUCTURE_TYPE_COMMAND_QUEUE_DESC,
                                .ordinal = group,
                                .mode = ZE_COMMAND_QUEUE_MODE_ASYNCHRONOUS};
  ZE(zeCommandListCreateImmediate(mtl_gpu_ze_context(gpu), mtl_gpu_ze_device(gpu), &qd,
                                  &cl));
  return cl;
}

static void gpu_open(void) {
  gpu = mtl_gpu_init(0, 0);
  if (!gpu) exit(1);
  ze_device_properties_t prop = {.stype = ZE_STRUCTURE_TYPE_DEVICE_PROPERTIES_1_2};
  ZE(zeDeviceGetProperties(mtl_gpu_ze_device(gpu), &prop));
  tick_ns = 1e9 / prop.timerResolution;
  tick_mask = prop.kernelTimestampValidBits >= 64
                  ? UINT64_MAX
                  : (1ull << prop.kernelTimestampValidBits) - 1;
  copy_list = command_list(queue_group(ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COPY,
                                       ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COMPUTE));
  kernel_list =
      command_list(queue_group(ZE_COMMAND_QUEUE_GROUP_PROPERTY_FLAG_COMPUTE, 0));
  if (cfg.work == WORK_NONE) return;

  FILE* fp = fopen(cfg.kernels, "rb");
  if (!fp) {
    perror(cfg.kernels);
    exit(1);
  }
  fseek(fp, 0, SEEK_END);
  long n = ftell(fp);
  rewind(fp);
  uint8_t* bin = malloc(n);
  if (n < 4 || !bin || fread(bin, 1, n, fp) != (size_t)n) {
    fprintf(stderr, "%s: no kernels\n", cfg.kernels);
    exit(1);
  }
  fclose(fp);
  uint32_t magic;
  memcpy(&magic, bin, sizeof(magic));
  ze_module_desc_t desc = {.stype = ZE_STRUCTURE_TYPE_MODULE_DESC,
                           .format = magic == SPIRV_MAGIC ? ZE_MODULE_FORMAT_IL_SPIRV
                                                          : ZE_MODULE_FORMAT_NATIVE,
                           .inputSize = n,
                           .pInputModule = bin};
  ZE(zeModuleCreate(mtl_gpu_ze_context(gpu), mtl_gpu_ze_device(gpu), &desc, &module,
                    NULL));
  free(bin);
}

static void* gpu_alloc(size_t size) {
  void* p;
  ze_device_mem_alloc_desc_t desc = {.stype = ZE_STRUCTURE_TYPE_DEVICE_MEM_ALLOC_DESC};
  ZE(zeMemAllocDevice(mtl_gpu_ze_context(gpu), &desc, size, HUGE_2M,
                      mtl_gpu_ze_device(gpu), &p));
  return p;
}

static void* host_alloc(size_t size) {
  void* p;
  ze_host_mem_alloc_desc_t desc = {.stype = ZE_STRUCTURE_TYPE_HOST_MEM_ALLOC_DESC};
  ZE(zeMemAllocHost(mtl_gpu_ze_context(gpu), &desc, size, HUGE_2M, &p));
  return p;
}

/* Host memory for the NIC and the GPU. VFIO refuses the memory of zeMemAllocHost(), so
 * the GPU driver imports it, with an extension of the Intel driver. */
static void* host_alloc_nic(size_t size) {
  ze_result_t (*import)(ze_driver_handle_t, void*, size_t);
  void* p = aligned_alloc(HUGE_2M, size);

  if (!p || madvise(p, size, MADV_HUGEPAGE)) {
    perror("host memory");
    exit(1);
  }
  memset(p, 0, size);
  ZE(zeDriverGetExtensionFunctionAddress(
      mtl_gpu_ze_driver(gpu), "zexDriverImportExternalPointer", (void**)&import));
  ZE(import(mtl_gpu_ze_driver(gpu), p, size));
  return p;
}

static void rx_gpu_init(struct session* s, struct session* canvas) {
  ze_context_handle_t ctx = mtl_gpu_ze_context(gpu);
  ze_device_handle_t dev = mtl_gpu_ze_device(gpu);
  ze_event_pool_desc_t epd = {
      .stype = ZE_STRUCTURE_TYPE_EVENT_POOL_DESC,
      .flags = ZE_EVENT_POOL_FLAG_HOST_VISIBLE | ZE_EVENT_POOL_FLAG_KERNEL_TIMESTAMP,
      .count = 3 * SLOTS};

  ZE(zeEventPoolCreate(ctx, &epd, 1, &dev, &s->evp));
  for (uint32_t i = 0; i < SLOTS; i++) {
    struct slot* sl = &s->slot[i];
    for (uint32_t j = 0; j < 3; j++) {
      ze_event_desc_t ed = {.stype = ZE_STRUCTURE_TYPE_EVENT_DESC,
                            .index = i * 3 + j,
                            .signal = ZE_EVENT_SCOPE_FLAG_HOST,
                            .wait = ZE_EVENT_SCOPE_FLAG_HOST};
      ZE(zeEventCreate(s->evp, &ed, &sl->ev[j]));
    }
    if (cfg.path != PATH_GPU) sl->vram = gpu_alloc(s->frame_size);
    if (cfg.work == WORK_NONE) continue;
    /* tile: 16 sessions share a canvas of 4 x 4 tiles for each slot */
    sl->out = is_tile() && s != canvas ? canvas->slot[i].out
                                       : gpu_alloc((size_t)cfg.width * cfg.height * 4);
  }
  if (cfg.work == WORK_NONE) return;

  ze_kernel_desc_t kd = {.stype = ZE_STRUCTURE_TYPE_KERNEL_DESC,
                         .pKernelName = work_names[cfg.work]};
  ZE(zeKernelCreate(module, &kd, &s->kernel));
  ZE(zeKernelSetGroupSize(s->kernel, 16, is_tile() ? 2 : 4, 1));
  uint32_t width = cfg.width, col, row;
  tile_origin(s, &col, &row);
  ZE(zeKernelSetArgumentValue(s->kernel, 2, sizeof(width), &width));
  ZE(zeKernelSetArgumentValue(s->kernel, 3, sizeof(col), &col));
  ZE(zeKernelSetArgumentValue(s->kernel, 4, sizeof(row), &row));
  ZE(zeKernelSetArgumentValue(s->kernel, 5, sizeof(width), &width));
}

static int rx_create(struct session* s) {
  struct st20p_rx_ops ops = {0};
  struct st_ext_frame ext[16] = {0};
  char name[32];
  int port = s->idx % cfg.ports;

  snprintf(name, sizeof(name), "gpu_rx_%d", s->idx);
  ops.name = name;
  ops.priv = s;
  ops.notify_frame_available = rx_ready;
  ops.port.num_port = 1;
  memcpy(ops.port.ip_addr[0], cfg.ip[port], MTL_IP_ADDR_LEN);
  snprintf(ops.port.port[0], MTL_PORT_MAX_LEN, "%s", cfg.port[port]);
  ops.port.udp_port[0] = cfg.udp_port + s->idx;
  ops.port.payload_type = 112;
  ops.width = cfg.width;
  ops.height = cfg.height;
  ops.fps = cfg.fps;
  ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
  ops.output_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  ops.transport_packing = cfg.packing;
  ops.framebuff_cnt = cfg.frames;
  ops.flags = ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  if (cfg.numa >= 0) {
    ops.flags |= ST20P_RX_FLAG_FORCE_NUMA;
    ops.socket_id = cfg.numa;
  }
  if (cfg.path != PATH_COPY) ops.flags |= ST20P_RX_FLAG_HDR_SPLIT;
  if (cfg.path == PATH_GPU) {
    ops.flags |= ST20P_RX_FLAG_USE_GPU_DIRECT_FRAMEBUFFERS;
    ops.gpu_context = gpu;
  } else {
    /* host memory that the GPU can copy from with no staging buffer */
    size_t stride = (s->frame_size + 4095) & ~(size_t)4095;
    s->map_size = (stride * cfg.frames + 2 * HUGE_2M - 1) & ~(HUGE_2M - 1);
    s->host =
        cfg.path == PATH_HOST ? host_alloc_nic(s->map_size) : host_alloc(s->map_size);
    memset(s->host, 0, s->map_size);
    if (cfg.path == PATH_HOST) {
      s->map_iova = mtl_dma_map(mt, s->host, s->map_size);
      if (s->map_iova == MTL_BAD_IOVA) return -1;
      s->map_addr = s->host;
      ext[0].addr[0] = s->host;
      ext[0].iova[0] = s->map_iova;
      ext[0].size = s->map_size;
    } else {
      for (int i = 0; i < cfg.frames; i++) {
        ext[i].addr[0] = (uint8_t*)s->host + i * stride;
        ext[i].iova[0] = (uintptr_t)ext[i].addr[0]; /* only the CPU writes it */
        ext[i].size = s->frame_size;
      }
    }
    ops.ext_frames = ext;
  }
  s->rx = st20p_rx_create(mt, &ops);
  return s->rx ? 0 : -1;
}

static int tx_create(struct session* s) {
  struct st20p_tx_ops ops = {0};
  char name[32];
  int port = s->idx % cfg.ports;

  snprintf(name, sizeof(name), "gpu_tx_%d", s->idx);
  ops.name = name;
  ops.priv = s;
  ops.port.num_port = 1;
  memcpy(ops.port.dip_addr[0], cfg.ip[port], MTL_IP_ADDR_LEN);
  snprintf(ops.port.port[0], MTL_PORT_MAX_LEN, "%s", cfg.port[port]);
  ops.port.udp_port[0] = cfg.udp_port + s->idx;
  ops.port.payload_type = 112;
  ops.width = cfg.width;
  ops.height = cfg.height;
  ops.fps = cfg.fps;
  ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
  ops.input_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  ops.transport_packing = cfg.packing;
  ops.framebuff_cnt = TX_FRAMES;
  ops.flags = ST20P_TX_FLAG_BLOCK_GET;
  if (cfg.numa >= 0) {
    ops.flags |= ST20P_TX_FLAG_FORCE_NUMA;
    ops.socket_id = cfg.numa;
  }
  s->tx = st20p_tx_create(mt, &ops);
  return s->tx ? 0 : -1;
}

/* the time the RX tasklets spent on packets */
static uint64_t rx_work_ns(void) {
  struct mtl_sch_stats st;
  uint64_t sum = 0;
  for (int i = 0; i < mtl_sch_get_count(mt); i++) {
    if (mtl_sch_get_stats(mt, i, &st) < 0) continue;
    for (int j = 0; j < st.nb_tasklets; j++)
      if (!strcmp(st.tasklets[j].name, "rvs_pkt_rx")) sum += st.tasklets[j].work.sum_ns;
  }
  return sum;
}

static uint64_t rx_packets(struct session* s, uint64_t* drops, uint64_t* nombuf) {
  uint64_t sum = 0;
  struct st20_rx_user_stats st;
  for (int i = 0; i < cfg.sessions; i++)
    if (!st20p_rx_get_session_stats(s[i].rx, &st)) sum += st.common.stat_pkts_received;
  *drops = *nombuf = 0;
  for (int i = 0; i < cfg.ports; i++) {
    struct mtl_port_status ps = {0};
    mtl_get_port_stats(mt, i, &ps);
    *drops += ps.rx_hw_dropped_packets + ps.rx_err_packets;
    *nombuf += ps.rx_nombuf_packets;
  }
  return sum;
}

static uint32_t percentile(const uint32_t* bins, uint64_t cnt, double p) {
  uint64_t n = 0;
  for (uint32_t i = 0; i < LAT_BINS; i++) {
    n += bins[i];
    if (n && n >= cnt * p) return i;
  }
  return LAT_BINS;
}

static void rx_measure(struct session* s) {
  uint64_t drops0, drops1, nombuf0, nombuf1, t0 = now_ns();
  uint64_t pkts0 = rx_packets(s, &drops0, &nombuf0), work0 = rx_work_ns();
  fprintf(stderr, "MEASURE\n");
  measuring = true;
  for (int i = 0; i < cfg.seconds && !stop; i++) sleep(1);
  measuring = false;
  double sec = (now_ns() - t0) * 1e-9;
  /* rx_thread() can be in a round that counts */
  for (uint32_t r = rounds; rounds - r < 2 && !stop;) usleep(100);
  uint64_t work = rx_work_ns() - work0, pkts = rx_packets(s, &drops1, &nombuf1) - pkts0;

  uint64_t frames = 0, inc = 0, lat_sum = 0, lat_max = 0, copy = 0, kern = 0;
  uint32_t* lat = calloc(LAT_BINS, sizeof(*lat));
  uint64_t least = UINT64_MAX;
  for (int i = 0; i < cfg.sessions; i++) {
    frames += s[i].frames;
    if (s[i].frames < least) least = s[i].frames;
    inc += s[i].incomplete;
    lat_sum += s[i].lat_sum_us;
    if (s[i].lat_max_us > lat_max) lat_max = s[i].lat_max_us;
    copy += s[i].copy_ticks;
    kern += s[i].kernel_ticks;
    for (int j = 0; j < LAT_BINS; j++) lat[j] += s[i].lat[j];
  }
  double n = frames ? frames : 1;
  printf(
      "{\"path\":\"%s\",\"work\":\"%s\",\"packing\":%d,\"width\":%d,\"height\":%d,"
      "\"sessions\":%d,\"seconds\":%.2f,\"fps\":%.2f,\"fps_min\":%.2f,\"gbps\":%.2f,"
      "\"incomplete\":%" PRIu64 ",\"port_drops\":%" PRIu64 ",\"nombuf\":%" PRIu64
      ",\"checked\":%" PRIu64 ",\"bad_in\":%" PRIu64 ",\"bad_out\":%" PRIu64
      ",\"cpu_ns_per_pkt\":%.1f,\"cpu_core_pct\":%.2f,\"gpu_copy_ms\":%.3f,"
      "\"gpu_kernel_ms\":%.3f,\"copy_busy_pct\":%.1f,\"kernel_busy_pct\":%.1f,\"lat_avg_"
      "us\":%.0f,\"lat_p50_us\":%"
      "u,"
      "\"lat_p99_us\":%u,\"lat_max_us\":%" PRIu64 "}\n",
      path_names[cfg.path], work_names[cfg.work], cfg.packing, cfg.width, cfg.height,
      cfg.sessions, sec, frames / sec / cfg.sessions, least / sec,
      frames * (double)s->frame_size * 8 / sec * 1e-9, inc, drops1 - drops0,
      nombuf1 - nombuf0, chk.checked, chk.bad_in, chk.bad_out,
      pkts ? (double)work / pkts : 0, work / sec * 1e-7, copy * tick_ns * 1e-6 / n,
      kern * tick_ns * 1e-6 / n, copy * tick_ns * 1e-7 / sec, kern * tick_ns * 1e-7 / sec,
      lat_sum / n, percentile(lat, frames, 0.5), percentile(lat, frames, 0.99), lat_max);
  free(lat);
}

/* writes the first output as a PPM image */
static void dump_output(struct session* s) {
  size_t px = (size_t)cfg.width * cfg.height;
  uint32_t* h = host_alloc(px * 4);
  FILE* fp = fopen(cfg.dump, "wb");
  if (!fp) return;
  ZE(zeCommandListAppendMemoryCopy(copy_list, h, s->slot[0].out, px * 4, NULL, 0, NULL));
  ZE(zeCommandListHostSynchronize(copy_list, UINT64_MAX));
  fprintf(fp, "P6\n%d %d\n255\n", cfg.width, cfg.height);
  for (size_t i = 0; i < px; i++) {
    uint8_t c[3] = {h[i] >> 2, h[i] >> 12, h[i] >> 22};
    fwrite(c, 1, 3, fp);
  }
  fclose(fp);
  zeMemFree(mtl_gpu_ze_context(gpu), h);
}

static int find(const char* const* names, int n, const char* v) {
  for (int i = 0; i < n; i++)
    if (!strcmp(names[i], v)) return i;
  fprintf(stderr, "unknown value %s\n", v);
  exit(1);
}

/* a,b,...: calls set for each part, and returns their number */
static int each(char* list, void (*set)(int i, const char* v)) {
  int n = 0;
  char* save;
  for (char* v = strtok_r(list, ",", &save); v; v = strtok_r(NULL, ",", &save)) {
    if (n == MTL_PORT_MAX) {
      fprintf(stderr, "more than %d ports\n", MTL_PORT_MAX);
      exit(1);
    }
    set(n++, v);
  }
  return n;
}

static void set_port(int i, const char* v) {
  snprintf(cfg.port[i], MTL_PORT_MAX_LEN, "%s", v);
}

static void set_addr(uint8_t* ip, const char* v) {
  if (inet_pton(AF_INET, v, ip) == 1) return;
  fprintf(stderr, "not an IPv4 address: %s\n", v);
  exit(1);
}

static void set_sip(int i, const char* v) {
  set_addr(cfg.sip[i], v);
}

static void set_ip(int i, const char* v) {
  set_addr(cfg.ip[i], v);
}

static void usage(void) {
  printf(
      "gpu_perf [--tx] --port BDF[,BDF] --sip IP[,IP] --ip PEER_IP[,PEER_IP]\n"
      "  [--lcores L] [--sessions N: on the ports in turn]\n"
      "  [--width W --height H --fps 25|50|59|60] [--packing bpm|gpm|sl] [--seconds S]\n"
      "  [--warmup S] [--udp_port P] [--gate FILE: the receiver makes it, the sender "
      "sends while it exists] [--quota "
      "MBS_PER_LCORE] [--frames N: 3 to 16] [--log LEVEL]\n"
      "  RX only: [--path copy|host|gpu] [--work none|csc|hdr2sdr|denoise|tile]\n"
      "  [--kernels FILE] [--check N: compare each Nth frame and its result] [--dump "
      "FILE.ppm]\n"
      "  [--numa N: put the sessions on this node, not on the node of the port]\n");
}

static void parse(int argc, char** argv) {
  enum {
    O_TX,
    O_PORT,
    O_SIP,
    O_IP,
    O_LCORES,
    O_SESSIONS,
    O_WIDTH,
    O_HEIGHT,
    O_FPS,
    O_PACKING,
    O_SECONDS,
    O_WARMUP,
    O_UDP,
    O_QUOTA,
    O_FRAMES,
    O_LOG,
    O_PATH,
    O_WORK,
    O_KERNELS,
    O_CHECK,
    O_DUMP,
    O_GATE,
    O_NUMA
  };
  static const struct option opts[] = {
      {"tx", 0, 0, O_TX},           {"port", 1, 0, O_PORT},
      {"sip", 1, 0, O_SIP},         {"ip", 1, 0, O_IP},
      {"lcores", 1, 0, O_LCORES},   {"sessions", 1, 0, O_SESSIONS},
      {"width", 1, 0, O_WIDTH},     {"height", 1, 0, O_HEIGHT},
      {"fps", 1, 0, O_FPS},         {"packing", 1, 0, O_PACKING},
      {"seconds", 1, 0, O_SECONDS}, {"warmup", 1, 0, O_WARMUP},
      {"udp_port", 1, 0, O_UDP},    {"quota", 1, 0, O_QUOTA},
      {"frames", 1, 0, O_FRAMES},   {"log", 1, 0, O_LOG},
      {"path", 1, 0, O_PATH},       {"work", 1, 0, O_WORK},
      {"kernels", 1, 0, O_KERNELS}, {"check", 1, 0, O_CHECK},
      {"dump", 1, 0, O_DUMP},       {"gate", 1, 0, O_GATE},
      {"numa", 1, 0, O_NUMA},       {0}};
  static const char* const packings[] = {"bpm", "gpm", "sl"};
  int c, sips = 0, ips = 0;
  while ((c = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
    switch (c) {
      case O_TX:
        cfg.tx = true;
        break;
      case O_PORT:
        cfg.ports = each(optarg, set_port);
        break;
      case O_SIP:
        sips = each(optarg, set_sip);
        break;
      case O_IP:
        ips = each(optarg, set_ip);
        break;
      case O_LCORES:
        cfg.lcores = optarg;
        break;
      case O_SESSIONS:
        cfg.sessions = atoi(optarg);
        break;
      case O_WIDTH:
        cfg.width = atoi(optarg);
        break;
      case O_HEIGHT:
        cfg.height = atoi(optarg);
        break;
      case O_FPS:
        cfg.fps = atoi(optarg) == 25   ? ST_FPS_P25
                  : atoi(optarg) == 50 ? ST_FPS_P50
                  : atoi(optarg) == 60 ? ST_FPS_P60
                                       : ST_FPS_P59_94;
        break;
      case O_PACKING:
        cfg.packing = find(packings, 3, optarg);
        break;
      case O_SECONDS:
        cfg.seconds = atoi(optarg);
        break;
      case O_WARMUP:
        cfg.warmup = atoi(optarg);
        break;
      case O_UDP:
        cfg.udp_port = atoi(optarg);
        break;
      case O_QUOTA:
        cfg.quota = atoi(optarg);
        break;
      case O_FRAMES:
        cfg.frames = atoi(optarg);
        break;
      case O_LOG:
        cfg.log = atoi(optarg);
        break;
      case O_PATH:
        cfg.path = find(path_names, 3, optarg);
        break;
      case O_WORK:
        cfg.work = find(work_names, WORK_MAX, optarg);
        break;
      case O_KERNELS:
        cfg.kernels = optarg;
        break;
      case O_CHECK:
        cfg.check = atoi(optarg);
        break;
      case O_DUMP:
        cfg.dump = optarg;
        break;
      case O_GATE:
        cfg.gate = optarg;
        break;
      case O_NUMA:
        cfg.numa = atoi(optarg);
        break;
      default:
        usage();
        exit(c == 'h' ? 0 : 1);
    }
  }
  if (!cfg.ports || sips != cfg.ports || ips != cfg.ports || cfg.sessions < cfg.ports ||
      cfg.sessions > MAX_SESSIONS || cfg.frames < 3 || cfg.frames > 16) {
    usage();
    exit(1);
  }
  if (cfg.width < 128 || cfg.width % 128 || cfg.height < 8 || cfg.height % 8) {
    fprintf(stderr, "the kernels need a width of n x 128 and a height of n x 8\n");
    exit(1);
  }
}

int main(int argc, char** argv) {
  static struct session s[MAX_SESSIONS];
  struct mtl_init_params p = {0};
  st30p_tx_handle alive[MTL_PORT_MAX] = {0};
  pthread_t alive_tid[MTL_PORT_MAX] = {0};
  pthread_t gpu_tid = 0;
  int ret = 1;

  parse(argc, argv);
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);

  p.num_ports = cfg.ports;
  for (int i = 0; i < cfg.ports; i++) {
    int queues = (cfg.sessions + cfg.ports - 1 - i) / cfg.ports;
    snprintf(p.port[i], MTL_PORT_MAX_LEN, "%s", cfg.port[i]);
    memcpy(p.sip_addr[i], cfg.sip[i], MTL_IP_ADDR_LEN);
    p.pmd[i] = MTL_PMD_DPDK_USER;
    p.rx_queues_cnt[i] = cfg.tx ? 0 : queues;
    p.tx_queues_cnt[i] = cfg.tx ? queues : 1;
  }
  p.pacing = ST21_TX_PACING_WAY_TSC;
  p.flags = MTL_FLAG_BIND_NUMA | MTL_FLAG_TASKLET_TIME_MEASURE;
  /* the frames and the threads of this tool stay on the node of the sessions */
  if (cfg.numa >= 0) p.flags |= MTL_FLAG_NOT_BIND_PROCESS_NUMA;
  p.log_level = cfg.log;
  p.lcores = (char*)cfg.lcores;
  p.data_quota_mbs_per_sch = cfg.quota;
  size_t frame_size =
      st_frame_size(ST_FRAME_FMT_YUV422RFC4175PG2BE10, cfg.width, cfg.height, false);
  if (!cfg.tx && cfg.path != PATH_COPY) {
    p.nb_rx_hdr_split_queues = (cfg.sessions + cfg.ports - 1) / cfg.ports;
    p.hdr_split_mode = MTL_HDR_SPLIT_ST2110;
    p.hdr_split_slots = (frame_size / 1000 + 1) * cfg.frames;
  }

  if (!cfg.tx) gpu_open();
  if (make_refs(frame_size) < 0) {
    fprintf(stderr, "no memory or thread for the reference frames\n");
    return 1;
  }
  mt = mtl_init(&p);
  if (!mt) return 1;
  if (!cfg.tx && cfg.check) {
    chk.frame_size = frame_size;
    chk.in = host_alloc(frame_size);
    chk.out = host_alloc((size_t)cfg.width * cfg.height * 4);
    if (pthread_create(&chk.thread, NULL, check_thread, NULL)) goto out;
    chk.thread_up = true;
  }
  for (int i = 0; i < cfg.sessions; i++) {
    s[i].idx = i;
    s[i].frame_size = frame_size;
    s[i].lat = calloc(LAT_BINS, sizeof(uint32_t));
    if (!cfg.tx) rx_gpu_init(&s[i], &s[i / 16 * 16]);
    if ((cfg.tx ? tx_create(&s[i]) : rx_create(&s[i])) < 0) {
      fprintf(stderr, "session %d create fail\n", i);
      goto out;
    }
  }
  for (int i = 0; cfg.tx && i < cfg.sessions; i++) {
    if (pthread_create(&s[i].thread, NULL, tx_thread, &s[i])) goto out;
    s[i].thread_up = true;
  }
  if (!cfg.tx) {
    if (pthread_create(&gpu_tid, NULL, rx_thread, s)) {
      gpu_tid = 0;
      goto out;
    }
    for (int i = 0; i < cfg.ports; i++) {
      alive[i] = alive_create(i);
      if (!alive[i]) goto out;
      if (pthread_create(&alive_tid[i], NULL, alive_thread, alive[i])) {
        alive_tid[i] = 0;
        goto out;
      }
    }
  }
  if (mtl_start(mt) < 0) goto out;
  if (!cfg.tx && cfg.gate) {
    FILE* gate = fopen(cfg.gate, "w");
    if (!gate) {
      perror(cfg.gate);
      goto out;
    }
    fclose(gate);
  }
  fprintf(stderr, "READY\n");

  if (cfg.tx) {
    for (int i = 0; i < cfg.seconds && !stop; i++) sleep(1);
  } else {
    /* the measurement starts warmup seconds after the first frame of each session */
    for (int i = 0; i < cfg.sessions && !stop; i++) {
      struct st20_rx_user_stats st = {0};
      for (int t = 0; t < 200 && !stop && !st.common.stat_pkts_received; t++) {
        st20p_rx_get_session_stats(s[i].rx, &st);
        usleep(100000);
      }
    }
    for (int i = 0; i < cfg.warmup && !stop; i++) sleep(1);
    rx_measure(s);
    fflush(stdout);
    fprintf(stderr, "DONE\n");
    /* the sender stops while the port is up */
    if (cfg.gate) unlink(cfg.gate);
    usleep(500000);
  }
  ret = 0;

out:
  stop = true;
  if (!cfg.tx && cfg.gate) unlink(cfg.gate);
  for (int i = 0; i < cfg.sessions; i++) {
    if (s[i].tx) st20p_tx_wake_block(s[i].tx);
    if (s[i].thread_up) pthread_join(s[i].thread, NULL);
  }
  if (gpu_tid) pthread_join(gpu_tid, NULL);
  if (chk.thread_up) pthread_join(chk.thread, NULL);
  for (int i = 0; i < cfg.ports; i++)
    if (alive_tid[i]) pthread_join(alive_tid[i], NULL);
  if (!ret && !cfg.tx && cfg.dump && s->slot[0].out) dump_output(s);
  mtl_stop(mt);
  for (int i = 0; i < cfg.sessions; i++) {
    if (s[i].rx) st20p_rx_free(s[i].rx);
    if (s[i].tx) st20p_tx_free(s[i].tx);
    if (s[i].map_addr) mtl_dma_unmap(mt, s[i].map_addr, s[i].map_iova, s[i].map_size);
  }
  for (int i = 0; i < cfg.ports; i++)
    if (alive[i]) st30p_tx_free(alive[i]);
  mtl_uninit(mt);
  if (gpu) mtl_gpu_uninit(gpu);
  return ret;
}
