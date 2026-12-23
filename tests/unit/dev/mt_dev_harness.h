/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#ifndef TESTS_UNIT_DEV_MT_DEV_HARNESS_H
#define TESTS_UNIT_DEV_MT_DEV_HARNESS_H

#include <rte_hypervisor.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/ut_tx_ring.h"
#include "mtl_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ut_dev_ctx ut_dev_ctx;

enum ut_dev_event {
  UT_DEV_EVENT_RX_QUEUE_SETUP,
  UT_DEV_EVENT_TX_QUEUE_SETUP,
  UT_DEV_EVENT_TIMESYNC_ENABLE,
  UT_DEV_EVENT_TIMESYNC_READ,
  UT_DEV_EVENT_PORT_START,
  UT_DEV_EVENT_MAC_SET,
  UT_DEV_EVENT_PORT_STOP,
  UT_DEV_EVENT_LINK_READ,
  UT_DEV_EVENT_TM_COMMIT,
  UT_DEV_EVENT_RX_QUEUE_START,
  UT_DEV_EVENT_RX_QUEUE_STOP,
  UT_DEV_EVENT_HDR_SPLIT_BIND,
  UT_DEV_EVENT_HDR_SPLIT_UNBIND,
};

/* The payload segment pool of an RX queue setup. */
enum ut_dev_pool {
  UT_DEV_POOL_NONE,
  UT_DEV_POOL_INIT_PAYLOAD, /* the hdr split pool the queue gets at port init */
  UT_DEV_POOL_OTHER,
};

struct ut_dev_tm_node {
  uint32_t node_id;
  uint32_t parent_node_id;
  uint32_t shaper_profile_id;
};

ut_dev_ctx* ut_dev_create_ctx(void);
void ut_dev_destroy_ctx(ut_dev_ctx* ctx);
void ut_dev_fail_timesync_enable(ut_dev_ctx* ctx, int call, int error);
void ut_dev_fail_timesync_read(ut_dev_ctx* ctx, int call, int error);
/** Injects the rte_eth_dev_start() return; 0 keeps the mocked start successful. */
void ut_dev_fail_port_start(ut_dev_ctx* ctx, int error);
/* nb_tx_q queues of nb_tx_desc, and the tx_rs_thresh the PMD reports; -EINVAL past 4 */
int ut_dev_set_tx_ring(ut_dev_ctx* ctx, uint16_t nb_tx_q, uint16_t nb_tx_desc,
                       uint16_t tx_rs_thresh);
/* tx_free_thresh dev_start_port() set up the queue with, 0 for the PMD default */
uint16_t ut_dev_tx_free_thresh(const ut_dev_ctx* ctx, uint16_t queue);
uint16_t ut_dev_tx_reclaim_rs_thresh(ut_dev_ctx* ctx);
/** Marks port P deep as dev_config_port() would, from its driver, pacing way and user
 * params, without configuring it. Returns the flag. */
bool ut_dev_init_tx_deep(ut_dev_ctx* ctx);
bool ut_dev_tx_deep(const ut_dev_ctx* ctx);
/** mtl_init_params.nb_tx_desc, 0 for none */
void ut_dev_set_user_nb_tx_desc(ut_dev_ctx* ctx, uint16_t nb_tx_desc);
/** Takes the drv info a real port with this ethdev driver name gets. */
void ut_dev_set_driver(ut_dev_ctx* ctx, const char* driver_name);
/** Port R, DPDK port_id 1, a copy of port P as set so far; num_ports 2. */
void ut_dev_add_port_r(ut_dev_ctx* ctx);
void ut_dev_use_non_igc_driver(ut_dev_ctx* ctx);
/** rte_eth_link_get_nowait() of the port reads up or down and returns get_error. */
void ut_dev_set_link(ut_dev_ctx* ctx, bool up, int get_error);
int ut_dev_link_reads(const ut_dev_ctx* ctx);
/** A good TM commit or port start of any port reads both links down for down_ms. */
void ut_dev_drop_link_at_port_restart(ut_dev_ctx* ctx, unsigned int down_ms);
uint64_t ut_dev_link_down_ms_left(const ut_dev_ctx* ctx);
/** Sets MTL_PORT_FLAG_ALLOW_DOWN_INITIALIZATION on the port. */
void ut_dev_allow_port_down(ut_dev_ctx* ctx, enum mtl_port port);
/** The link of the port reads down at all times. */
void ut_dev_set_no_link(ut_dev_ctx* ctx, enum mtl_port port);
/** The ms that the link waits of mt_dev.c asked for. */
uint64_t ut_dev_slept_ms(const ut_dev_ctx* ctx);
bool ut_dev_port_is_down(ut_dev_ctx* ctx, enum mtl_port port);
void ut_dev_set_pmd(ut_dev_ctx* ctx, enum mtl_pmd_type pmd);
/** One mt_dev_link_poll(), the control path read of each port link. */
void ut_dev_link_poll(ut_dev_ctx* ctx);
/** mt_dev_link_down() of port P: the flag the poll set. */
bool ut_dev_link_down(ut_dev_ctx* ctx);
void ut_dev_set_ptp_enabled(ut_dev_ctx* ctx, bool enabled);
/** An ice PF port P with launch time and TSN pacing, with MTL_FLAG_PTP_SHARED_MEMORY if
 * asked. */
