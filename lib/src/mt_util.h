/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _MT_LIB_UTIL_HEAD_H_
#define _MT_LIB_UTIL_HEAD_H_

#include "mt_main.h"

/* The copy of the library. Every copy of lib/ goes through this function, so the
 * next line is the one place that selects the backend. It is the libc memcpy:
 * glibc reads the CPU at load time and selects an AVX-512, an AVX2 or an ERMS
 * path, while rte_memcpy takes the path that DPDK was built for, and rte_memcpy
 * measured slower on the RX frame write path. The two areas must not overlap. */
static inline void* mt_memcpy(void* dest, const void* src, size_t n) {
  return memcpy(dest, src, n);
}

static inline bool mt_rtp_len_valid(uint16_t len) {
  if (len <= 0 || len > MTL_PKT_MAX_RTP_BYTES)
    return false;
  else
    return true;
}

/* ip from 224.x.x.x to 239.x.x.x */
static inline bool mt_is_multicast_ip(const uint8_t ip[MTL_IP_ADDR_LEN]) {
  if (ip[0] >= 224 && ip[0] <= 239)
    return true;
  else
    return false;
}

/* if it is a local address area */
static inline bool mt_is_lan_ip(uint8_t ip[MTL_IP_ADDR_LEN], uint8_t sip[MTL_IP_ADDR_LEN],
                                uint8_t netmask[MTL_IP_ADDR_LEN]) {
  for (int i = 0; i < MTL_IP_ADDR_LEN; i++) {
    if ((ip[i] & netmask[i]) != (sip[i] & netmask[i])) return false;
  }

  return true;
}

static inline uint32_t mt_ip_to_u32(uint8_t ip[MTL_IP_ADDR_LEN]) {
  uint32_t group = ((uint32_t)ip[0] << 0);
  group |= ((uint32_t)ip[1] << 8);
  group |= ((uint32_t)ip[2] << 16);
  group |= ((uint32_t)ip[3] << 24);
  return group;
}

static inline void mt_u32_to_ip(uint32_t group, uint8_t ip[MTL_IP_ADDR_LEN]) {
  ip[0] = group >> 0;
  ip[1] = group >> 8;
  ip[2] = group >> 16;
  ip[3] = group >> 24;
}

/* size is the length of bitmap in bytes, idx the bit to address */
bool mt_bitmap_test_and_set(uint8_t* bitmap, size_t size, int idx);
bool mt_bitmap_test(uint8_t* bitmap, size_t size, int idx);
bool mt_bitmap_test_and_unset(uint8_t* bitmap, size_t size, int idx);

/* only for mbuf ring with RING_F_SP_ENQ | RING_F_SC_DEQ */
int mt_ring_dequeue_clean(struct rte_ring* ring);

void mt_mbuf_sanity_check(struct rte_mbuf** mbufs, uint16_t nb, char* tag);

int mt_pacing_train_pad_result_add(struct mtl_main_impl* impl, enum mtl_port port,
                                   uint64_t input_bps, uint64_t queue_bps,
                                   const struct mt_pacing_pad_mix* mix,
                                   float pad_interval);
int mt_pacing_train_pad_result_search(struct mtl_main_impl* impl, enum mtl_port port,
                                      uint64_t input_bps, uint64_t queue_bps,
                                      const struct mt_pacing_pad_mix* mix,
                                      float* pad_interval);

int mt_pacing_train_bps_result_add(struct mtl_main_impl* impl, enum mtl_port port,
                                   uint64_t input_bps, uint64_t profiled_bps);
int mt_pacing_train_bps_result_search(struct mtl_main_impl* impl, enum mtl_port port,
                                      uint64_t input_bps, uint64_t* profiled_bps);
void mt_pacing_train_bps_result_del(struct mtl_main_impl* impl, enum mtl_port port,
                                    uint64_t input_bps, uint64_t profiled_bps);

enum mtl_port mt_port_by_name(struct mtl_main_impl* impl, const char* name);
int mt_build_port_map(struct mtl_main_impl* impl, char** ports, enum mtl_port* maps,
                      int num_ports);

/* logical session port to main(physical) port */
static inline enum mtl_port mt_port_logic2phy(enum mtl_port* maps,
                                              enum mtl_session_port logic) {
  return maps[logic];
}

/* whether any of the num_port session ports is a deep TX port */
static inline bool mt_tx_deep_session(struct mtl_main_impl* impl, enum mtl_port* maps,
                                      int num_port) {
  for (int i = 0; i < num_port; i++)
    if (mt_if_tx_deep(impl, mt_port_logic2phy(maps, i))) return true;
  return false;
}

