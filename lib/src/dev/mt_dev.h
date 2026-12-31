/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _MT_LIB_DEV_HEAD_H_
#define _MT_LIB_DEV_HEAD_H_

#include "../mt_main.h"

/* default desc nb for tx and rx */
#define MT_DEV_RX_DESC (4096 / 2)
#define MT_DEV_TX_DESC (4096 / 8)
/* shallowest ice/iavf RX ring the L3 fit gives */
#define MT_DEV_RX_DESC_MIN (4096 / 4)
/* share of a socket's L3 that its ice/iavf RX rings' mbufs may take */
#define MT_DEV_RX_L3_PERCENT (75)
/* tx of a shaped port that frees sent mbufs each burst: 1024 chained video pkts, ~3.8 ms
 * at 1080p59.94, ride out a lost scheduler slice */
#define MT_DEV_TX_DESC_DEEP (4096 / 2)

/* Port link-up detection loop parameters.
 *
 * When "allow_down_init" is NOT set (strict mode):
 *   Total max wait = MT_DEV_LINK_RETRY_COUNT
 *                  * MT_DEV_LINK_POLL_COUNT
 *                  * MT_DEV_LINK_POLL_INTERVAL_MS
 *                  = 3 × 300 × 100ms = 90 seconds
 *
 * When "allow_down_init" IS set (relaxed mode):
 *   Total max wait = MT_DEV_LINK_POLL_COUNT
 *                  * MT_DEV_LINK_POLL_INTERVAL_MS_RELAXED
 *                  = 300 × 10ms = 3 seconds
 */

/** Number of outer retry attempts (strict mode only). */
#define MT_DEV_LINK_RETRY_COUNT 3

/** Number of poll iterations per retry attempt. */
#define MT_DEV_LINK_POLL_COUNT 300

/** Sleep between polls in strict mode (ms). */
#define MT_DEV_LINK_POLL_INTERVAL_MS 100

/** Sleep between polls in relaxed/allow_down_init mode (ms). */
#define MT_DEV_LINK_POLL_INTERVAL_MS_RELAXED 10

/**
 * Upper bound on the EAL argv dev_eal_init() builds: 19 fixed entries plus two per port
 * and two per DMA device. Bump the 19 when adding a fixed option.
 */
#define MT_EAL_MAX_ARGS (19 + 2 * MTL_PORT_MAX + 2 * MTL_DMA_DEV_MAX)

/**
 * Width of the "-l" corelist dev_eal_corelist() builds: main_lcore plus every lcore named
 * individually, at most 10 digits and a separator each, plus the NUL.
 */
#define MT_EAL_LCORES_MAX_LEN ((RTE_MAX_LCORE + 1) * 11 + 1)

/**
 * Width of one EAL port argument: a PCI devarg or a vdev string, with its options.
 * Widest writer is the eth_af_packet vdev at 109 bytes: 54 literal + 6 conversion digits
 * + 48-byte iface + NUL. qpairs takes 5 digits because queue_pair_cnt + 1 on a uint16_t
 * reaches 65536; the iface cap is MTL_PORT_MAX_LEN - 1 less the 15-char
 * "dpdk_af_packet:" prefix. net_af_xdp is 102 and a PCI devarg 89, so 128 leaves 19
 * bytes of margin.
 */
#define MT_EAL_PORT_ARG_MAX_LEN (2 * MTL_PORT_MAX_LEN)

#define MT_TX_MEMPOOL_PREFIX "T_"
#define MT_RX_MEMPOOL_PREFIX "R_"

/* set to 1 to enable the simulated test */
#define MT_DEV_SIMULATE_MALICIOUS_PKT (0)

int mt_dev_get_socket_id(const char* port);

/** The lcore list of MTL_LCORE_ARGUMENT, or NULL when it is not in use. */
const char* mt_dev_env_lcores(const struct mtl_init_params* p);
/* mt_dev_init() has started DPDK in this process, so it cannot do it again. */
bool mt_dev_eal_started(void);
int mt_dev_init(struct mtl_init_params* p, struct mt_kport_info* kport_info);
int mt_dev_uinit(struct mtl_init_params* p);

int mt_dev_create(struct mtl_main_impl* impl);
int mt_dev_free(struct mtl_main_impl* impl);

int mt_dev_start(struct mtl_main_impl* impl);
int mt_dev_stop(struct mtl_main_impl* impl);

