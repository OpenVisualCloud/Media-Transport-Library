/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* mtl_open(): the parameters of mtl_init() from one line of text, once per process. */

#include <ctype.h>
#include <stdlib.h>
#ifndef WINDOWSENV
#include <dirent.h>
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include "dev/mt_dev.h"
#include "experimental/mtl_session.h"
#include "mt_log.h"
#include "mt_main.h"
#include "mt_open.h"
#include "mt_util.h"
#include "st2110/pipeline/st_session.h"

/* One less than a VF of ice has: MTL adds a queue of its own. */
#define OPEN_QUEUES (15)
/* A sentence with a port of MTL_PORT_MAX_LEN */
#define OPEN_ERROR_LEN (192)
#define OPEN_VFIO_DIR "/sys/bus/pci/drivers/vfio-pci"
#define OPEN_PCI_DIR "/sys/bus/pci/devices"

static struct {
  pthread_mutex_t lock;
  _Atomic(mtl_handle) mt; /* stays until the process ends */
  struct mtl_init_params p;
  int users;
  pid_t pid;
  bool failed;
} g_open = {.lock = PTHREAD_MUTEX_INITIALIZER};

bool mt_open_owns(mtl_handle mt) {
  return mt && mt == g_open.mt;
}

/* The error and what the user could have meant. */
static int open_unknown_port(int code, const char* error) {
  char list[1024] = "";
#ifndef WINDOWSENV
  size_t n = 0;
  struct ifaddrs* all = NULL;
  if (getifaddrs(&all) == 0) {
    for (struct ifaddrs* a = all; a && n < sizeof(list); a = a->ifa_next) {
      if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !(a->ifa_flags & IFF_UP))
        continue;
      n += snprintf(list + n, sizeof(list) - n, "\n  kernel:%s", a->ifa_name);
    }
    freeifaddrs(all);
  }
  DIR* dir = opendir(OPEN_VFIO_DIR);
  struct dirent* d;
  while (dir && n < sizeof(list) && (d = readdir(dir)))
    if (strchr(d->d_name, ':'))
      n += snprintf(list + n, sizeof(list) - n, "\n  %s=<address>/24", d->d_name);
  if (dir) closedir(dir);
#endif
  return mt_set_last_error(code, "%s%s%s", error,
                           list[0] ? "\nPorts of this computer:" : "", list);
}

static bool open_is_bdf(const char* text) {
  unsigned int domain, bus, dev, func;
  int len = 0;

  return sscanf(text, "%4x:%2x:%2x.%1x%n", &domain, &bus, &dev, &func, &len) == 4 &&
         len == (int)strlen("0000:00:00.0") && !text[len];
}

static int open_parse_address(struct mtl_init_params* p, int i, char* address) {
  const char* port = p->port[i];
  unsigned long bits = 24;

  if (!strcmp(address, "dhcp")) {
    p->net_proto[i] = MTL_PROTO_DHCP;
    return 0;
  }
  char* slash = strchr(address, '/');
  if (slash) {
    char* end;
    bits = strtoul(slash + 1, &end, 10);
    if (!isdigit((unsigned char)slash[1]) || *end || bits < 1 || bits > 32)
      return mt_set_last_error(
          -EINVAL, "%s: \"%s\" is not the length of a netmask, 1 to 32, for example /24",
          port, slash);
    *slash = '\0';
  }
  if (inet_pton(AF_INET, address, p->sip_addr[i]) != 1 ||
      mt_ip_addr_check(p->sip_addr[i]) < 0)
    return mt_set_last_error(
        -EINVAL, "%s: \"%s\" is not an IPv4 address, for example 192.168.85.60", port,
        address);
  uint32_t mask = htonl(UINT32_MAX << (32 - bits));
  memcpy(p->netmask[i], &mask, sizeof(mask));
  return 0;
}