void st_video_rtp_dump(enum mtl_port port, int idx, char* tag,
                       struct st20_rfc4175_rtp_hdr* rtp);

void mt_mbuf_dump(enum mtl_port port, int idx, char* tag, struct rte_mbuf* m);
void mt_mbuf_dump_hdr(enum mtl_port port, int idx, char* tag, struct rte_mbuf* m);

void mt_lcore_dump();

void mt_eth_link_dump(uint16_t port_id);

/* 7 bits payload type define in RFC3550 */
static inline bool st_is_valid_payload_type(int payload_type) {
  /* Zero means disable the payload_type check */
  if (payload_type >= 0 && payload_type <= 0x7F)
    return true;
  else
    return false;
}

void mt_eth_macaddr_dump(enum mtl_port port, char* tag, struct rte_ether_addr* mac_addr);

/**
 * Compare sequence numbers with wrap-around support.
 * For uint16_t: 0 > 65000 returns true (wrap-around case)
 */
static inline bool mt_seq16_greater(uint16_t a, uint16_t b) {
  uint16_t diff = (uint16_t)(a - b);
  return (diff & 0x8000u) == 0 && diff != 0;
}

/**
 * Compare sequence numbers with wrap-around support.
 * For uint32_t: 0 > 4200000000 returns true (wrap-around case)
 */
static inline bool mt_seq32_greater(uint32_t a, uint32_t b) {
  uint32_t diff = (uint32_t)(a - b);
  return (diff & 0x80000000u) == 0 && diff != 0;
}

struct rte_mbuf* mt_build_pad(struct mtl_main_impl* impl, struct rte_mempool* mempool,
                              enum mtl_port port, uint16_t ether_type, uint16_t len);

int mt_macaddr_get(struct mtl_main_impl* impl, enum mtl_port port,
                   struct rte_ether_addr* mac_addr);

/* default with stack */
#define MT_MEMPOOL_OPS_DEFAULT ("stack")

/* mt_mempool_create_by_ops() colors the pool headers on the DPDK versions its copy of
 * rte_pktmbuf_pool_create_by_ops() was checked against, 21.05 to 26.07; a newer DPDK
 * gets uncolored pools until the copy is checked against it */
#define MT_MEMPOOL_COLORED (RTE_VERSION < RTE_VERSION_NUM(26, 11, 0, 0))

struct rte_mempool* mt_mempool_create_by_ops(struct mtl_main_impl* impl, const char* name,
                                             unsigned int n, unsigned int cache_size,
                                             uint16_t priv_size, uint16_t element_size,
                                             const char* ops_name, int socket_id);

static inline struct rte_mempool* mt_mempool_create(
    struct mtl_main_impl* impl, enum mtl_port port, const char* name, unsigned int n,
    unsigned int cache_size, uint16_t priv_size, uint16_t element_size) {
  return mt_mempool_create_by_ops(impl, name, n, cache_size, priv_size, element_size,
                                  MT_MEMPOOL_OPS_DEFAULT, mt_socket_id(impl, port));
}

static inline struct rte_mempool* mt_mempool_create_by_socket(
    struct mtl_main_impl* impl, const char* name, unsigned int n, unsigned int cache_size,
    uint16_t priv_size, uint16_t element_size, int socket_id) {
  return mt_mempool_create_by_ops(impl, name, n, cache_size, priv_size, element_size,
                                  MT_MEMPOOL_OPS_DEFAULT, socket_id);
}

static inline struct rte_mempool* mt_mempool_create_common(struct mtl_main_impl* impl,
                                                           enum mtl_port port,
                                                           const char* name,
                                                           unsigned int n) {
  return mt_mempool_create(impl, port, name, n, MT_MBUF_CACHE_SIZE,
                           sizeof(struct mt_muf_priv_data), MT_MBUF_DEFAULT_DATA_SIZE);
}

int mt_mempool_free(struct rte_mempool* mp);

void* mt_mempool_mem_addr(struct rte_mempool* mp);
size_t mt_mempool_mem_size(struct rte_mempool* mp);
uint32_t mt_mempool_obj_size(struct rte_mempool* mp);
int mt_mempool_dump(struct rte_mempool* mp);

uint16_t mt_rf1071_check_sum(uint8_t* p, size_t len, bool convert);

struct mt_u64_fifo {
  uint64_t* data;
  int write_idx;
  int read_idx;
  int size;
  int used;
};