void ut_dev_set_tsn_port(ut_dev_ctx* ctx, bool ptp_shared_memory);
void ut_dev_set_port(ut_dev_ctx* ctx, enum mtl_port port, const char* bdf,
                     uint32_t rl_burst_size);
/** Width of the devarg buffer dev_eal_init() passes, so tests cannot pick a wider one. */
size_t ut_dev_pci_devarg_size(void);
void ut_dev_build_pci_devarg(ut_dev_ctx* ctx, enum mtl_port port, char* out, size_t len);
int ut_dev_start_port(ut_dev_ctx* ctx);
/** port_params mac_addr of port P; the fake MAC set records it and returns the error. */
void ut_dev_set_user_mac(ut_dev_ctx* ctx, const uint8_t mac[6]);
void ut_dev_fail_mac_set(ut_dev_ctx* ctx, int error);
/** The devargs that dev_if_init_virtio_user() of port P gives its vdev (NIC MAC
 * aa:bb:cc:00:00:01); "" on Windows. */
const char* ut_dev_virtio_user_args(ut_dev_ctx* ctx);
void ut_dev_mac_set_addr(const ut_dev_ctx* ctx, uint8_t mac[6]);
/** Counts the WARNING lines of MTL from start to stop. */
void ut_dev_log_start(void);
void ut_dev_log_stop(void);
int ut_dev_warn_lines(void);
int ut_dev_create_ports(ut_dev_ctx* ctx);
/** The pacing way mtl_init_params asked of port P, as mt_dev_if_init() copies it. */
void ut_dev_set_tx_pacing(ut_dev_ctx* ctx, enum st21_tx_pacing_way pacing);
/** dev_config_port() of port P with a user nb_tx_desc, 0 for none: the TX ring size it
 * chose, or its error. */
int ut_dev_config_port_nb_tx_desc(ut_dev_ctx* ctx, uint16_t nb_tx_desc);
uint16_t ut_dev_nb_tx_desc(const ut_dev_ctx* ctx);
/* Runs dev_config_rss_reta() on a port with nb_rx_q rx queues and a reta of reta_size. */
int ut_dev_config_rss_reta(ut_dev_ctx* ctx, uint16_t nb_rx_q, uint16_t reta_size);
/* Runs dev_config_port() on an iavf (else ice) port with a user nb_rx_desc, the RX
 * timestamp offload on or off and rx_desc_lim.nb_max. Returns the RX ring size chosen. */
int ut_dev_config_port_nb_rx_desc(ut_dev_ctx* ctx, bool iavf, bool hw_timestamp,
                                  uint16_t nb_rx_desc, uint16_t nb_max);
/** MTL_FLAG_ENABLE_HW_TIMESTAMP of mtl_init_params. */
void ut_dev_set_hw_timestamp(ut_dev_ctx* ctx, bool enabled);
/** RTE_ETH_RX_OFFLOAD_TIMESTAMP in the rx_offload_capa of port P. */
void ut_dev_set_rx_timestamp_capa(ut_dev_ctx* ctx, bool capa);
/** rte_mbuf_dyn_rx_timestamp_register() returns error (< 0); 0 lets it succeed. */
void ut_dev_fail_rx_timestamp_register(ut_dev_ctx* ctx, int error);
/** Runs the RX timestamp step of mt_dev_if_init() for port on the interface of port P,
 * then dev_config_port(): 1 if it requests RTE_ETH_RX_OFFLOAD_TIMESTAMP, 0 if not, or
 * the error of either. */
