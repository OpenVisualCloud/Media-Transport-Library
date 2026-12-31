/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Includes the production mt_dp_socket.c so the file-local
 * tx_socket_init_thread_data() can set up a TX socket entry without the stat
 * registration mt_tx_socket_get() needs a full mtl_main_impl for.
 */

#define _GNU_SOURCE /* as mt_main.h, before any system header */
#include "datapath/mt_dp_socket_harness.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "mt_main.h"

static rte_atomic32_t ut_dps_send_err; /* each send fails with it, 0: none does */
/* the next send fails with it once the above is 0, and the one after it with EAGAIN */
static rte_atomic32_t ut_dps_refuse_one;
static rte_atomic32_t ut_dps_sends; /* those that did not fail */

static int ut_dps_err(void) {
  int err = rte_atomic32_read(&ut_dps_send_err);

  if (err) return err;
  err = (int)rte_atomic32_exchange((volatile uint32_t*)&ut_dps_refuse_one.cnt, 0);
  if (err && err != EAGAIN) rte_atomic32_set(&ut_dps_refuse_one, EAGAIN);
  if (!err) rte_atomic32_inc(&ut_dps_sends);
  return err;
}

static ssize_t ut_dps_sendto(int fd, const void* buf, size_t len, int flags,
                             const void* addr, socklen_t addr_len) {
  errno = ut_dps_err();
  return errno ? -1 : sendto(fd, buf, len, flags, (const struct sockaddr*)addr, addr_len);
}

static ssize_t ut_dps_sendmsg(int fd, const struct msghdr* msg, int flags) {
  errno = ut_dps_err();
  return errno ? -1 : sendmsg(fd, msg, flags);
}

static int ut_dps_dequeue(struct rte_ring* ring, void** obj);
#define rte_ring_mc_dequeue ut_dps_dequeue
#define sendto ut_dps_sendto
#define sendmsg ut_dps_sendmsg
#include "datapath/mt_dp_socket.c"
#undef sendmsg
#undef sendto
#undef rte_ring_mc_dequeue

#define UT_DPS_PAYLOAD_LEN 64
#define UT_DPS_MAX_PKTS 8

/* the entry that gets its last pkts and is told to stop when its thread next finds the
 * ring empty, before the thread can look whether to stop */
static struct {
  struct mt_tx_socket_entry* entry;
  struct rte_mbuf** pkts;
  int count;
} ut_dps_late;

static void ut_dps_queue_and_stop(struct mt_tx_socket_entry* entry,
                                  struct rte_mbuf** pkts, int count) {
  uint16_t sent = mt_tx_socket_burst(entry, pkts, count);
  rte_pktmbuf_free_bulk(pkts + sent, count - sent);
  atomic_store(&entry->stop_deadline_ns, UINT64_MAX);
}

static int ut_dps_dequeue(struct rte_ring* ring, void** obj) {
  int ret = rte_ring_mc_dequeue(ring, obj);

  if (ret < 0 && ut_dps_late.entry) {
    ut_dps_queue_and_stop(ut_dps_late.entry, ut_dps_late.pkts, ut_dps_late.count);
    ut_dps_late.entry = NULL;
  }
  return ret;
}

static int ut_dps_rx_socket(uint16_t* port) {
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t len = sizeof(addr);
  struct timeval timeout = {.tv_usec = 200 * 1000};
  int fd = socket(AF_INET, SOCK_DGRAM, 0);

  if (fd < 0) return -1;
  if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
      getsockname(fd, (struct sockaddr*)&addr, &len) < 0 ||
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0) {
    close(fd);
    return -1;
  }
  *port = ntohs(addr.sin_port);
  return fd;
}

static int ut_dps_count_datagrams(int fd, int max) {
  char buf[UT_DPS_PAYLOAD_LEN * UT_DPS_MAX_PKTS];
  int count = 0;

  while (count < max && recv(fd, buf, sizeof(buf), 0) > 0) count++;
  return count;
}

