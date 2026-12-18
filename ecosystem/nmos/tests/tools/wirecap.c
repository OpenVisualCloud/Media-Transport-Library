/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Wire capture for the e2e tests (AF_PACKET, needs CAP_NET_RAW): what leaves and enters
 * an interface, with kernel timestamps, without any help of the application under test.
 *
 *   wirecap <out prefix> <ifname>...
 *
 * <out>.udp   one line per flow and millisecond with packets:
 *             <time of last pkt> <if> <in|out> <dst ip> <dst port> <pkts> <time of first
 *             pkt> <largest gap to the packet before, us>
 *             MTL's flush pads (IPv4 ethertype, zero header) count as flow 0.0.0.0 0.
 * <out>.igmp  one line per IGMP packet: <time> <if> <in|out> <type> [<record type>
 *             <group>]...
 * <out>.arp   one line per ARP packet: <time> <if> <in|out> <request|reply>
 *             <sender ip> <target ip>
 * Times are CLOCK_REALTIME seconds. SIGTERM or SIGINT flushes and prints the kernel
 * drops.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <netinet/ip.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_IF 4
#define MAX_FLOWS 512

struct flow {
  int ifi;
  int out;
  uint32_t dst;
  uint16_t port;
  uint64_t bucket_ms, first_ns, last_ns, prev_ns, max_gap_ns;
  unsigned pkts;
};

static struct flow flows[MAX_FLOWS];
static int nflows;
static volatile sig_atomic_t stop;
static FILE *fudp, *figmp, *farp;
static char ifnames[MAX_IF][IFNAMSIZ];

static void on_sig(int s) {
  (void)s;
  stop = 1;
}

static void flush_flow(struct flow* f) {
  if (!f->pkts) return;
  struct in_addr a = {.s_addr = f->dst};
  fprintf(fudp, "%.6f %s %s %s %u %u %.6f %.1f\n", f->last_ns / 1e9, ifnames[f->ifi],
          f->out ? "out" : "in", inet_ntoa(a), f->port, f->pkts, f->first_ns / 1e9,
          f->max_gap_ns / 1e3);
  f->pkts = 0;
  f->max_gap_ns = 0;
}

static void on_udp(int ifi, int out, uint32_t dst, uint16_t port, uint64_t ns) {
  struct flow* f = NULL;
  for (int i = 0; i < nflows; i++)
    if (flows[i].dst == dst && flows[i].port == port && flows[i].ifi == ifi &&
        flows[i].out == out) {
      f = &flows[i];
      break;
    }
  if (!f) {
    if (nflows == MAX_FLOWS) return;
    f = &flows[nflows++];
    memset(f, 0, sizeof(*f));
    f->ifi = ifi, f->out = out, f->dst = dst, f->port = port;
  }
  const uint64_t b = ns / 1000000;
  if (f->pkts && b != f->bucket_ms) flush_flow(f);
  if (!f->pkts) f->bucket_ms = b, f->first_ns = ns;
  if (f->prev_ns && ns > f->prev_ns && ns - f->prev_ns > f->max_gap_ns)
    f->max_gap_ns = ns - f->prev_ns;
  f->prev_ns = ns;
  f->last_ns = ns;
  f->pkts++;
}

static void on_igmp(int ifi, int out, const uint8_t* p, int len, uint64_t ns) {
  static const char* rec[] = {"?", "IS_IN", "IS_EX", "TO_IN", "TO_EX", "ALLOW", "BLOCK"};
  char ip[INET_ADDRSTRLEN];
  if (len < 8) return;
  fprintf(figmp, "%.6f %s %s", ns / 1e9, ifnames[ifi], out ? "out" : "in");
  if (p[0] == 0x22) {
    int n = (p[6] << 8) | p[7], off = 8;
    fprintf(figmp, " v3-report");
    for (int i = 0; i < n && off + 8 <= len; i++) {
      const int rt = p[off], aux = p[off + 1], ns_ = (p[off + 2] << 8) | p[off + 3];
      inet_ntop(AF_INET, p + off + 4, ip, sizeof(ip));
      fprintf(figmp, " %s %s", rt >= 1 && rt <= 6 ? rec[rt] : "?", ip);
      off += 8 + 4 * ns_ + 4 * aux;
    }
  } else {
    inet_ntop(AF_INET, p + 4, ip, sizeof(ip));
    fprintf(figmp, " %s %s",
            p[0] == 0x11   ? "query"
            : p[0] == 0x16 ? "v2-report"
            : p[0] == 0x17 ? "v2-leave"
                           : "other",
            ip);
  }
  fprintf(figmp, "\n");
  (void)fflush(figmp);
}

static void on_arp(int ifi, int out, const uint8_t* p, int len, uint64_t ns) {
  char spa[INET_ADDRSTRLEN], tpa[INET_ADDRSTRLEN];
  if (len < 28) return;
  inet_ntop(AF_INET, p + 14, spa, sizeof(spa));
  inet_ntop(AF_INET, p + 24, tpa, sizeof(tpa));
  fprintf(farp, "%.6f %s %s %s %s %s\n", ns / 1e9, ifnames[ifi], out ? "out" : "in",
          p[7] == 1 ? "request" : "reply", spa, tpa);
  (void)fflush(farp);
}