static int open_parse_port(struct mtl_init_params* p, char* text) {
  int i = p->num_ports;
  char error[OPEN_ERROR_LEN];

  text += strspn(text, " ");
  if (!*text) return mt_set_last_error(-EINVAL, "There is no port between two commas");
  if (i == MTL_PORT_MAX)
    return mt_set_last_error(-EINVAL, "There are more than %d ports", MTL_PORT_MAX);
  char* address = strchr(text, '=');
  if (address) *address++ = '\0';
  if (strlen(text) >= MTL_PORT_MAX_LEN)
    return mt_set_last_error(-EINVAL, "The port \"%s\" is too long", text);
  for (int j = 0; j < i; j++)
    if (!strcmp(text, p->port[j]))
      return mt_set_last_error(-EINVAL, "The port %s is there twice", text);
  snprintf(p->port[i], sizeof(p->port[i]), "%s", text);
  p->pmd[i] = mtl_pmd_by_port_name(text);
  p->tx_queues_cnt[i] = p->rx_queues_cnt[i] = OPEN_QUEUES;
  p->num_ports++;

  if (p->pmd[i] == MTL_PMD_KERNEL_SOCKET && text[strlen("kernel:")]) {
    if (address)
      return mt_set_last_error(
          -EINVAL, "%s has the address of the system: leave out \"=%s\"", text, address);
    return 0;
  }
  if (p->pmd[i] != MTL_PMD_DPDK_USER && p->pmd[i] != MTL_PMD_KERNEL_SOCKET)
    return mt_set_last_error(
        -ENOTSUP, "mtl_open() has no port of the kind of %s: use mtl_init()", text);
  if (!open_is_bdf(text)) {
    snprintf(
        error, sizeof(error),
        "\"%s\" is not a port, for example kernel:lo or 0000:af:01.0=192.168.85.60/24",
        text);
    return open_unknown_port(-EINVAL, error);
  }
  if (!address)
    return mt_set_last_error(-EINVAL, "%s needs an address: %s=192.168.85.60/24", text,
                             text);
  return open_parse_address(p, i, address);
}

static int open_parse(struct mtl_init_params* p, const char* ports) {
  char text[MTL_PORT_MAX * (MTL_PORT_MAX_LEN + 32)];
  char* port = text;

  if (!ports || !*ports)
    return open_unknown_port(
        -EINVAL, "There is no port: name one, or set the environment variable MTL_PORTS");
  if (strlen(ports) >= sizeof(text))
    return mt_set_last_error(-EINVAL, "The list of ports is too long");
  snprintf(text, sizeof(text), "%s", ports);
  while (port) {
    char* next = strchr(port, ',');
    if (next) *next++ = '\0';
    int ret = open_parse_port(p, port);
    if (ret < 0) return ret;
    port = next;
  }
  return 0;
}

/* Is there such a port? Without it mtl_init() fails with less to say. */
static int open_find_ports(const struct mtl_init_params* p) {
#ifndef WINDOWSENV
  char error[OPEN_ERROR_LEN];
  char path[128];

  for (int i = 0; i < p->num_ports; i++) {
    if (p->pmd[i] == MTL_PMD_KERNEL_SOCKET) {
      const char* name = p->port[i] + strlen("kernel:");
      if (if_nametoindex(name)) continue;
      snprintf(error, sizeof(error), "This computer has no network interface \"%s\"",
               name);
    } else {
      snprintf(path, sizeof(path), OPEN_PCI_DIR "/%s", p->port[i]);
      if (access(path, F_OK) == 0) continue;
      snprintf(error, sizeof(error), "This computer has no card %s", p->port[i]);
    }
    return open_unknown_port(-ENODEV, error);
  }
#endif
  return 0;
}

static int open_check_join(const struct mtl_init_params* p) {
  const struct mtl_init_params* run = &g_open.p;

  if (g_open.pid != getpid())
    return mt_set_last_error(-EBUSY,
                             "MTL runs in the parent of this process, and does not live "
                             "in a child of fork(): start the child before mtl_open()");

  for (int i = 0; i < p->num_ports; i++) {
    int j = 0;
    while (j < run->num_ports && strcmp(p->port[i], run->port[j])) j++;
    if (j == run->num_ports)
      return mt_set_last_error(
          -EBUSY,
          "MTL already runs in this process without port %s: name it in the first "
          "mtl_open()",
          p->port[i]);
    if (p->net_proto[i] != run->net_proto[j] ||
        memcmp(p->sip_addr[i], run->sip_addr[j], MTL_IP_ADDR_LEN) ||
        memcmp(p->netmask[i], run->netmask[j], MTL_IP_ADDR_LEN))
      return mt_set_last_error(
          -EBUSY, "MTL already runs in this process with another address for port %s",
          p->port[i]);
  }
  return 0;
}

/* The most likely reason on a new computer, and only DPDK writes it to the log. */
static const char* open_hugepage_hint(void) {
  bool none = false;
#ifndef WINDOWSENV
  char line[128];
  unsigned long count;
  FILE* f = fopen("/proc/meminfo", "r");

  while (f && fgets(line, sizeof(line), f))
    if (sscanf(line, "HugePages_Free: %lu", &count) == 1) none = !count;
  if (f) (void)fclose(f);
#endif
  return none ? "No huge page is free: sudo sysctl -w vm.nr_hugepages=2048. " : "";
}