int ut_dps_gso_burst(int pkt_count, int* flow_port_datagrams, int* hdr_port_datagrams) {
  static unsigned int pool_idx;
  const uint8_t loopback[MTL_IP_ADDR_LEN] = {127, 0, 0, 1};
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  struct mt_tx_socket_entry* entry = calloc(1, sizeof(*entry));
  struct rte_mbuf* pkts[UT_DPS_MAX_PKTS] = {0};
  struct rte_mempool* pool = NULL;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  uint16_t flow_port = 0, hdr_port = 0;
  int flow_fd = -1, hdr_fd = -1;
  int sent = -ENOMEM;

  if (!impl || !entry) {
    free(entry);
    free(impl);
    return -ENOMEM;
  }
  for (int i = 0; i < MT_DP_SOCKET_THREADS_MAX; i++) {
    entry->threads_data[i].parent = entry;
    entry->threads_data[i].fd = -1;
  }
  if (pkt_count > UT_DPS_MAX_PKTS || ut_eal_init() < 0) goto out;

  snprintf(impl->kport_info.kernel_if[MTL_PORT_P], MTL_PORT_MAX_LEN, "lo");
  entry->parent = impl;
  entry->port = MTL_PORT_P;
  entry->gso_sz = UT_DPS_PAYLOAD_LEN;
  entry->threads = 1;
  flow_fd = ut_dps_rx_socket(&flow_port);
  hdr_fd = ut_dps_rx_socket(&hdr_port);
  memcpy(entry->flow.dip_addr, loopback, MTL_IP_ADDR_LEN);
  entry->flow.dst_port = flow_port;
  if (flow_fd < 0 || hdr_fd < 0 ||
      tx_socket_init_thread_data(&entry->threads_data[0]) < 0) {
    sent = -ENODEV;
    goto out;
  }

  snprintf(pool_name, sizeof(pool_name), "ut_dps_pool_%u", pool_idx++);
  pool = rte_pktmbuf_pool_create(pool_name, 32, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE,
                                 rte_socket_id());
  if (!pool || rte_pktmbuf_alloc_bulk(pool, pkts, pkt_count) < 0) goto out;
  for (int i = 0; i < pkt_count; i++) {
    uint16_t len = sizeof(struct mt_udp_hdr) + UT_DPS_PAYLOAD_LEN;
    struct mt_udp_hdr* hdr = (struct mt_udp_hdr*)rte_pktmbuf_append(pkts[i], len);
    memset(hdr, 0, len);
    hdr->eth.ether_type = htons(RTE_ETHER_TYPE_IPV4);
    memcpy(&hdr->ipv4.dst_addr, loopback, MTL_IP_ADDR_LEN);
    hdr->udp.dst_port = htons(hdr_port);
  }

  sent = mt_tx_socket_burst(entry, pkts, pkt_count);
  for (int i = 0; i < sent; i++) pkts[i] = NULL; /* freed by the burst */
  *hdr_port_datagrams = ut_dps_count_datagrams(hdr_fd, pkt_count);
  *flow_port_datagrams = ut_dps_count_datagrams(flow_fd, pkt_count);

out:
  for (int i = 0; i < UT_DPS_MAX_PKTS; i++) rte_pktmbuf_free(pkts[i]);
  rte_mempool_free(pool);
  if (entry->threads_data[0].fd >= 0) close(entry->threads_data[0].fd);
  if (flow_fd >= 0) close(flow_fd);
  if (hdr_fd >= 0) close(hdr_fd);
  free(entry);
  free(impl);
  return sent;
}