struct mt_tx_queue* mt_dev_get_tx_queue(struct mtl_main_impl* impl, enum mtl_port port,
                                        struct mt_txq_flow* flow);
int mt_dev_put_tx_queue(struct mtl_main_impl* impl, struct mt_tx_queue* queue);
static inline uint16_t mt_dev_tx_queue_id(struct mt_tx_queue* queue) {
  return queue->queue_id;
}
int mt_dev_tx_queue_fatal_error(struct mtl_main_impl* impl, struct mt_tx_queue* queue);
/* reads the link of each port into its flag; control path only */
void mt_dev_link_poll(struct mtl_main_impl* impl);
/* the flag of the last mt_dev_link_poll(): no link call, so a tasklet may read it */
static inline bool mt_dev_link_down(struct mtl_main_impl* impl, enum mtl_port port) {
  return rte_atomic32_read(&mt_if(impl, port)->link_down) != 0;
}
int mt_dev_set_tx_bps(struct mtl_main_impl* impl, struct mt_tx_queue* queue,
                      uint64_t bytes_per_sec);
/* consecutive stall limit for per-pad lazy TX queue flushes (past a 32 ms audio batch) */
#define MT_DEV_TX_FLUSH_LAZY_STALL_NS (64 * (uint64_t)NS_PER_MS)

/* returns true once refused lazy-flush pads stall past MT_DEV_TX_FLUSH_LAZY_STALL_NS */
static inline bool mt_dev_tx_flush_stalled(uint64_t now, uint64_t* stall_start) {
  if (!*stall_start) {
    *stall_start = now;
    return false;
  }
  return now > *stall_start && now - *stall_start > MT_DEV_TX_FLUSH_LAZY_STALL_NS;
}

/* frees what the queue holds; on a reclaim port bounded, -EBUSY if it did not drain in
 * time, and with no mbuf for its mark the per-pad loop if lazy_fallback, else -ENOMEM */
int mt_dpdk_flush_tx_queue(struct mtl_main_impl* impl, struct mt_tx_queue* queue,
                           struct rte_mbuf* pad, bool lazy_fallback);
/* since DPDK 26.07 the cleanup of iavf, ice and i40e frees again what a burst freed */
bool mt_dev_tx_done_cleanup_unsafe(struct mtl_main_impl* impl, enum mtl_port port);
int mt_dev_tx_done_cleanup(struct mtl_main_impl* impl, struct mt_tx_queue* queue);
static inline uint16_t mt_dpdk_tx_burst(struct mt_tx_queue* queue,
                                        struct rte_mbuf** tx_pkts, uint16_t nb_pkts) {
  return rte_eth_tx_burst(queue->port_id, queue->queue_id, tx_pkts, nb_pkts);
}
uint16_t mt_dpdk_tx_burst_busy(struct mtl_main_impl* impl, struct mt_tx_queue* queue,
                               struct rte_mbuf** tx_pkts, uint16_t nb_pkts,
                               int timeout_ms);

struct mt_rx_queue* mt_dev_get_rx_queue(struct mtl_main_impl* impl, enum mtl_port port,
                                        struct mt_rxq_flow* flow);
int mt_dev_put_rx_queue(struct mtl_main_impl* impl, struct mt_rx_queue* queue);
static inline uint16_t mt_dev_rx_queue_id(struct mt_rx_queue* queue) {
  return queue->queue_id;
}
static inline uint16_t mt_dpdk_rx_burst(struct mt_rx_queue* queue,
                                        struct rte_mbuf** rx_pkts,
                                        const uint16_t nb_pkts) {
  return rte_eth_rx_burst(queue->port_id, queue->queue_id, rx_pkts, nb_pkts);
}

int mt_dev_if_init(struct mtl_main_impl* impl);
int mt_dev_setup_port(struct mtl_main_impl* impl, struct mt_interface* inf,
                      enum mt_port_type port_type);
int mt_dev_if_uinit(struct mtl_main_impl* impl);
int mt_dev_if_pre_uinit(struct mtl_main_impl* impl);

int mt_dev_tsc_done_action(struct mtl_main_impl* impl);

uint16_t mt_dev_rss_hash_queue(struct mtl_main_impl* impl, enum mtl_port port,
                               uint32_t hash);

int mt_update_admin_port_stats(struct mtl_main_impl* impl);
int mt_read_admin_port_stats(struct mtl_main_impl* impl, enum mtl_port port,
                             struct mtl_port_status* stats);
int mt_reset_admin_port_stats(struct mtl_main_impl* impl);

#endif