int ut_dev_config_port_rx_timestamp(ut_dev_ctx* ctx, enum mtl_port port);
/** mt_mbuf_time_stamp() of the sessions reads the NIC RX timestamp of port P. */
bool ut_dev_sessions_hw_timestamp(ut_dev_ctx* ctx);
/* Runs dev_if_init_rx_queues() with MTL_FLAG_RX_MONO_POOL on MTL_PORT_R with nb_rx_q
 * queues and DPDK port_id; queue_ids[q] / port_ids[q] get what each queue would burst
 * from, ports[q] the MTL port it is put back to. */
int ut_dev_init_mono_rx_queues(ut_dev_ctx* ctx, uint16_t nb_rx_q, uint16_t port_id,
                               uint16_t* queue_ids, uint16_t* port_ids,
                               enum mtl_port* ports);
/** dev_rx_desc_by_l3(): the default RX ring size of nb_rx_q queues of elem_size mbufs
 * sharing l3_size bytes of L3, 0 for unknown. */
uint16_t ut_dev_rx_desc_by_l3(uint64_t l3_size, uint32_t nb_rx_q, uint32_t elem_size);
/** The L3 size mt_l3_size() reports for socket; every other socket reports 0. */
void ut_dev_set_l3_size(ut_dev_ctx* ctx, int socket, uint64_t l3_size);
/** The real mt_l3_size() of this host, and its cpulist scaling helper. */
uint64_t ut_dev_host_l3_size(int socket);
uint64_t ut_dev_l3_node_share(uint64_t l3_bytes, const char* node_cpus,
                              const char* l3_cpus);
/** Puts port on socket with mtl_init_params.rx_queues_cnt[port] queues. */
void ut_dev_set_rx_port(ut_dev_ctx* ctx, enum mtl_port port, int socket,
                        uint16_t rx_queues_cnt);
void ut_dev_set_port_pmd(ut_dev_ctx* ctx, enum mtl_port port, enum mtl_pmd_type pmd);
/** dev_info.max_rx_queues of port, as mt_dev_if_init() reads it; 0 before. */
void ut_dev_set_max_rx_queues(ut_dev_ctx* ctx, enum mtl_port port,
                              uint16_t max_rx_queues);
/** The deprecated mtl_init_params.rx_sessions_cnt_max. */
void ut_dev_set_rx_sessions_cnt_max(ut_dev_ctx* ctx, uint16_t cnt);
void ut_dev_set_rx_mono_pool(ut_dev_ctx* ctx);
/** rx_pool_data_size as mtl_init() accepts it from mtl_init_params. */
void ut_dev_set_rx_pool_data_size(ut_dev_ctx* ctx, uint16_t size);
/** dev_socket_rx_queues(): the RX queues the rings of socket's ports will have. */
uint32_t ut_dev_socket_rx_queues(ut_dev_ctx* ctx, int socket);
/** dev_config_port() of port P with the drv info a port of this ethdev driver gets, no
 * user nb_rx_desc and rx_desc_lim.nb_max 4096: the RX ring size chosen, or its error. */
int ut_dev_config_port_driver_nb_rx_desc(ut_dev_ctx* ctx, const char* driver_name);
void ut_dev_set_tasklet_thread(ut_dev_ctx* ctx);
/** What rte_hypervisor_get() reports; RTE_HYPERVISOR_NONE until set. */
void ut_dev_set_hypervisor(ut_dev_ctx* ctx, enum rte_hypervisor hypervisor);
/** dev_force_shared_rxq(), which mt_dev_if_init() runs before it configures any port. */
void ut_dev_force_shared_rxq(ut_dev_ctx* ctx);
/** dev_config_port() of port P with the drv info of this ethdev driver and a user
 * nb_rx_desc: 1 if it marks the port rx_l3_fit, 0 if not, or its error. */
int ut_dev_config_port_rx_l3_fit(ut_dev_ctx* ctx, const char* driver_name,
                                 uint16_t nb_rx_desc);