int ut_dps_put_with_pkts(int pkt_count, enum ut_dps_put how, int* datagrams,
                         uint64_t* put_ms) {
  const bool fails = how == UT_DPS_PUT_FULL || how == UT_DPS_PUT_REFUSED;
  static unsigned int pool_idx;
  const uint8_t loopback[MTL_IP_ADDR_LEN] = {127, 0, 0, 1};
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  struct mt_tx_socket_entry* entry = NULL;
  struct mt_tx_socket_thread* t;
  struct rte_mbuf* pkts[256];
  struct rte_mempool* pool = NULL;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  uint16_t rx_port = 0;
  int rx_fd = -1, ret = -ENOMEM;

  if (!impl || pkt_count > (int)RTE_DIM(pkts) || ut_eal_init() < 0) goto out;
  entry = mt_rte_zmalloc_socket(sizeof(*entry), SOCKET_ID_ANY);
  if (!entry) goto out;
  t = &entry->threads_data[0];
  (void)snprintf(impl->kport_info.kernel_if[MTL_PORT_P], MTL_PORT_MAX_LEN, "lo");
  entry->parent = impl;
  entry->port = MTL_PORT_P;
  entry->threads = 1;
  for (int i = 0; i < MT_DP_SOCKET_THREADS_MAX; i++) {
    entry->threads_data[i].parent = entry;
    entry->threads_data[i].idx = i;
    entry->threads_data[i].fd = -1;
  }
  rx_fd = ut_dps_rx_socket(&rx_port);
  if (rx_fd < 0 || tx_socket_init_thread_data(t) < 0) {
    ret = -ENODEV;
    goto out;
  }
  entry->ring = ut_ring_create("ut_dps_put", 512);
  (void)snprintf(pool_name, sizeof(pool_name), "ut_dps_put_pool_%u", pool_idx++);
  pool = rte_pktmbuf_pool_create(pool_name, 512, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE,
                                 SOCKET_ID_ANY);
  if (!pool || !entry->ring) goto out;
  if (rte_pktmbuf_alloc_bulk(pool, pkts, pkt_count) < 0) goto out;
  for (int i = 0; i < pkt_count; i++) {
    uint16_t len = sizeof(struct mt_udp_hdr) + UT_DPS_PAYLOAD_LEN;
    struct mt_udp_hdr* hdr = (struct mt_udp_hdr*)rte_pktmbuf_append(pkts[i], len);
    memset(hdr, 0, len);
    hdr->eth.ether_type = htons(RTE_ETHER_TYPE_IPV4);
    memcpy(&hdr->ipv4.dst_addr, loopback, MTL_IP_ADDR_LEN);
    hdr->udp.dst_port = htons(rx_port);
  }

  /* as tx_socket_init_threads(), but with packets in the ring from the start */
  if (fails) {
    rte_atomic32_set(&ut_dps_send_err, how == UT_DPS_PUT_FULL ? EAGAIN : EPERM);
    uint16_t sent = mt_tx_socket_burst(entry, pkts, pkt_count);
    rte_pktmbuf_free_bulk(pkts + sent, pkt_count - sent);
    ret = -pthread_create(&t->tid, NULL, tx_socket_thread_loop, t);
    if (ret < 0) goto out;
  } else {
    /* the thread on this one, told to stop without a limit: no deadline can pass */
    if (how == UT_DPS_PUT_LATE) {
      ut_dps_late.entry = entry;
      ut_dps_late.pkts = pkts;
      ut_dps_late.count = pkt_count;
    } else {
      ut_dps_queue_and_stop(entry, pkts, pkt_count);
    }
    tx_socket_thread_loop(t);
  }

  uint64_t start = mt_get_monotonic_time();
  mt_tx_socket_put(entry);
  entry = NULL;
  *put_ms = (mt_get_monotonic_time() - start) / (uint64_t)NS_PER_MS;
  *datagrams = ut_dps_count_datagrams(rx_fd, pkt_count);
  ret = 0;

out:
  if (entry) mt_tx_socket_put(entry);
  rte_atomic32_set(&ut_dps_send_err, 0);
  rte_mempool_free(pool);
  if (rx_fd >= 0) close(rx_fd);
  free(impl);
  return ret;
}

static struct rte_mbuf* ut_dps_pkt(struct rte_mempool* pool, uint16_t port) {
  uint16_t len = sizeof(struct mt_udp_hdr) + UT_DPS_PAYLOAD_LEN;
  struct rte_mbuf* pkt = rte_pktmbuf_alloc(pool);

  if (!pkt) return NULL;
  struct mt_udp_hdr* hdr = (struct mt_udp_hdr*)rte_pktmbuf_append(pkt, len);
  memset(hdr, 0, len);
  hdr->eth.ether_type = htons(RTE_ETHER_TYPE_IPV4);
  hdr->ipv4.dst_addr = htonl(INADDR_LOOPBACK);
  hdr->udp.dst_port = htons(port);
  return pkt;
}

static bool ut_dps_wait_sends(int sends) {
  for (int i = 0; i < 2000; i++) {
    if (rte_atomic32_read(&ut_dps_sends) >= sends) return true;
    usleep(1000);
  }
  return false;
}