static void open_exit(void) {
  char name[ST_MAX_NAME_LEN];
  mtl_handle mt = g_open.mt;

  /* a child has the memory, but not the threads, and the parent still runs */
  if (!mt || g_open.users || g_open.pid != getpid()) return;
  if (st_session_count(mt, name, sizeof(name))) return;
  g_open.mt = NULL; /* mtl_uninit() refuses ours */
  mtl_uninit(mt);
}

/* The first mtl_open(): is it too late to start? mtl_init() would find out only after it
 * has changed the log level of the process. */
static int open_check_first(void) {
  if (!mt_dev_eal_started()) return 0;
  if (g_open.failed)
    return mt_set_last_error(
        -EBUSY,
        "MTL starts only once per process, and an earlier start failed: start "
        "the program again");
  return mt_set_last_error(
      -EBUSY,
      "MTL was started by mtl_init() in this process, and it starts only once: "
      "use that handle");
}

static int open_first(struct mtl_init_params* p) {
  int ret = open_check_first();
  if (ret < 0) return ret;

  g_open.p = *p;
  mt_keep_errors();
  g_open.mt = mtl_init(p);
  const char* why = mt_kept_errors();
  g_open.failed = !g_open.mt;
  if (g_open.failed)
    return mt_set_last_error(-EIO, "MTL did not start. %sThe log says: %s",
                             open_hugepage_hint(), why[0] ? why : "nothing");
  g_open.pid = getpid();
  if (atexit(open_exit)) warn("%s, MTL will not end by itself\n", __func__);
  return 0;
}

/* ST 2110 counts in TAI. MTL alone would take the system clock, which is UTC. */
static uint64_t open_tai(void* priv) {
#ifndef WINDOWSENV
  const clockid_t id = CLOCK_TAI;
#else
  const clockid_t id = CLOCK_REALTIME;
#endif
  struct timespec ts;

  MTL_MAY_UNUSED(priv);
  if (clock_gettime(id, &ts) < 0) return 0;
  return mt_timespec_to_ns(&ts);
}

static int open_start(struct mtl_init_params* p, mtl_handle* mt) {
  bool card = false;
  int ret;

  for (int i = 0; i < p->num_ports; i++)
    if (p->pmd[i] == MTL_PMD_DPDK_USER) card = true;
  p->flags = MTL_FLAG_DEV_AUTO_START_STOP | MTL_FLAG_NOT_BIND_PROCESS_NUMA;
  /* kernel:lo has no NUMA node: any core of the process will do */
  if (!card) p->flags |= MTL_FLAG_NOT_BIND_NUMA;
  p->log_level = MTL_LOG_LEVEL_WARNING;
  p->ptp_get_time_fn = open_tai;

  mt_pthread_mutex_lock(&g_open.lock);
  ret = g_open.mt ? open_check_join(p) : open_first(p);
  if (!ret) {
    g_open.users++;
    *mt = g_open.mt;
  }
  mt_pthread_mutex_unlock(&g_open.lock);
  return ret;
}

int mtl_open(const char* ports, mtl_handle* mt) {
  struct mtl_init_params p;
  int ret;

  if (!mt) return mt_set_last_error(-EINVAL, "mt is NULL");
  *mt = NULL;
  memset(&p, 0, sizeof(p));
  ret = open_parse(&p, ports ? ports : getenv("MTL_PORTS"));
  if (ret < 0) return ret;
  ret = open_find_ports(&p);
  if (ret < 0) return ret;
  return open_start(&p, mt);
}

int mtl_close(mtl_handle mt) {
  char name[ST_MAX_NAME_LEN];
  int count;
  int ret = 0;

  mt_pthread_mutex_lock(&g_open.lock);
  if (!mt || mt != g_open.mt || !g_open.users)
    ret =
        mt_set_last_error(-EINVAL, "mt is not open: each mtl_open() has one mtl_close()");
  else if (g_open.users == 1 && (count = st_session_count(mt, name, sizeof(name))))
    ret = mt_set_last_error(
        -EBUSY, "%d sessions are not freed, for example \"%s\": mtl_session_free() first",
        count, name);
  else
    g_open.users--;
  mt_pthread_mutex_unlock(&g_open.lock);
  return ret;
}