/** Port P's rx_l3_desc and RX ring after dev_config_port(). */
uint32_t ut_dev_rx_l3_desc(const ut_dev_ctx* ctx);
uint16_t ut_dev_nb_rx_desc(const ut_dev_ctx* ctx);
void ut_dev_set_shared_rx_queue(ut_dev_ctx* ctx);
/** Port P in shared RSS mode, on a dev_info that offers its hash. */
void ut_dev_set_shared_rss(ut_dev_ctx* ctx);
/** Bytes a mbuf of port P's session RX pool takes, as dev_config_port() derives them. */
uint32_t ut_dev_rx_elem_size(ut_dev_ctx* ctx);
/** Creates port P's session RX pool as mt_dev_if_init() does, the mono pool with
 * MTL_FLAG_RX_MONO_POOL: its object size, 0 on failure. */
uint32_t ut_dev_rx_pool_obj_size(ut_dev_ctx* ctx);

/* Runs mt_dev_get_rx_queue() for a hdr split flow with session slots on a port with or
 * without the buffer split offload and runtime RX queue setup, whose one RX queue has or
 * lacks a hdr split pool. True if it got a queue. */
bool ut_dev_get_hdr_split_rx_queue(ut_dev_ctx* ctx, bool has_hdr_split, bool payload_pool,
                                   bool runtime_rx_queue);
bool ut_dev_rx_queue_taken(const ut_dev_ctx* ctx);
/* Injects the mt_hdr_split_bind() return; 0 keeps the bind successful. */
void ut_dev_fail_hdr_split_bind(ut_dev_ctx* ctx, int error);
/* Injects the mt_hdr_split_unbind() return; 0 keeps the unbind successful. */
void ut_dev_fail_hdr_split_unbind(ut_dev_ctx* ctx, int error);
/* Fails rte_eth_dev_rx_queue_start() call number call, counted from 1; 0 fails none. */
void ut_dev_fail_rx_queue_start(ut_dev_ctx* ctx, int call);
/* Runs dev_hdr_split_check() on a port with one hdr split queue, IOVA as VA or PA, the
 * given ring and rx_free_thresh, and mtl_init_params.hdr_split_slots. */
int ut_dev_hdr_split_check(ut_dev_ctx* ctx, bool iova_va, uint16_t nb_rx_desc,
                           uint16_t rx_free_thresh, uint32_t hdr_split_slots);
/* Makes RX queue 0 a hdr split queue, with or without a session on its pool. */
void ut_dev_add_hdr_split_pool(ut_dev_ctx* ctx, bool bound);
/* Sets the rate limit of tx queue 0. */
int ut_dev_set_rl_rate(ut_dev_ctx* ctx, uint64_t bytes_per_sec);
/* Whether the last TM commit ran with the rx_queues_mutex held. */
bool ut_dev_commit_held_rx_queues(const ut_dev_ctx* ctx);
/* Runs dev_hdr_split_nic_buf_ok() for a header pool of data_room bytes on a port of the
 * given MTU, which has one hdr split queue. */
bool ut_dev_hdr_split_nic_buf_ok(ut_dev_ctx* ctx, uint16_t data_room, uint16_t mtu);
/* True if the port still has the buffer split feature and hdr split queues. */
bool ut_dev_has_hdr_split_queues(const ut_dev_ctx* ctx);
/* Runs mt_dev_put_rx_queue() on the one RX queue. */
int ut_dev_put_rx_queue(ut_dev_ctx* ctx);
/* Runs dev_start_port() on a port that can split, whose one RX queue has a payload pool.
 */
int ut_dev_start_hdr_split_port(ut_dev_ctx* ctx);
/* rx_nseg and the payload segment pool of the last rte_eth_rx_queue_setup(). */
int ut_dev_last_rx_nseg(const ut_dev_ctx* ctx);
enum ut_dev_pool ut_dev_last_rx_payload_pool(const ut_dev_ctx* ctx);
/* Runs dev_rx_queue_setup() of a hdr split queue of a port with runtime rx queues, with
 * or without a pool for the headers, with the split of the mtl_hdr_split_mode. The DPDK
 * call returns error. */
int ut_dev_setup_rx_queue(ut_dev_ctx* ctx, bool header_pool, bool split_st2110,
                          int error);
