/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The host side of MTL_FLAG_PTP_SHARED_MEMORY: reads the PHC of a PF that ptp4l keeps on
 * the grandmaster, and writes the PTP time for the TSC of each VM into the ivshmem page
 * of that VM, as doc/design.md section 5.4.3 gives it.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <math.h>
#include <net/if.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "mt_ptp_shared_memory.h"
#include "phc_tracker.h"

_Static_assert(sizeof(struct mt_ptp_shared_memory_page) == 96, "the page of the reader");

#define PAGE_FILE_SIZE \
  ((size_t)1024 * 1024) /* the size of the memory-backend-file of QEMU */
#define MAX_VMS 16
#define KVM_DEBUGFS "/sys/kernel/debug/kvm"

struct ptp_meta {
  pthread_mutex_t lock;
  int64_t gm_offset_ns;
  int64_t path_delay_ns;
  uint8_t gm_id[8];
  uint8_t domain;
  uint8_t slave_locked;
  int16_t utc_offset;
};

/* the guest TSC is (host TSC * ratio >> frac_bits) + offset, from KVM debugfs */
struct vm_tsc {
  int64_t offset;
  uint64_t ratio;
  unsigned int frac_bits;
};

struct vm_slot {
  uint32_t vmid;
  char page_path[128];
  struct mt_ptp_shared_memory_page* page;
  uint32_t seq; /* even: the seq of the last write */
  pid_t pid;
  struct vm_tsc tsc;
  bool has_tsc;
};

static volatile sig_atomic_t g_stop;
static struct ptp_meta g_meta;
static const char* g_uds_path = "/var/run/ptp4l";
static int g_domain;
static unsigned int g_interval_ms = 20;

static void on_sig(int s) {
  (void)s;
  g_stop = 1;
}

static inline uint64_t rdtsc_lfence(void) {
  uint32_t lo, hi;
  __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi)::"memory");
  return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t ts_to_ns(const struct timespec* ts) {
  return (uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec;
}

static int resolve_phc_index(const char* ifname) {
  int sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock < 0) return -1;
  struct ifreq ifr;
  struct ethtool_ts_info info;
  memset(&ifr, 0, sizeof(ifr));
  memset(&info, 0, sizeof(info));
  snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
  info.cmd = ETHTOOL_GET_TS_INFO;
  ifr.ifr_data = (void*)&info;
  int ret = ioctl(sock, SIOCETHTOOL, &ifr);
  close(sock);
  if (ret < 0) return -1;
  return info.phc_index;
}

static bool read_u64(const char* path, bool is_signed, uint64_t* out) {
  FILE* f = fopen(path, "r");
  if (!f) return false;
  int n;
  if (is_signed) {
    long long v = 0;
    n = fscanf(f, "%lld", &v);
    *out = (uint64_t)v;
  } else {
    unsigned long long v = 0;
    n = fscanf(f, "%llu", &v);
    *out = v;
  }
  (void)fclose(f);
  return n == 1;
}

/* the TSC offset and scale of vcpu 0 of the QEMU of the Proxmox VM vmid */
static bool read_vm_tsc(uint32_t vmid, pid_t* pid_out, struct vm_tsc* tsc) {
  char path[sizeof(KVM_DEBUGFS) + 256 + 64];
  snprintf(path, sizeof(path), "/run/qemu-server/%u.pid", vmid);
  uint64_t pid = 0;
  if (!read_u64(path, false, &pid) || !pid) return false;

  char prefix[32];
  snprintf(prefix, sizeof(prefix), "%" PRIu64 "-", pid);
  DIR* d = opendir(KVM_DEBUGFS);
  if (!d) return false;
  struct dirent* ent;
  bool ok = false;
  while (!ok && (ent = readdir(d)) != NULL) {
    if (strncmp(ent->d_name, prefix, strlen(prefix))) continue;
    uint64_t v;
    snprintf(path, sizeof(path), KVM_DEBUGFS "/%s/vcpu0/tsc-offset", ent->d_name);
    if (!read_u64(path, true, &v)) continue;
    tsc->offset = (int64_t)v;
    tsc->ratio = 0;
    tsc->frac_bits = 0;
    /* no such files: the host has no TSC scaling, the guest runs at the host rate */
    snprintf(path, sizeof(path), KVM_DEBUGFS "/%s/vcpu0/tsc-scaling-ratio", ent->d_name);
    if (read_u64(path, false, &v)) {
      tsc->ratio = v;
      snprintf(path, sizeof(path), KVM_DEBUGFS "/%s/vcpu0/tsc-scaling-ratio-frac-bits",
               ent->d_name);
      if (!read_u64(path, false, &v) || v >= 64) continue;
      tsc->frac_bits = (unsigned int)v;
    }
    *pid_out = (pid_t)pid;
    ok = true;
  }
  closedir(d);
  return ok;
}