struct mt_u64_fifo* mt_u64_fifo_init(int size, int soc_id);
int mt_u64_fifo_uinit(struct mt_u64_fifo* fifo);
int mt_u64_fifo_put(struct mt_u64_fifo* fifo, const uint64_t item);
int mt_u64_fifo_get(struct mt_u64_fifo* fifo, uint64_t* item);
int mt_u64_fifo_put_bulk(struct mt_u64_fifo* fifo, const uint64_t* items, uint32_t n);
int mt_u64_fifo_get_bulk(struct mt_u64_fifo* fifo, uint64_t* items, uint32_t n);
int mt_u64_fifo_read_back(struct mt_u64_fifo* fifo, uint64_t* item);
int mt_u64_fifo_read_front(struct mt_u64_fifo* fifo, uint64_t* item);
int mt_u64_fifo_read_any(struct mt_u64_fifo* fifo, uint64_t* item, int skip);
int mt_u64_fifo_read_any_bulk(struct mt_u64_fifo* fifo, uint64_t* items, uint32_t n,
                              int skip);

static inline int mt_u64_fifo_full(struct mt_u64_fifo* fifo) {
  return fifo->used == fifo->size;
}

static inline int mt_u64_fifo_count(struct mt_u64_fifo* fifo) {
  return fifo->used;
}

static inline int mt_u64_fifo_free_count(struct mt_u64_fifo* fifo) {
  return fifo->size - fifo->used;
}

/* only for the mbuf fifo */
int mt_fifo_mbuf_clean(struct mt_u64_fifo* fifo);

struct mt_cvt_dma_ctx {
  struct mt_u64_fifo* fifo;
  int* tran;
  int* done;
};

struct mt_cvt_dma_ctx* mt_cvt_dma_ctx_init(int fifo_size, int soc_id, int type_num);
int mt_cvt_dma_ctx_uinit(struct mt_cvt_dma_ctx* ctx);
int mt_cvt_dma_ctx_push(struct mt_cvt_dma_ctx* ctx, int type);
int mt_cvt_dma_ctx_pop(struct mt_cvt_dma_ctx* ctx);
static inline int mt_cvt_dma_ctx_get_done(struct mt_cvt_dma_ctx* ctx, int type) {
  return ctx->done[type];
}

static inline int mt_cvt_dma_ctx_get_tran(struct mt_cvt_dma_ctx* ctx, int type) {
  return ctx->tran[type];
}

int mt_run_cmd(const char* cmd, char* out, size_t out_len);

int mt_ip_addr_check(uint8_t* ip);

int st_tx_dest_info_check(struct st_tx_dest_info* src, int num_ports);

/* true if dst mutes one of its num_ports ports */
static inline bool st_tx_dest_info_mutes(const struct st_tx_dest_info* dst,
                                         int num_ports) {
  for (int i = 0; i < num_ports; i++)
    if (dst->mute[i]) return true;
  return false;
}

int st_rx_source_info_check(struct st_rx_source_info* src, int num_ports);

/* true if src detaches one of its num_ports ports */
static inline bool st_rx_source_info_detaches(const struct st_rx_source_info* src,
                                              int num_ports) {
  for (int i = 0; i < num_ports; i++)
    if (src->detach[i]) return true;
  return false;
}

/* true if port i of src has the addresses the port has: ip, source filter and udp port */
static inline bool st_rx_source_info_addr_same(const struct st_rx_source_info* src, int i,
                                               const uint8_t ip[MTL_IP_ADDR_LEN],
                                               const uint8_t sip[MTL_IP_ADDR_LEN],
                                               uint16_t udp_port) {
  return !memcmp(ip, src->ip_addr[i], MTL_IP_ADDR_LEN) &&
         !memcmp(sip, src->mcast_sip_addr[i], MTL_IP_ADDR_LEN) &&
         udp_port == src->udp_port[i];
}

/* true if port i of src is the source the port has: detach state and addresses */
static inline bool st_rx_source_info_port_same(const struct st_rx_source_info* src, int i,
                                               bool detached,
                                               const uint8_t ip[MTL_IP_ADDR_LEN],
                                               const uint8_t sip[MTL_IP_ADDR_LEN],
                                               uint16_t udp_port) {
  return detached == src->detach[i] &&
         st_rx_source_info_addr_same(src, i, ip, sip, udp_port);
}

/* the IOVA of each hugepage of the frame's size bytes, for a DMA in IOVA PA mode */
int st_frame_trans_init_page_table(struct st_frame_trans* frame, size_t size,
                                   int socket_id, int s_idx);

int st_frame_trans_uinit(struct st_frame_trans* frame, void* device);