bool ut_dev_last_rx_deferred_start(const ut_dev_ctx* ctx);
/* The split length of the first segment of the last rte_eth_rx_queue_setup(). */
uint32_t ut_dev_last_rx_split_len(const ut_dev_ctx* ctx);
/* Injects the rte_eth_dev_rx_queue_stop() return; 0 keeps the stop successful. */
void ut_dev_fail_rx_queue_stop(ut_dev_ctx* ctx, int error);
/* The hdr split get makes a flow rule; and the rules that live. */
void ut_dev_steer_rx_flow(ut_dev_ctx* ctx);
int ut_dev_rx_flows(const ut_dev_ctx* ctx);
/* Runs dev_if_init_rx_queues() for a system queue and a hdr split queue with
 * mtl_init_params.hdr_split_slots, then the uinit. pool_mbufs: the mbufs asked for the
 * hdr split pool. -EINVAL if the wrong queue has it, -EADDRINUSE if queues are left. */
int ut_dev_init_hdr_split_queues(ut_dev_ctx* ctx, uint32_t slots, bool fail,
                                 uint32_t* pool_mbufs);
/* The hdr split pools that live. */
int ut_dev_hdr_split_pools(const ut_dev_ctx* ctx);
/* Runs mt_dev_init() with a hdr split queue; the mempool ops register returns error. */
int ut_dev_init_ops_register(ut_dev_ctx* ctx, int error);

/* EAL argv builder. rte_eal_init() is stubbed out and fails, which keeps dev_eal_init()'s
 * one-shot guard unlatched, so these may be called repeatedly in one process. */

/** MT_EAL_MAX_ARGS. dev/mt_dev.h includes mt_main.h, which a C++ TU cannot parse
 * (st2110/st_header.h uses _Atomic), so the macros come through here. */
int ut_dev_eal_max_args(void);
/** MT_EAL_LCORES_MAX_LEN, the width of the "-l" argument dev_eal_init() builds. */
int ut_dev_eal_lcores_max_len(void);
/** Derives the "-d" PMD dir beside eal_dir for a missing compiled_dir; 0 if found. */
int ut_dev_eal_pmd_dir(const char* compiled_dir, const char* eal_dir, char* out,
                       size_t len);
/** Has dev_eal_init() see compiled_dir as RTE_EAL_PMD_PATH and librte_eal at
 * eal_lib_path; NULL keeps the real value of either. Copies both. */
void ut_dev_set_eal_pmd_paths(ut_dev_ctx* ctx, const char* compiled_dir,
                              const char* eal_lib_path);
/** Runs dev_eal_init(); returns its ret, always negative because the stub fails. */
int ut_dev_eal_init(ut_dev_ctx* ctx);
int ut_dev_eal_argc(const ut_dev_ctx* ctx);
const char* ut_dev_eal_argv(const ut_dev_ctx* ctx, int index);
/** Times rte_eal_init() was reached, telling a rejected argv from a completed one. */
int ut_dev_eal_init_calls(const ut_dev_ctx* ctx);
void ut_dev_set_num_ports(ut_dev_ctx* ctx, int num_ports);
/** Fills the first num dma_dev_port[] entries with synthetic BDFs. */
void ut_dev_set_dma_dev_ports(ut_dev_ctx* ctx, uint8_t num);
/** Copies lcores, so the caller need not keep it alive. */
void ut_dev_set_lcores(ut_dev_ctx* ctx, uint32_t main_lcore, const char* lcores);
/** The CPU count of the host dev_eal_init() sees; RTE_MAX_LCORE by default. */
void ut_dev_set_cpus(ut_dev_ctx* ctx, long cpus);
void ut_dev_set_iova_mode(ut_dev_ctx* ctx, enum mtl_iova_mode mode);
void ut_dev_set_log_level(ut_dev_ctx* ctx, enum mtl_log_level level);
void ut_dev_enable_rxtx_simd_512(ut_dev_ctx* ctx);

/* Pacing init. The rte_tm_* calls of mt_dev.c go to fakes that record each node add. */

/** An ice or iavf TM port P with its link up, and the user, asking for pacing. */
void ut_dev_set_pacing_port(ut_dev_ctx* ctx, bool iavf, enum st21_tx_pacing_way pacing);
/** The TX queue count of that port, up to 65; 0 or -EINVAL. */
int ut_dev_set_pacing_tx_queues(ut_dev_ctx* ctx, uint16_t nb_tx_q);
void ut_dev_set_shared_txq(ut_dev_ctx* ctx);
void ut_dev_set_user_flags(ut_dev_ctx* ctx, uint64_t flags);
/** Gives the user params a ptp_get_time_fn, the user's PTP source. */
void ut_dev_set_user_ptp_time_fn(ut_dev_ctx* ctx);
void ut_dev_set_tsn_features(ut_dev_ctx* ctx, bool launch_time, bool timesync);
/** Calls mt_dev_get_tx_queue() on port P with bytes_per_sec; returns true if allocated.
 */