/* one refused pkt and one good one behind it, then a burst, all through one thread */
static int ut_dps_one_refused(struct mt_tx_socket_entry* entry, struct rte_mempool* pool,
                              uint16_t port, struct ut_dps_refused* out) {
  struct rte_mbuf* pkts[3];

  for (int i = 0; i < 3; i++)
    if (!(pkts[i] = ut_dps_pkt(pool, port))) return -ENOMEM; /* freed with the pool */
  rte_atomic32_set(&ut_dps_sends, 0);
  rte_atomic32_set(&ut_dps_refuse_one, EPERM);
  rte_atomic32_set(&ut_dps_send_err, EAGAIN); /* holds the thread */
  if (mt_tx_socket_burst(entry, pkts, 2) != 2) return -EIO;
  rte_atomic32_set(&ut_dps_send_err, 0);
  if (!ut_dps_wait_sends(1)) return -EIO;
  usleep(20 * 1000); /* the thread takes note of the good one */

  out->taken = mt_tx_socket_burst(entry, &pkts[2], 1);
  if (!ut_dps_wait_sends(2)) return -EIO;
  usleep(20 * 1000);
  out->refused = entry->burst_refused; /* the thread sent the pkt meanwhile */
  if (!out->taken) rte_pktmbuf_free(pkts[2]);
  pkts[2] = ut_dps_pkt(pool, port);
  if (!pkts[2]) return -ENOMEM;
  out->again = mt_tx_socket_burst(entry, &pkts[2], 1);
  if (!out->again) rte_pktmbuf_free(pkts[2]);

  rte_atomic32_set(&ut_dps_send_err, EAGAIN);
  for (int i = 0; i < 32 && !out->full; i++) { /* more than the ring takes */
    struct rte_mbuf* pkt = ut_dps_pkt(pool, port);
    if (!pkt) return -ENOMEM;
    out->full = !mt_tx_socket_burst(entry, &pkt, 1);
    if (out->full) rte_pktmbuf_free(pkt);
  }
  out->full_refused = entry->burst_refused;
  rte_atomic32_set(&ut_dps_send_err, 0);
  usleep(20 * 1000);
  out->held = (int)rte_mempool_in_use_count(pool);
  return 0;
}

int ut_dps_refuse(int err, bool gso, int threads, struct ut_dps_refused* out) {
  static unsigned int pool_idx;
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  struct mt_tx_socket_entry* entry = calloc(1, sizeof(*entry));
  struct rte_mempool* pool = NULL;
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  uint16_t port = 0;
  int rx_fd = -1, ret = -ENOMEM;

  memset(out, 0, sizeof(*out));
  if (!impl || !entry || ut_eal_init() < 0) goto out;
  snprintf(impl->kport_info.kernel_if[MTL_PORT_P], MTL_PORT_MAX_LEN, "lo");
  entry->parent = impl;
  entry->port = MTL_PORT_P;
  impl->inf[MTL_PORT_P].nb_rx_desc = 16; /* the size of the thread ring */
  impl->inf[MTL_PORT_P].socket_id = (int)rte_socket_id();
  for (int i = 0; i < MT_DP_SOCKET_THREADS_MAX; i++) {
    entry->threads_data[i].parent = entry;
    entry->threads_data[i].idx = i;
    entry->threads_data[i].fd = -1;
  }
  entry->threads = RTE_MAX(threads, 1);
  if (gso) entry->gso_sz = UT_DPS_PAYLOAD_LEN;
  rx_fd = ut_dps_rx_socket(&port);
  if (rx_fd < 0 || tx_socket_init_thread_data(&entry->threads_data[0]) < 0) {
    ret = -ENODEV;
    goto out;
  }
  if (threads && tx_socket_init_threads(entry) < 0) goto out;
  snprintf(pool_name, sizeof(pool_name), "ut_dps_refuse_%u", pool_idx++);
  pool = rte_pktmbuf_pool_create(pool_name, 63, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE,
                                 (int)rte_socket_id());
  if (!pool) goto out;

  if (threads == 1) {
    ret = ut_dps_one_refused(entry, pool, port, out);
    goto out;
  }

  rte_atomic32_set(&ut_dps_send_err, err);
  /* with threads the first bursts only fill their ring */
  for (int i = 0; i < 100 && !(out->refused && !out->taken); i++) {
    struct rte_mbuf* pkt = ut_dps_pkt(pool, port);
    if (!pkt) break; /* all of them in the ring */
    out->taken = mt_tx_socket_burst(entry, &pkt, 1);
    if (!out->taken) rte_pktmbuf_free(pkt);
    out->refused = entry->burst_refused;
    if (!threads) break;
    usleep(1000);
  }
  for (int i = 0; threads && i < 50; i++) { /* faster than the threads try one */
    struct rte_mbuf* pkt = ut_dps_pkt(pool, port);
    if (!pkt) break;
    if (!mt_tx_socket_burst(entry, &pkt, 1)) rte_pktmbuf_free(pkt);
  }
  if (threads) usleep(20 * 1000);
  out->kept = (int)rte_mempool_in_use_count(pool);
  rte_atomic32_set(&ut_dps_send_err, 0);
  for (int i = 0; i < 100 && !out->again; i++) {
    struct rte_mbuf* pkt = ut_dps_pkt(pool, port);
    if (!pkt) break;
    out->again = mt_tx_socket_burst(entry, &pkt, 1);
    if (!out->again) rte_pktmbuf_free(pkt);
    if (!threads) break;
    usleep(1000);
  }
  usleep(20 * 1000); /* the threads empty their ring */
  out->arrived = ut_dps_count_datagrams(rx_fd, 1);
  out->held = (int)rte_mempool_in_use_count(pool);
  ret = 0;

out:
  if (entry) atomic_store(&entry->stop_deadline_ns, 1); /* stop at once */
  for (int i = 0; entry && i < MT_DP_SOCKET_THREADS_MAX; i++) {
    struct mt_tx_socket_thread* t = &entry->threads_data[i];
    if (t->tid) pthread_join(t->tid, NULL);
    if (t->parent && t->fd >= 0) close(t->fd);
  }
  if (entry && entry->ring) {
    mt_ring_dequeue_clean(entry->ring);
    rte_ring_free(entry->ring);
  }
  rte_mempool_free(pool);
  if (rx_fd >= 0) close(rx_fd);
  free(entry);
  free(impl);
  return ret;
}