static uint64_t guest_tsc_of(const struct vm_tsc* tsc, uint64_t host_tsc) {
  uint64_t scaled = host_tsc;
  if (tsc->ratio)
    scaled = (uint64_t)(((unsigned __int128)host_tsc * tsc->ratio) >> tsc->frac_bits);
  return scaled + (uint64_t)tsc->offset;
}

static double guest_ns_per_tsc(const struct vm_tsc* tsc, double host_ns_per_tsc) {
  if (!tsc->ratio) return host_ns_per_tsc;
  return host_ns_per_tsc * ldexp(1.0, (int)tsc->frac_bits) / (double)tsc->ratio;
}

static void parse_clock_id(const char* s, uint8_t out[8]) {
  unsigned int b[8] = {0};
  if (sscanf(s, "%02x%02x%02x.%02x%02x.%02x%02x%02x", &b[0], &b[1], &b[2], &b[3], &b[4],
             &b[5], &b[6], &b[7]) == 8) {
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)b[i];
  }
}

/* the ptp4l state, once a second through pmc */
static void* pmc_thread(void* arg) {
  (void)arg;
  while (!g_stop) {
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "pmc -u -b 0 -d %d -s %s 'GET CURRENT_DATA_SET' 'GET PARENT_DATA_SET' "
             "'GET PORT_DATA_SET' 'GET TIME_PROPERTIES_DATA_SET' 2>/dev/null",
             g_domain, g_uds_path);
    FILE* p = popen(cmd, "r");
    if (p) {
      int64_t off = 0, delay = 0;
      uint8_t gm[8] = {0};
      bool is_slave = false, has_off = false, has_gm = false, has_utc = false;
      int utc_off = 0;
      char line[256];
      while (fgets(line, sizeof(line), p)) {
        double dv;
        char tok[64];
        if (sscanf(line, " offsetFromMaster %lf", &dv) == 1) {
          off = (int64_t)llround(dv);
          has_off = true;
        } else if (sscanf(line, " meanPathDelay %lf", &dv) == 1) {
          delay = (int64_t)llround(dv);
        } else if (sscanf(line, " grandmasterIdentity %63s", tok) == 1) {
          parse_clock_id(tok, gm);
          has_gm = true;
        } else if (sscanf(line, " portState %63s", tok) == 1) {
          if (strcmp(tok, "SLAVE") == 0) is_slave = true;
        } else if (sscanf(line, " currentUtcOffset %d", &utc_off) == 1) {
          has_utc = true;
        }
      }
      pclose(p);
      pthread_mutex_lock(&g_meta.lock);
      if (has_off) {
        g_meta.gm_offset_ns = off;
        g_meta.path_delay_ns = delay;
      }
      if (has_gm) memcpy(g_meta.gm_id, gm, 8);
      if (has_utc) g_meta.utc_offset = (int16_t)utc_off;
      g_meta.domain = (uint8_t)g_domain;
      g_meta.slave_locked = (is_slave && has_off && llabs(off) < 100000) ? 1 : 0;
      pthread_mutex_unlock(&g_meta.lock);
    }
    for (int i = 0; i < 10 && !g_stop; i++) usleep(100000);
  }
  return NULL;
}

/* the closest pair of TSC and clock in 16 reads; the TSC at the middle of the read */
static bool sample_clock_tsc(clockid_t clk, uint64_t* tsc_out, uint64_t* ns_out,
                             uint64_t* width_out) {
  uint64_t best_w = UINT64_MAX;
  struct timespec ts;
  for (int i = 0; i < 16; i++) {
    uint64_t t0 = rdtsc_lfence();
    if (clock_gettime(clk, &ts) != 0) return false;
    uint64_t t1 = rdtsc_lfence();
    if (t1 - t0 < best_w) {
      best_w = t1 - t0;
      *tsc_out = t0 + best_w / 2;
      *ns_out = ts_to_ns(&ts);
    }
  }
  *width_out = best_w;
  return true;
}

/* the seqlock writer: an odd seq while the fields change */
static void page_write(struct vm_slot* s, struct mt_ptp_shared_memory_page* src) {
  struct mt_ptp_shared_memory_page* pg = s->page;

  src->seq = s->seq + 1;
  __atomic_store_n(&pg->seq, s->seq + 1, __ATOMIC_RELAXED);
  atomic_thread_fence(memory_order_release);
  memcpy(pg, src, sizeof(*pg));
  s->seq += 2;
  __atomic_store_n(&pg->seq, s->seq, __ATOMIC_RELEASE);
}

