/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "mt_ptp_shared_memory.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <rte_cycles.h>
#include <rte_pause.h>
#include <rte_per_lcore.h>
#include <rte_spinlock.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mt_log.h"
#include "mt_mem.h"

#ifdef WINDOWSENV
/* clang-format off */
#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>
/* clang-format on */

static const GUID mt_netuio_if_guid = {
    0x08336f60, 0x0679, 0x4c6c, {0x85, 0xd2, 0xae, 0x7c, 0xed, 0x65, 0xff, 0xf7}};

#define MT_IOCTL_NETUIO_MAP_HW_INTO_USERSPACE \
  CTL_CODE(FILE_DEVICE_NETWORK, 51, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

#pragma pack(push, 8)
struct mt_netuio_mem_region {
  UINT64 size;
  LARGE_INTEGER phys_addr;
  PVOID virt_addr;
  PVOID user_mapped_virt_addr;
};
struct mt_netuio_device_info {
  struct mt_netuio_mem_region hw[6];
};
#pragma pack(pop)

typedef HDEVINFO(WINAPI* pfn_SetupDiGetClassDevsA)(const GUID*, PCSTR, HWND, DWORD);
typedef BOOL(WINAPI* pfn_SetupDiEnumDeviceInterfaces)(HDEVINFO, PSP_DEVINFO_DATA,
                                                      const GUID*, DWORD,
                                                      PSP_DEVICE_INTERFACE_DATA);
typedef BOOL(WINAPI* pfn_SetupDiGetDeviceInterfaceDetailA)(
    HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_A, DWORD,
    PDWORD, PSP_DEVINFO_DATA);
typedef BOOL(WINAPI* pfn_SetupDiDestroyDeviceInfoList)(HDEVINFO);
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MT_PTP_SHARED_MEMORY_PCI_DEVICES_DIR
#define MT_PTP_SHARED_MEMORY_PCI_DEVICES_DIR "/sys/bus/pci/devices"
#endif
#endif

#define MT_PTP_SHARED_MEMORY_READ_TRIES (64)
/* each thread reads the page again after this time, and extrapolates its anchor before */
#define MT_PTP_SHARED_MEMORY_REFRESH_NS (5ull * 1000 * 1000)
/* a new anchor up to this much behind the last time is a servo correction, not a step */
#define MT_PTP_SHARED_MEMORY_MONO_NS (10ull * 1000)
#define MT_PTP_SHARED_MEMORY_AHEAD_NS (1000ll * 1000)

_Static_assert(sizeof(struct mt_ptp_shared_memory_page) == 96, "the page is 96 bytes");
_Static_assert(offsetof(struct mt_ptp_shared_memory_page, seq) == 12, "seq at 12");
_Static_assert(offsetof(struct mt_ptp_shared_memory_page, guest_tsc) == 16,
               "guest_tsc at 16");
_Static_assert(offsetof(struct mt_ptp_shared_memory_page, ns_per_tsc) == 32,
               "ns_per_tsc at 32");
_Static_assert(offsetof(struct mt_ptp_shared_memory_page, gm_id) == 72, "gm_id at 72");
_Static_assert(offsetof(struct mt_ptp_shared_memory_page, utc_offset) == 82,
               "utc_offset at 82");
_Static_assert(offsetof(struct mt_ptp_shared_memory_page, tsc_offset) == 88,
               "tsc_offset at 88");

struct mt_ptp_shared_memory_ctx {
  const volatile struct mt_ptp_shared_memory_page* page;
  uint64_t id; /* the key of the anchor of a thread */
  void* map;
  size_t map_size;
  /* the last good sample: one writer at a time fills the slot that good_gen does not
   * name, then moves good_gen to it */
  rte_spinlock_t good_lock;
  _Atomic uint32_t good_gen;
  struct mt_ptp_shared_memory_page good[2];
  _Atomic uint32_t fallbacks;
#ifdef WINDOWSENV
  HANDLE claim;
  HANDLE dev_handle;
  HMODULE setupapi_mod;
#endif
};

static bool page_valid(const struct mt_ptp_shared_memory_page* pg) {
  /* a rate of 10 ns per tick or more is a TSC below 100 MHz */
  return pg->magic == MT_PTP_SHARED_MEMORY_MAGIC &&
         pg->version == MT_PTP_SHARED_MEMORY_VERSION && pg->ns_per_tsc > 0.0 &&
         pg->ns_per_tsc < 10.0 && pg->ptp_ns;
}

static bool page_read(const volatile struct mt_ptp_shared_memory_page* pg,
                      struct mt_ptp_shared_memory_page* out) {
  const volatile uint64_t* src = (const volatile uint64_t*)pg;
  uint64_t* dst = (uint64_t*)out;

  for (int tries = 0; tries < MT_PTP_SHARED_MEMORY_READ_TRIES; tries++) {
    uint32_t s1 = __atomic_load_n(&pg->seq, __ATOMIC_ACQUIRE);
    if (!(s1 & 1u)) {
      for (size_t i = 0; i < sizeof(*out) / sizeof(uint64_t); i++) dst[i] = src[i];
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      uint32_t s2 = __atomic_load_n(&pg->seq, __ATOMIC_RELAXED);
      if (s1 == s2) return page_valid(out);
    }
    rte_pause();
  }
  return false;
}

struct page_anchor {
  uint64_t ctx_id;
  uint64_t guest_tsc;
  uint64_t ptp_ns;
  double ns_per_tsc;
  uint64_t next_refresh_tsc;
  uint64_t last_ns;
};

/* two slots, so the two ports of one thread do not take the slot of each other */
static RTE_DEFINE_PER_LCORE(struct page_anchor, page_anchors[2]);
static _Atomic uint64_t page_ctx_ids;

static uint64_t page_extrapolate(uint64_t guest_tsc, uint64_t ptp_ns, double ns_per_tsc,
                                 uint64_t now_tsc) {
  int64_t dt_tsc = (int64_t)(now_tsc - guest_tsc);
  int64_t delta_ns = (int64_t)llround((double)dt_tsc * ns_per_tsc);

  if (delta_ns < 0 && (uint64_t)(-delta_ns) >= ptp_ns) return ptp_ns;
  return (uint64_t)((int64_t)ptp_ns + delta_ns);
}

static void page_good_put(struct mt_ptp_shared_memory_ctx* ctx,
                          const struct mt_ptp_shared_memory_page* s) {
  uint32_t gen = atomic_load_explicit(&ctx->good_gen, memory_order_acquire);

  if (ctx->good[gen & 1].seq == s->seq) return;
  if (!rte_spinlock_trylock(&ctx->good_lock)) return;
  gen = atomic_load_explicit(&ctx->good_gen, memory_order_relaxed);
  if (ctx->good[gen & 1].seq != s->seq) {
    ctx->good[(gen + 1) & 1] = *s;
    atomic_store_explicit(&ctx->good_gen, gen + 1, memory_order_release);
  }
  rte_spinlock_unlock(&ctx->good_lock);
}

/* a writer publishes only a new page, so the generation is stable within a few tries */
static void page_good_get(struct mt_ptp_shared_memory_ctx* ctx,
                          struct mt_ptp_shared_memory_page* out) {
  uint32_t gen;

  do {
    gen = atomic_load_explicit(&ctx->good_gen, memory_order_acquire);
    *out = ctx->good[gen & 1];
    atomic_thread_fence(memory_order_acquire);
  } while (atomic_load_explicit(&ctx->good_gen, memory_order_relaxed) != gen);
}

static void page_anchor_refresh(struct mt_ptp_shared_memory_ctx* ctx,
                                struct page_anchor* a, uint64_t now_tsc) {
  struct mt_ptp_shared_memory_page s;
  bool own = a->ctx_id == ctx->id;

  if (page_read(ctx->page, &s)) {
    page_good_put(ctx, &s);
  } else {
    atomic_fetch_add_explicit(&ctx->fallbacks, 1, memory_order_relaxed);
    if (own) {
      a->next_refresh_tsc =
          now_tsc + (uint64_t)(MT_PTP_SHARED_MEMORY_REFRESH_NS / a->ns_per_tsc);
      return;
    }
    page_good_get(ctx, &s);
  }
  if (!own) a->last_ns = 0;
  a->ctx_id = ctx->id;
  a->guest_tsc = s.guest_tsc;
  a->ptp_ns = s.ptp_ns;
  a->ns_per_tsc = s.ns_per_tsc;
  a->next_refresh_tsc =
      now_tsc + (uint64_t)(MT_PTP_SHARED_MEMORY_REFRESH_NS / s.ns_per_tsc);
}

static uint64_t page_now_tsc(struct mt_ptp_shared_memory_ctx* ctx, uint64_t now_tsc) {
  struct page_anchor* a = &RTE_PER_LCORE(page_anchors)[ctx->id & 1];

  if (a->ctx_id != ctx->id || (int64_t)(now_tsc - a->next_refresh_tsc) >= 0)
    page_anchor_refresh(ctx, a, now_tsc);
  uint64_t ns = page_extrapolate(a->guest_tsc, a->ptp_ns, a->ns_per_tsc, now_tsc);
  if (ns < a->last_ns && a->last_ns - ns < MT_PTP_SHARED_MEMORY_MONO_NS) ns = a->last_ns;
  a->last_ns = ns;
  return ns;
}

bool mt_ptp_shared_memory_stale(const struct mt_ptp_shared_memory_page* s,
                                uint64_t now_tsc, int64_t* age_ns) {
  int64_t age = llround((double)(int64_t)(now_tsc - s->guest_tsc) * s->ns_per_tsc);

  *age_ns = age;
  if (age > (int64_t)MT_PTP_SHARED_MEMORY_STALE_NS) {
    warn("%s, page sample %" PRId64 " ms old, the host writes no more\n", __func__,
         age / 1000000);
    return true;
  }
  if (age < -MT_PTP_SHARED_MEMORY_AHEAD_NS) {
    warn("%s, page sample %" PRId64
         " ms ahead of the TSC, of an earlier boot of the VM\n",
         __func__, -age / 1000000);
    return true;
  }
  return false;
}

static struct mt_ptp_shared_memory_ctx* page_open(const volatile void* page,
                                                  size_t size) {
  struct mt_ptp_shared_memory_page s;
  int64_t age_ns;

  if (!page || size < sizeof(s)) return NULL;
  if (!page_read(page, &s)) return NULL;
  /* the TSC after the read: a pause between the two must not make a new page look ahead
   */
  if (mt_ptp_shared_memory_stale(&s, rte_rdtsc(), &age_ns)) return NULL;
  struct mt_ptp_shared_memory_ctx* ctx = mt_zmalloc(sizeof(*ctx));
  if (!ctx) return NULL;
  ctx->page = page;
  ctx->id = atomic_fetch_add_explicit(&page_ctx_ids, 1, memory_order_relaxed) + 1;
  rte_spinlock_init(&ctx->good_lock);
  ctx->good[0] = s;
  return ctx;
}

#ifdef WINDOWSENV
static bool str_contains_ci(const char* haystack, const char* needle) {
  size_t nlen = strlen(needle);
  if (!nlen) return true;
  for (const char* p = haystack; *p; p++) {
    size_t i = 0;
    while (i < nlen && p[i] &&
           tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
      i++;
    if (i == nlen) return true;
  }
  return false;
}

static struct mt_ptp_shared_memory_ctx* page_open_netuio(
    HDEVINFO dev_info, pfn_SetupDiGetDeviceInterfaceDetailA get_detail,
    SP_DEVICE_INTERFACE_DATA* if_data) {
  struct mt_ptp_shared_memory_ctx* ctx = NULL;
  DWORD req_size = 0;

  get_detail(dev_info, if_data, NULL, 0, &req_size, NULL);
  if (req_size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A)) return NULL;
  PSP_DEVICE_INTERFACE_DETAIL_DATA_A detail = mt_zmalloc(req_size);
  if (!detail) return NULL;
  detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
  if (!get_detail(dev_info, if_data, detail, req_size, NULL, NULL) ||
      !str_contains_ci(detail->DevicePath, "ven_1af4&dev_1110")) {
    mt_free(detail);
    return NULL;
  }

  HANDLE h = CreateFileA(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    warn("%s, open %s fail %lu\n", __func__, detail->DevicePath, GetLastError());
    mt_free(detail);
    return NULL;
  }

  struct mt_netuio_device_info hw_info;
  DWORD bytes_ret = 0;
  memset(&hw_info, 0, sizeof(hw_info));
  if (!DeviceIoControl(h, MT_IOCTL_NETUIO_MAP_HW_INTO_USERSPACE, NULL, 0, &hw_info,
                       sizeof(hw_info), &bytes_ret, NULL)) {
    warn("%s, map %s fail %lu\n", __func__, detail->DevicePath, GetLastError());
  } else {
    /* the shared memory of ivshmem-plain is BAR 2 */
    ctx = page_open(hw_info.hw[2].user_mapped_virt_addr, (size_t)hw_info.hw[2].size);
    if (ctx) {
      ctx->dev_handle = h;
      info("%s, %s, BAR 2 %" PRIu64 " bytes\n", __func__, detail->DevicePath,
           (uint64_t)hw_info.hw[2].size);
    } else {
      warn("%s, %s has no valid page\n", __func__, detail->DevicePath);
    }
  }
  if (!ctx) CloseHandle(h);
  mt_free(detail);
  return ctx;
}

static struct mt_ptp_shared_memory_ctx* page_open_device(void) {
  HMODULE mod = LoadLibraryA("setupapi.dll");
  if (!mod) return NULL;

  pfn_SetupDiGetClassDevsA get_devs =
      (pfn_SetupDiGetClassDevsA)(void*)GetProcAddress(mod, "SetupDiGetClassDevsA");
  pfn_SetupDiEnumDeviceInterfaces enum_if =
      (pfn_SetupDiEnumDeviceInterfaces)(void*)GetProcAddress(
          mod, "SetupDiEnumDeviceInterfaces");
  pfn_SetupDiGetDeviceInterfaceDetailA get_detail =
      (pfn_SetupDiGetDeviceInterfaceDetailA)(void*)GetProcAddress(
          mod, "SetupDiGetDeviceInterfaceDetailA");
  pfn_SetupDiDestroyDeviceInfoList destroy =
      (pfn_SetupDiDestroyDeviceInfoList)(void*)GetProcAddress(
          mod, "SetupDiDestroyDeviceInfoList");
  if (!get_devs || !enum_if || !get_detail || !destroy) {
    FreeLibrary(mod);
    return NULL;
  }

  HDEVINFO dev_info =
      get_devs(&mt_netuio_if_guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
  if (dev_info == INVALID_HANDLE_VALUE) {
    FreeLibrary(mod);
    return NULL;
  }

  struct mt_ptp_shared_memory_ctx* ctx = NULL;
  SP_DEVICE_INTERFACE_DATA if_data;
  memset(&if_data, 0, sizeof(if_data));
  if_data.cbSize = sizeof(if_data);
  for (DWORD idx = 0; !ctx && enum_if(dev_info, NULL, &mt_netuio_if_guid, idx, &if_data);
       idx++)
    ctx = page_open_netuio(dev_info, get_detail, &if_data);

  destroy(dev_info);
  if (ctx)
    ctx->setupapi_mod = mod;
  else
    FreeLibrary(mod);
  return ctx;
}

/* NetUIO keeps one user mapping for each device: a second handle that maps it takes the
 * place of the first, and the first close then unmaps the page of the other. The claim is
 * that the named object exists, not that a thread owns it: any thread can release it, and
 * Windows removes it when the process ends in any way. */
static int page_claim(HANDLE* claim) {
  SetLastError(ERROR_SUCCESS);
  HANDLE h = CreateMutexA(NULL, FALSE, MT_PTP_SHARED_MEMORY_CLAIM_NAME);
  DWORD win_err = GetLastError();

  if (h && win_err != ERROR_ALREADY_EXISTS) {
    *claim = h;
    return 0;
  }
  if (h) CloseHandle(h);
  /* access denied: the object of another user exists */
  if (h || win_err == ERROR_ACCESS_DENIED) {
    err("%s, another MTL instance on this machine uses the ivshmem device, only one "
        "can\n",
        __func__);
    return -EBUSY;
  }
  err("%s, create %s fail %lu\n", __func__, MT_PTP_SHARED_MEMORY_CLAIM_NAME, win_err);
  return -EIO;
}
#else
static long page_sysfs_val(const char* bdf, const char* attr) {
  char path[PATH_MAX];
  long val = -1;

  (void)snprintf(path, sizeof(path), "%s/%s/%s", MT_PTP_SHARED_MEMORY_PCI_DEVICES_DIR,
                 bdf, attr);
  FILE* fp = fopen(path, "r");
  if (!fp) return -1;
  if (fscanf(fp, "%li", &val) != 1) val = -1;
  (void)fclose(fp);
  return val;
}

static struct mt_ptp_shared_memory_ctx* page_open_sysfs(const char* bdf) {
  char path[PATH_MAX];
  struct stat st;

  (void)snprintf(path, sizeof(path), "%s/%s/resource2",
                 MT_PTP_SHARED_MEMORY_PCI_DEVICES_DIR, bdf);
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    warn("%s, open %s fail %d\n", __func__, path, errno);
    return NULL;
  }
  if (fstat(fd, &st) < 0 ||
      (size_t)st.st_size < sizeof(struct mt_ptp_shared_memory_page)) {
    close(fd);
    return NULL;
  }
  size_t size = (size_t)st.st_size;
  void* map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (map == MAP_FAILED) {
    warn("%s, mmap %s fail %d\n", __func__, path, errno);
    return NULL;
  }

  struct mt_ptp_shared_memory_ctx* ctx = page_open(map, size);
  if (!ctx) {
    warn("%s, %s has no valid page\n", __func__, path);
    munmap(map, size);
    return NULL;
  }
  ctx->map = map;
  ctx->map_size = size;
  info("%s, %s, %zu bytes\n", __func__, path, size);
  return ctx;
}

static struct mt_ptp_shared_memory_ctx* page_open_device(void) {
  struct mt_ptp_shared_memory_ctx* ctx = NULL;
  struct dirent* ent;
  DIR* dir = opendir(MT_PTP_SHARED_MEMORY_PCI_DEVICES_DIR);

  if (!dir) return NULL;
  while (!ctx && (ent = readdir(dir))) {
    if (ent->d_name[0] == '.') continue;
    if (page_sysfs_val(ent->d_name, "vendor") != 0x1af4) continue;
    if (page_sysfs_val(ent->d_name, "device") != 0x1110) continue;
    ctx = page_open_sysfs(ent->d_name);
  }
  closedir(dir);
  return ctx;
}
#endif

int mt_ptp_shared_memory_open(struct mt_ptp_shared_memory_ctx** out) {
#ifdef WINDOWSENV
  HANDLE claim;
  int ret = page_claim(&claim);
  if (ret < 0) return ret;
#endif
  struct mt_ptp_shared_memory_ctx* ctx = page_open_device();
  if (!ctx) {
    err("%s, no ivshmem device with a valid ptp page\n", __func__);
#ifdef WINDOWSENV
    CloseHandle(claim);
#endif
    return -ENODEV;
  }
#ifdef WINDOWSENV
  ctx->claim = claim;
#endif
  *out = ctx;
  return 0;
}

void mt_ptp_shared_memory_close(struct mt_ptp_shared_memory_ctx* ctx) {
  if (!ctx) return;
#ifdef WINDOWSENV
  if (ctx->dev_handle) CloseHandle(ctx->dev_handle);
  if (ctx->setupapi_mod) FreeLibrary(ctx->setupapi_mod);
  if (ctx->claim) CloseHandle(ctx->claim); /* after the unmap */
#else
  if (ctx->map) munmap(ctx->map, ctx->map_size);
#endif
  mt_free(ctx);
}

uint64_t mt_ptp_shared_memory_now(struct mt_ptp_shared_memory_ctx* ctx) {
  return page_now_tsc(ctx, rte_rdtsc());
}

bool mt_ptp_shared_memory_snapshot(const struct mt_ptp_shared_memory_ctx* ctx,
                                   struct mt_ptp_shared_memory_page* out) {
  return page_read(ctx->page, out);
}

uint32_t mt_ptp_shared_memory_take_fallbacks(struct mt_ptp_shared_memory_ctx* ctx) {
  return atomic_exchange_explicit(&ctx->fallbacks, 0, memory_order_relaxed);
}
