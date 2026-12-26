/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
 * Copyright(c) 2024 Intel Corporation
 */

//clang-format off
#include <linux/bpf.h>
//clang-format off

#include <bpf/bpf_helpers.h>
#include <xdp/parsing_helpers.h>
#include <xdp/xdp_helpers.h>

char LICENSE[] SEC("license") = "Dual BSD/GPL";

struct {
  __uint(type, BPF_MAP_TYPE_HASH);
  __uint(max_entries, 256); /* max 256 filters */
  __type(key, __u16);       /* udp port: 16bit */
  __type(value, __u8);      /* only 1 or 0 */
} udp4_dp_filter SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_XSKMAP);
  __uint(max_entries, 1024); /* max 1024 queues */
  __type(key, __u32);        /* rx queue */
  __type(value, __u32);      /* AF_XDP socket */
} xsks_map SEC(".maps");

struct {
  __uint(priority, 19);
  __uint(XDP_PASS, 0);
  __uint(XDP_DROP, 1);
} XDP_RUN_CONFIG(mtl_dp_filter);

static int __always_inline lookup_udp4_dp(__u16 dp) {
  __u8* value;

  value = bpf_map_lookup_elem(&udp4_dp_filter, &dp);
  if (value && *value != 0) return 1;
  return 0;
}

SEC("xdp")
int mtl_dp_filter(struct xdp_md* ctx) {
  void* data_end = (void*)(long)ctx->data_end;
  void* data = (void*)(long)ctx->data;

  struct hdr_cursor nh;
  struct ethhdr* eth;
  int eth_type;

  nh.pos = data;
  eth_type = parse_ethhdr(&nh, data_end, &eth);
  if (eth_type != bpf_htons(ETH_P_IP)) return XDP_PASS;

  /* fixed size only: the verifier refuses a variable offset without CAP_PERFMON */
  struct iphdr* iphdr = nh.pos;
  struct udphdr* udphdr = (struct udphdr*)(iphdr + 1);
  if ((void*)(udphdr + 1) > data_end) return XDP_PASS;
  if (iphdr->ihl != 5 || iphdr->protocol != IPPROTO_UDP) return XDP_PASS;

  __u16 dst_port = bpf_ntohs(udphdr->dest);
  if (lookup_udp4_dp(dst_port) == 0) return XDP_PASS;

  /* no socket in the map: XDP_DROP goes to the next program, xsk_def_prog of a DPDK port
   */
  return bpf_redirect_map(&xsks_map, ctx->rx_queue_index, XDP_DROP);
}