int main(int argc, char** argv) {
  if (argc < 3 || argc > 2 + MAX_IF) {
    fprintf(stderr, "usage: wirecap <out prefix> <ifname>...\n");
    return 2;
  }
  char path[512];
  snprintf(path, sizeof(path), "%s.udp", argv[1]);
  fudp = fopen(path, "w");
  snprintf(path, sizeof(path), "%s.igmp", argv[1]);
  figmp = fopen(path, "w");
  snprintf(path, sizeof(path), "%s.arp", argv[1]);
  farp = fopen(path, "w");
  if (!fudp || !figmp || !farp) return perror("fopen"), 1;
  struct pollfd pfd[MAX_IF];
  const int nif = argc - 2;
  for (int i = 0; i < nif; i++) {
    snprintf(ifnames[i], IFNAMSIZ, "%s", argv[2 + i]);
    const int s = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ALL));
    if (s < 0) return perror("socket"), 1;
    struct sockaddr_ll sll = {.sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL)};
    sll.sll_ifindex = (int)if_nametoindex(ifnames[i]);
    if (!sll.sll_ifindex || bind(s, (struct sockaddr*)&sll, sizeof(sll)) < 0)
      return perror(ifnames[i]), 1;
    int on = 1, buf = 64 << 20;
    setsockopt(s, SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof(on));
    setsockopt(s, SOL_SOCKET, SO_RCVBUFFORCE, &buf, sizeof(buf));
    pfd[i].fd = s, pfd[i].events = POLLIN;
  }
  (void)signal(SIGTERM, on_sig);
  (void)signal(SIGINT, on_sig);
  uint64_t last_sweep = 0;
  while (!stop) {
    const int r = poll(pfd, nif, 20);
    struct timespec now;
    (void)clock_gettime(CLOCK_REALTIME, &now);
    const uint64_t now_ns = now.tv_sec * 1000000000ull + now.tv_nsec;
    for (int i = 0; r > 0 && i < nif; i++) {
      if (!(pfd[i].revents & POLLIN)) continue;
      for (int burst = 0; burst < 256; burst++) {
        uint8_t pkt[128];
        char ctrl[128];
        struct sockaddr_ll from;
        struct iovec iov = {.iov_base = pkt, .iov_len = sizeof(pkt)};
        struct msghdr m = {.msg_name = &from,
                           .msg_namelen = sizeof(from),
                           .msg_iov = &iov,
                           .msg_iovlen = 1,
                           .msg_control = ctrl,
                           .msg_controllen = sizeof(ctrl)};
        const int len = (int)recvmsg(pfd[i].fd, &m, MSG_DONTWAIT | MSG_TRUNC);
        if (len < 0) break;
        if (len < 28) continue;
        if (from.sll_pkttype != PACKET_OUTGOING && from.sll_pkttype != PACKET_HOST &&
            from.sll_pkttype != PACKET_MULTICAST && from.sll_pkttype != PACKET_BROADCAST)
          continue;
        uint64_t ns = now_ns;
        for (struct cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
          if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMPNS) {
            struct timespec ts;
            memcpy(&ts, CMSG_DATA(c), sizeof(ts));
            ns = ts.tv_sec * 1000000000ull + ts.tv_nsec;
          }
        const int out = from.sll_pkttype == PACKET_OUTGOING;
        if (from.sll_protocol == htons(ETH_P_ARP)) {
          on_arp(i, out, pkt, len < (int)sizeof(pkt) ? len : (int)sizeof(pkt), ns);
          continue;
        }
        if (from.sll_protocol != htons(ETH_P_IP)) continue;
        if (pkt[0] == 0) { /* not an IPv4 header: an MTL pad */
          on_udp(i, out, 0, 0, ns);
          continue;
        }
        const int ihl = (pkt[0] & 0xf) * 4;
        if (pkt[9] == IPPROTO_UDP && ihl + 4 <= (int)sizeof(pkt)) {
          uint32_t dst;
          memcpy(&dst, pkt + 16, 4);
          on_udp(i, out, dst, (uint16_t)((pkt[ihl + 2] << 8) | pkt[ihl + 3]), ns);
        } else if (pkt[9] == IPPROTO_IGMP) {
          const int avail = len < (int)sizeof(pkt) ? len : (int)sizeof(pkt);
          on_igmp(i, out, pkt + ihl, avail - ihl, ns);
        }
      }
    }
    if (now_ns - last_sweep > 20000000ull) {
      for (int i = 0; i < nflows; i++)
        if (flows[i].pkts && now_ns / 1000000 > flows[i].bucket_ms + 2)
          flush_flow(&flows[i]);
      (void)fflush(fudp);
      last_sweep = now_ns;
    }
  }
  for (int i = 0; i < nflows; i++) flush_flow(&flows[i]);
  for (int i = 0; i < nif; i++) {
    struct tpacket_stats st;
    socklen_t sl = sizeof(st);
    if (!getsockopt(pfd[i].fd, SOL_PACKET, PACKET_STATISTICS, &st, &sl))
      fprintf(fudp, "# %s kernel pkts %u drops %u\n", ifnames[i], st.tp_packets,
              st.tp_drops);
  }
  (void)fclose(fudp);
  (void)fclose(figmp);
  (void)fclose(farp);
  return 0;
}