bool ut_dev_get_tx_queue_bps(ut_dev_ctx* ctx, uint64_t bytes_per_sec);
/** Whether that call returned with the port's tx_queues_mutex still locked. */
bool ut_dev_tx_queues_left_locked(const ut_dev_ctx* ctx);
/** How many TX queues of port P are active. */
int ut_dev_active_tx_queues(const ut_dev_ctx* ctx);
void ut_dev_set_tx_queues_cnt(ut_dev_ctx* ctx, enum mtl_port port, uint16_t cnt);
void ut_dev_set_tx_sessions_cnt_max(ut_dev_ctx* ctx, uint16_t cnt);
/** The pacing mt_dev_if_init() gives port when the user asks for pacing. */
enum st21_tx_pacing_way ut_dev_if_pacing_way(ut_dev_ctx* ctx, enum mtl_port port,
                                             enum st21_tx_pacing_way pacing);
/** Injects the rte_tm_capabilities_get() return; 0 keeps the port TM capable. */
void ut_dev_fail_tm_capabilities(ut_dev_ctx* ctx, int error);
/** Injects the rte_tm_node_add() return; 0 keeps the fake checking parent and id. */
void ut_dev_fail_tm_node_add(ut_dev_ctx* ctx, int error);
/** Injects the rte_tm_node_add() return of port R. */
void ut_dev_fail_port_r_tm_node_add(ut_dev_ctx* ctx, int error);
/** Fails the call-th TX queue node add (1-based) with error. */
void ut_dev_fail_tm_queue_node_add(ut_dev_ctx* ctx, int call, int error);
/** Fails the next rte_tm_hierarchy_commit() with error, clearing as iavf does. */
void ut_dev_fail_tm_commit(ut_dev_ctx* ctx, int error);
/** Fails each rte_tm_node_shaper_update() with error, -ENOSYS for a PMD without it. */
void ut_dev_fail_tm_shaper_update(ut_dev_ctx* ctx, int error);
int ut_dev_init_pacing(ut_dev_ctx* ctx);
enum st21_tx_pacing_way ut_dev_pacing_way(const ut_dev_ctx* ctx);
int ut_dev_nb_tx_queues(void);
/** Every rte_tm_* call, of any kind. */
int ut_dev_tm_call_count(const ut_dev_ctx* ctx);
int ut_dev_tm_commit_count(const ut_dev_ctx* ctx);
/** Whether port P's tx_queues_mutex was held at the last rte_tm_hierarchy_commit(). */
bool ut_dev_tm_commit_queues_locked(const ut_dev_ctx* ctx);
int ut_dev_tm_shaper_update_count(const ut_dev_ctx* ctx);
/** The shaper updates made while the tx_queues_mutex of port P was free. */
int ut_dev_tm_unlocked_shaper_updates(const ut_dev_ctx* ctx);
int ut_dev_tm_node_count(const ut_dev_ctx* ctx);
struct ut_dev_tm_node ut_dev_tm_node_at(const ut_dev_ctx* ctx, int index);
/** RTE_TM_SHAPER_PROFILE_ID_NONE, so the tests need no DPDK header. */
uint32_t ut_dev_tm_shaper_none(void);
int ut_dev_tx_queue_rl_mapping(const ut_dev_ctx* ctx, int queue);
uint64_t ut_dev_tx_queue_bps(const ut_dev_ctx* ctx, int queue);

int ut_dev_event_count(const ut_dev_ctx* ctx);
enum ut_dev_event ut_dev_event_at(const ut_dev_ctx* ctx, int index);
bool ut_dev_port_started(const ut_dev_ctx* ctx);
bool ut_dev_timesync_feature(const ut_dev_ctx* ctx);

/* Port stats. The writer thread holds the port's stats_lock while it adds
 * UT_DEV_STATS_WRITER_STEP to user_stats_port rx_packets, sleeps 50 ms, then adds it to
 * tx_packets, so a copy taken under the lock always sees the two counters equal. */