static int open_page(struct vm_slot* s) {
  snprintf(s->page_path, sizeof(s->page_path), "/dev/shm/mtl-ptp-vm%u", s->vmid);
  /* only root (QEMU of Proxmox) may write the time of the VM */
  int fd = open(s->page_path, O_RDWR | O_CREAT, 0600);
  if (fd < 0) {
    fprintf(stderr, "Cannot open %s: %s\n", s->page_path, strerror(errno));
    return -1;
  }
  if (ftruncate(fd, (off_t)PAGE_FILE_SIZE) != 0) {
    fprintf(stderr, "ftruncate %s failed: %s\n", s->page_path, strerror(errno));
    close(fd);
    return -1;
  }
  void* mem = mmap(NULL, PAGE_FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (mem == MAP_FAILED) {
    fprintf(stderr, "mmap %s failed: %s\n", s->page_path, strerror(errno));
    return -1;
  }
  s->page = mem;
  /* a page of an earlier run may be read now: go on from its seq */
  s->seq = __atomic_load_n(&s->page->seq, __ATOMIC_RELAXED) & ~1u;
  struct mt_ptp_shared_memory_page invalid;
  memset(&invalid, 0, sizeof(invalid));
  invalid.vmid = s->vmid;
  page_write(s, &invalid);
  return 0;
}

static void usage(const char* prog) {
  fprintf(stderr,
          "Usage: %s [-d domain] [-s ptp4l_uds] [-i interval_ms] <ifname> <vmid> "
          "[vmid ...]\n",
          prog);
}

int main(int argc, char** argv) {
  int opt;
  while ((opt = getopt(argc, argv, "d:s:i:h")) != -1) {
    switch (opt) {
      case 'd':
        g_domain = atoi(optarg);
        break;
      case 's':
        g_uds_path = optarg;
        break;
      case 'i':
        g_interval_ms = (unsigned int)atoi(optarg);
        break;
      default:
        usage(argv[0]);
        return opt == 'h' ? 0 : 1;
    }
  }
  if (argc - optind < 2 || !g_interval_ms || g_interval_ms > 100) {
    usage(argv[0]);
    return 1;
  }
  const char* ifname = argv[optind];
  int phc_idx = resolve_phc_index(ifname);
  if (phc_idx < 0) {
    fprintf(stderr, "%s has no PHC\n", ifname);
    return 1;
  }
  char ptp_dev[64];
  snprintf(ptp_dev, sizeof(ptp_dev), "/dev/ptp%d", phc_idx);
  int phc_fd = open(ptp_dev, O_RDONLY);
  if (phc_fd < 0) {
    fprintf(stderr, "Cannot open %s: %s\n", ptp_dev, strerror(errno));
    return 1;
  }
  clockid_t phc_clkid = ((~(clockid_t)phc_fd) << 3) | 3;

  int n_vms = 0;
  struct vm_slot vms[MAX_VMS];
  memset(vms, 0, sizeof(vms));
  for (int i = optind + 1; i < argc; i++) {
    uint32_t vmid = (uint32_t)atoi(argv[i]);
    if (!vmid) continue;
    if (n_vms >= MAX_VMS) {
      fprintf(stderr, "More than %d VMs, VM %u gets no page\n", MAX_VMS, vmid);
      continue;
    }
    vms[n_vms].vmid = vmid;
    if (open_page(&vms[n_vms]) < 0) return 1;
    n_vms++;
  }

  (void)signal(SIGINT, on_sig);
  (void)signal(SIGTERM, on_sig);
  pthread_mutex_init(&g_meta.lock, NULL);
  pthread_t pt;
  if (pthread_create(&pt, NULL, pmc_thread, NULL)) {
    fprintf(stderr, "Cannot start the pmc thread\n");
    return 1;
  }

  /* the first rate from CLOCK_MONOTONIC_RAW: a step of the PHC by ptp4l now does not
   * enter it, and the tracker below takes the rate of the PHC in a few seconds */
  uint64_t t0, n0, t1, n1, w;
  if (!sample_clock_tsc(CLOCK_MONOTONIC_RAW, &t0, &n0, &w)) return 1;
  usleep(100000);
  if (!sample_clock_tsc(CLOCK_MONOTONIC_RAW, &t1, &n1, &w)) return 1;
  double ns_per_tsc = (double)(n1 - n0) / (double)(t1 - t0);

  uint64_t tsc, phc;
  if (!sample_clock_tsc(phc_clkid, &tsc, &phc, &w)) return 1;
  struct phc_tracker trk = {.ns_per_tsc = ns_per_tsc};
  phc_tracker_reset(&trk, tsc, phc);

  printf(
      "mtl-ptp-shared-memory-pub started on %s (%s), ns_per_tsc %.12f (%.3f MHz), vms "
      "%d\n",
      ifname, ptp_dev, ns_per_tsc, 1000.0 / ns_per_tsc, n_vms);
  (void)fflush(stdout);

  uint64_t loop = 0;
  double resid_abs_max = 0.0;
  double width_ns_min = 1e9;
  uint64_t last_log_mono = 0;

  while (!g_stop) {
    usleep(g_interval_ms * 1000);
    uint64_t width;
    if (!sample_clock_tsc(phc_clkid, &tsc, &phc, &width)) continue;

    struct timespec mono_ts;
    if (clock_gettime(CLOCK_MONOTONIC, &mono_ts) != 0) continue;
    uint64_t mono_ns = ts_to_ns(&mono_ts);

    double width_ns = (double)width * trk.ns_per_tsc;
    if (width_ns < width_ns_min) width_ns_min = width_ns;
    double err_ns;
    if (phc_tracker_update(&trk, tsc, phc, &err_ns) && fabs(err_ns) > resid_abs_max)
      resid_abs_max = fabs(err_ns);

    struct ptp_meta meta;
    pthread_mutex_lock(&g_meta.lock);
    meta = g_meta;
    pthread_mutex_unlock(&g_meta.lock);

    bool refresh_kvm = (loop % (1000 / g_interval_ms)) == 0; /* about each second */
    for (int i = 0; i < n_vms; i++) {
      struct vm_slot* s = &vms[i];
      if (refresh_kvm || !s->has_tsc) {
        pid_t pid = 0;
        struct vm_tsc t;
        if (read_vm_tsc(s->vmid, &pid, &t)) {
          if (!s->has_tsc || pid != s->pid || t.offset != s->tsc.offset ||
              t.ratio != s->tsc.ratio) {
            printf("VM %u pid %ld tsc offset %" PRId64 " ratio %" PRIu64 "/2^%u\n",
                   s->vmid, (long)pid, t.offset, t.ratio, t.frac_bits);
            (void)fflush(stdout);
          }
          s->pid = pid;
          s->tsc = t;
          s->has_tsc = true;
        } else {
          s->has_tsc = false;
        }
      }

      struct mt_ptp_shared_memory_page pg;
      memset(&pg, 0, sizeof(pg));
      pg.vmid = s->vmid;
      /* with no TSC of the VM a page is not valid: MTL refuses it at open */
      if (s->has_tsc) {
        pg.magic = MT_PTP_SHARED_MEMORY_MAGIC;
        pg.version = MT_PTP_SHARED_MEMORY_VERSION;
        pg.guest_tsc = guest_tsc_of(&s->tsc, trk.tsc);
        pg.ptp_ns = phc_tracker_ns(&trk);
        pg.ns_per_tsc = guest_ns_per_tsc(&s->tsc, trk.ns_per_tsc);
        pg.tsc_offset = s->tsc.offset;
      }
      pg.gm_offset_ns = meta.gm_offset_ns;
      pg.path_delay_ns = meta.path_delay_ns;
      pg.host_mono_ns = mono_ns;
      pg.phc_resid_ns = (uint64_t)llround(fabs(err_ns));
      memcpy(pg.gm_id, meta.gm_id, 8);
      pg.domain = meta.domain;
      pg.locked = (meta.slave_locked && trk.converged && s->has_tsc) ? 1 : 0;
      pg.utc_offset = meta.utc_offset;
      page_write(s, &pg);
    }

    if (mono_ns - last_log_mono >= 10000000000ULL) {
      last_log_mono = mono_ns;
      printf(
          "PTP shared memory: gm %02x%02x%02x.%02x%02x.%02x%02x%02x dom %u slave %u conv "
          "%u "
          "gm_off %" PRId64 " ns delay %" PRId64
          " ns phc_resid_max %.0f ns bracket_min %.0f ns tsc %.6f MHz\n",
          meta.gm_id[0], meta.gm_id[1], meta.gm_id[2], meta.gm_id[3], meta.gm_id[4],
          meta.gm_id[5], meta.gm_id[6], meta.gm_id[7], meta.domain, meta.slave_locked,
          trk.converged ? 1 : 0, meta.gm_offset_ns, meta.path_delay_ns, resid_abs_max,
          width_ns_min, 1000.0 / trk.ns_per_tsc);
      (void)fflush(stdout);
      resid_abs_max = 0.0;
      width_ns_min = 1e9;
    }
    loop++;
  }

  pthread_join(pt, NULL);
  close(phc_fd);
  return 0;
}