int ut_dps_rx_source(uint16_t* sender_port, uint16_t* src_port, uint32_t* src_addr) {
  static unsigned int pool_idx;
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));
  struct mt_rx_socket_entry* entry = calloc(1, sizeof(*entry));
  struct mt_rx_socket_thread* t = entry ? &entry->threads_data[0] : NULL;
  struct sockaddr_in dst = {.sin_family = AF_INET,
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  char payload[UT_DPS_PAYLOAD_LEN] = {0};
  char pool_name[RTE_MEMPOOL_NAMESIZE];
  struct rte_mbuf* pkt = NULL;
  struct mt_udp_hdr* hdr;
  uint16_t rx_port = 0;
  int tx_fd = -1, ret = -ENOMEM;

  if (entry) entry->fd = -1; /* before any goto out, which closes it */
  if (!impl || !entry) goto out;
  if (ut_eal_init() < 0) goto out;

  entry->parent = impl;
  entry->port = MTL_PORT_P;
  entry->pool_element_sz = UT_DPS_PAYLOAD_LEN;
  t->parent = entry;
  entry->fd = ut_dps_rx_socket(&rx_port);
  tx_fd = ut_dps_rx_socket(sender_port);
  if (entry->fd < 0 || tx_fd < 0) {
    ret = -ENODEV;
    goto out;
  }
  (void)snprintf(pool_name, sizeof(pool_name), "ut_dps_rx_pool_%u", pool_idx++);
  entry->pool = rte_pktmbuf_pool_create(pool_name, 32, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE,
                                        (int)rte_socket_id());
  if (!entry->pool) goto out;

  dst.sin_port = htons(rx_port);
  /* the receive timeout bounds the MSG_PEEK wait for the datagram, which
   * rx_socket_recv_mbuf() then reads with MSG_DONTWAIT */
  if (sendto(tx_fd, payload, sizeof(payload), 0, (struct sockaddr*)&dst, sizeof(dst)) !=
          sizeof(payload) ||
      recv(entry->fd, payload, sizeof(payload), MSG_PEEK) != sizeof(payload)) {
    ret = -EIO;
    goto out;
  }
  pkt = rx_socket_recv_mbuf(t);
  if (!pkt) {
    ret = -EIO;
    goto out;
  }
  hdr = rte_pktmbuf_mtod(pkt, struct mt_udp_hdr*);
  *src_port = ntohs(hdr->udp.src_port);
  *src_addr = ntohl(hdr->ipv4.src_addr);
  ret = 0;

out:
  rte_pktmbuf_free(pkt);
  if (entry) rte_mempool_free(entry->pool);
  if (tx_fd >= 0) close(tx_fd);
  if (entry && entry->fd >= 0) close(entry->fd);
  free(entry);
  free(impl);
  return ret;
}