int st_vsync_calculate(struct mtl_main_impl* impl, struct st_vsync_info* vsync);

uint16_t mt_random_port(uint16_t base_port);

static inline const char* mt_string_safe(const char* msg) {
  return msg ? msg : "null";
}

static inline void mt_mbuf_refcnt_inc_bulk(struct rte_mbuf** mbufs, uint16_t nb) {
  struct rte_mbuf* m = NULL;
  for (uint16_t i = 0; i < nb; i++) {
    m = mbufs[i];
    while (m) {
      rte_mbuf_refcnt_update(m, 1);
      m = m->next;
    }
  }
}

static inline bool mt_udp_matched(const struct mt_rxq_flow* flow,
                                  const struct mt_udp_hdr* hdr) {
  const struct rte_ipv4_hdr* ipv4 = &hdr->ipv4;
  const struct rte_udp_hdr* udp = &hdr->udp;
  bool ip_matched, port_matched;

  if (flow->flags & MT_RXQ_FLOW_F_NO_IP) {
    ip_matched = true;
  } else {
    ip_matched = mt_is_multicast_ip(flow->dip_addr)
                     ? (ipv4->dst_addr == *(uint32_t*)flow->dip_addr)
                     : (ipv4->src_addr == *(uint32_t*)flow->dip_addr);
  }
  if (flow->flags & MT_RXQ_FLOW_F_NO_PORT) {
    port_matched = true;
  } else {
    port_matched = ntohs(udp->dst_port) == flow->dst_port;
  }

  if (ip_matched && port_matched)
    return true;
  else
    return false;
}

#ifdef WINDOWSENV
static inline int mt_fd_set_nonbolck(int fd) {
  MTL_MAY_UNUSED(fd);
  return -ENOTSUP;
}
#else
static inline int mt_fd_set_nonbolck(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  flags |= O_NONBLOCK;
  return fcntl(fd, F_SETFL, flags);
}
#endif

static inline int mt_mkstemps(char* template, int suffix_len) {
#ifdef WINDOWSENV
  template[strlen(template) - suffix_len] = '\0';
  return mkstemp(template);
#else
  return mkstemps(template, suffix_len);
#endif
}

const char* mt_dpdk_afxdp_port2if(const char* port);
const char* mt_dpdk_afpkt_port2if(const char* port);
const char* mt_kernel_port2if(const char* port);
const char* mt_native_afxdp_port2if(const char* port);

int mt_user_info_init(struct mt_user_info* info);

struct mt_cpu_usage {
  uint64_t user;
  uint64_t nice;
  uint64_t system;
  uint64_t idle;
  uint64_t iowait;
  uint64_t irq;
  uint64_t softirq;
  uint64_t steal;
};

int mt_read_cpu_usage(struct mt_cpu_usage* usages, int* cpu_ids, int num_cpus);

double mt_calculate_cpu_usage(struct mt_cpu_usage* prev, struct mt_cpu_usage* curr);

bool mt_file_exists(const char* filename);

int mt_sysfs_write_uint32(const char* path, uint32_t value);

/* l3_bytes scaled by node_cpus' share of l3_cpus, 0 unless l3_cpus holds all of them */
uint64_t mt_l3_node_share(uint64_t l3_bytes, const char* node_cpus, const char* l3_cpus);
/* bytes of the unified L3 that holds NUMA socket's cpus, its share on SNC, else 0 */
uint64_t mt_l3_size(int socket);

/* Sapphire, Emerald or Granite Rapids, or Intel family 19 and later, by cpuid display
 * family and model */
bool mt_cpu_spr_or_newer(bool intel, uint32_t family, uint32_t model);
/* the display family and model of the cpuid leaf 1 eax */
void mt_cpu_family_model(uint32_t eax, uint32_t* family, uint32_t* model);
/* GenuineIntel and the cpuid display family and model, false and 0 without cpuid */
void mt_cpu_signature(bool* intel, uint32_t* family, uint32_t* model);

uint32_t mt_softrss(uint32_t* input_tuple, uint32_t input_len);

static inline void mt_stat_u64_init(struct mt_stat_u64* stat) {
  stat->max = 0;
  stat->min = (uint64_t)-1;
  stat->sum = 0;
  stat->cnt = 0;
}

static inline void mt_stat_u64_update(struct mt_stat_u64* stat, uint64_t new) {
  stat->max = RTE_MAX(stat->max, new);
  stat->min = RTE_MIN(stat->min, new);
  stat->sum += new;
  stat->cnt++;
}

#endif