#define UT_DEV_STATS_WRITER_STEP (100u)
/** Feeds the stats from the zeroed software counters instead of rte_eth_stats_get(). */
void ut_dev_use_sw_stats(ut_dev_ctx* ctx);
/** Returns once the writer holds the lock mid-update. */
int ut_dev_stats_writer_start(ut_dev_ctx* ctx);
/** Returns -ENOENT if no writer was started. */
int ut_dev_stats_writer_join(ut_dev_ctx* ctx);
/** Starts the writer, as ut_dev_stats_writer_start(), right after mt_dev.c next
 * releases the port's stats_lock. */
void ut_dev_stats_writer_start_on_unlock(ut_dev_ctx* ctx);
int ut_dev_get_port_stats(ut_dev_ctx* ctx, struct mtl_port_status* stats);
int ut_dev_reset_port_stats(ut_dev_ctx* ctx);
void ut_dev_user_port_stats(const ut_dev_ctx* ctx, struct mtl_port_status* stats);

/* TX queue flush and done cleanup of port P, the queues backed by common/ut_tx_ring.h
 * rings and timed by its fake clock. */

/** MT_DEV_TX_CLEANUP_FREES: whether the iavf/ice cleanup frees mbufs, as DPDK 26.07
 * does. Each ctx starts with the build's own. */
void ut_dev_set_tx_cleanup_frees(ut_dev_ctx* ctx, bool frees);
/** Queue queue of port P sends to ring. The port gets its pad from its sys TX pool, as
 * mt_dev_if_init() builds it. */
int ut_dev_attach_tx_ring(ut_dev_ctx* ctx, uint16_t queue, struct ut_txr* ring);
struct rte_mbuf* ut_dev_pad(ut_dev_ctx* ctx);
/** Frees the port pad as mt_dev_if_uinit() does. */
void ut_dev_free_pad(ut_dev_ctx* ctx);
/** The TX callback dev_tx_pkt_check() of queue 0 over pkts. */
uint16_t ut_dev_tx_pkt_check(ut_dev_ctx* ctx, struct rte_mbuf** pkts, uint16_t nb_pkts);
struct rte_mempool* ut_dev_tx_sys_pool(ut_dev_ctx* ctx);
unsigned int ut_dev_sys_tx_pool_in_use(const ut_dev_ctx* ctx);
void ut_dev_set_tx_queue_bps(ut_dev_ctx* ctx, uint16_t queue, uint64_t bps);
/** Allocates a TX queue via mt_dev_get_tx_queue(); returns queue_id or -1. */
int ut_dev_get_tx_queue(ut_dev_ctx* ctx, uint64_t bytes_per_sec, bool launch_time);
/** mt_dev_put_tx_queue() of that queue of port P; returns its result. */
int ut_dev_put_tx_queue(ut_dev_ctx* ctx, uint16_t queue);
/** mt_dev_set_tx_bps() of that queue of port P; returns its result. */
int ut_dev_set_tx_bps(ut_dev_ctx* ctx, uint16_t queue, uint64_t bytes_per_sec);
void ut_dev_set_link_speed(ut_dev_ctx* ctx, uint32_t mbps);
void ut_dev_set_link_down(ut_dev_ctx* ctx, bool down);
/** mt_dpdk_flush_tx_queue() of that queue with the port's pad. */
int ut_dev_flush_tx_queue(ut_dev_ctx* ctx, uint16_t queue);
/** The same flush for a TX recovery, which does without the per-pad loop. */
int ut_dev_recovery_flush_tx_queue(ut_dev_ctx* ctx, uint16_t queue);
int ut_dev_tx_done_cleanup(ut_dev_ctx* ctx, uint16_t queue);

/** dev_tx_sys_pool_elements() of port P with nb_tx_q queues of nb_tx_desc, deep at
 * MT_DEV_TX_DESC_DEEP, the TX mono pool on or off. */
unsigned int ut_dev_tx_sys_pool_elements(ut_dev_ctx* ctx, uint16_t nb_tx_q,
                                         uint16_t nb_tx_desc, bool mono);
/** The mbufs mt_mempool_create_by_ops() gives a pool asked for elements, of no data
 * room. */
unsigned int ut_dev_mempool_size(ut_dev_ctx* ctx, unsigned int elements);
/** The rte_lcore_count() mt_dev.c sees, the unit EAL's 1 for 0. */
void ut_dev_set_lcore_count(ut_dev_ctx* ctx, unsigned int lcore_count);

#ifdef __cplusplus
}
#endif

#endif
