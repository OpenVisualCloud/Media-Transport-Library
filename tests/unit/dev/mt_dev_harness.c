/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#define _GNU_SOURCE /* as mt_main.h, before any system header */
#include <dlfcn.h>
#include <pthread.h>
#include <rte_hypervisor.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "common/ut_tx_ring.h"
#include "dev/mt_dev_harness.h"
#include "mt_main.h"
#include "mt_sch.h"
#include "mt_stat.h"

/* Wider than MT_EAL_MAX_ARGS so an argc past that bound can be recorded, and compared
 * against it, without the harness overflowing in turn. */
#define UT_DEV_EAL_ARGV_MAX (256)
#define UT_DEV_TX_QUEUES (4)
/* one past the 64 queues of the 8 PF queue groups of 8 */
#define UT_DEV_TX_QUEUES_MAX (65)
#define UT_DEV_TM_NODES_MAX (96)
/* dev_rl_shaper_add() takes profile ids 1..MT_MAX_RL_ITEMS */
#define UT_DEV_TM_PROFILES_MAX (MT_MAX_RL_ITEMS + 1)
#define UT_DEV_INIT_PAYLOAD_POOL ((struct rte_mempool*)(uintptr_t)0x20)
#define UT_DEV_HDR_SPLIT_SLOTS ((struct mt_hdr_split_slots*)(uintptr_t)0x40)

struct ut_dev_ctx {
  struct mtl_main_impl impl;
  struct mt_rx_queue rx_queue;
  struct mt_tx_queue tx_queues[UT_DEV_TX_QUEUES_MAX];
  struct mt_rx_queue rx_queue_r;
  struct mt_tx_queue tx_queues_r[UT_DEV_TX_QUEUES_MAX];
  struct mt_kport_info kport_info;
  char* lcores;
  char* compiled_pmd_dir;
  char* eal_lib_path;
  int eal_init_calls;
  int eal_argc;
  char* eal_argv[UT_DEV_EAL_ARGV_MAX];
  long cpus;
  enum ut_dev_event events[32];
  int event_count;
  int timesync_enable_calls;
  int fail_timesync_call;
  int fail_timesync_error;
  int timesync_read_calls;
  int fail_timesync_read_call;
  int fail_timesync_read_error;
  int fail_port_start_error;
  int fail_mac_set_error;
  char hotplug_args[256];
  struct rte_ether_addr mac_set_addr;
  uint64_t rx_offloads;
  int fail_rx_timestamp_register_error;
  bool link_stub;
  bool link_up;
  int link_get_error;
  int link_reads;
  unsigned int restart_link_down_ms;
  uint64_t slept_ms;
  uint64_t link_up_at_ms;
  bool no_link[MTL_PORT_MAX];
  uint16_t tx_free_thresh[UT_DEV_TX_QUEUES];
  uint16_t last_rx_nseg;
  bool last_rx_deferred_start;
  uint32_t last_rx_split_len; /* of the first segment */
  int fail_rx_queue_setup_error;
  int fail_rx_queue_stop_error;
  int fail_ops_register_error;
  bool fail_hdr_split_pool;
  int hdr_split_pools; /* created, not freed */
  int flows;           /* created, not freed */
  uint32_t hdr_split_pool_mbufs;
  bool steer_flow;
  struct rte_mempool* last_rx_payload_pool;
  int fail_hdr_split_bind_error;
  int fail_hdr_split_unbind_error;
  uint16_t mtu;
  struct mt_hdr_split_pool bound_pool;
  struct mt_hdr_split_slots bound_slots;
  int rx_queue_start_calls;
  int fail_rx_queue_start_call;
  uint64_t last_shaper_rate;
  struct mtl_port_status sw_stats;
  pthread_t stats_writer;
  bool stats_writer_started;
  rte_atomic32_t stats_writer_holding;
  bool stats_writer_on_unlock;
  struct ut_dev_tm_node tm_nodes[UT_DEV_TM_NODES_MAX];
  int tm_node_count;
  bool tm_profiles[UT_DEV_TM_PROFILES_MAX];
  int tm_call_count;
  int tm_commit_count;
  bool tm_commit_queues_locked; /* the last commit ran under the port's tx_queues_mutex */
  bool tm_commit_rx_queues_locked;
  int fail_tm_capabilities_error;
  int fail_tm_node_add_error;
  int fail_port_r_tm_node_add_error;
  int tm_queue_node_adds;
  int fail_tm_queue_node_add_call;
  int fail_tm_queue_node_add_error;
  int fail_tm_commit_error;
  int tm_shaper_update_count;
  int tm_unlocked_shaper_updates;
  int fail_tm_shaper_update_error;
  bool tx_queues_left_locked; /* by the last ut_dev_get_tx_queue_bps() */
  struct rte_mempool* sys_tx_pool;
  int l3_socket;
  uint64_t l3_size;
  unsigned int lcore_count;
  enum rte_hypervisor hypervisor;
};

static struct ut_dev_ctx* ut_active_ctx;
static bool ut_dev_tx_cleanup_frees;

/* the fake clock once a test starts it */
static uint64_t ut_dev_tsc(struct mtl_main_impl* impl) {
  return ut_clock_on() ? ut_clock_tick() : mt_get_tsc(impl);
}

static int ut_rte_eth_rx_queue_setup(uint16_t port_id, uint16_t rx_queue_id,
                                     uint16_t nb_rx_desc, unsigned int socket_id,
                                     const struct rte_eth_rxconf* rx_conf,
                                     struct rte_mempool* mb_pool);
static int ut_rte_eth_tx_queue_setup(uint16_t port_id, uint16_t tx_queue_id,
                                     uint16_t nb_tx_desc, unsigned int socket_id,
                                     const struct rte_eth_txconf* tx_conf);
static const struct rte_eth_rxtx_callback* ut_rte_eth_add_tx_callback(
    uint16_t port_id, uint16_t queue_id, rte_tx_callback_fn fn, void* user_param);
static int ut_rte_eth_timesync_enable(uint16_t port_id);
static int ut_rte_eth_timesync_read_time(uint16_t port_id, struct timespec* time);
static int ut_rte_eth_link_get_nowait(uint16_t port_id, struct rte_eth_link* link);
static void ut_mt_sleep_ms(unsigned int ms);
static int ut_mt_sch_mrg_init(struct mtl_main_impl* impl, int data_quota_mbs_limit);
static struct mtl_sch_impl* ut_mt_sch_get(struct mtl_main_impl* impl, int quota_mbs,
                                          enum mt_sch_type type, mt_sch_mask_t mask);
static int ut_mt_stat_register(struct mtl_main_impl* impl, mt_stat_cb_t cb, void* priv,
                               const char* name);
static int ut_rte_eth_dev_start(uint16_t port_id);
static int ut_rte_eth_dev_default_mac_addr_set(uint16_t port_id,
                                               struct rte_ether_addr* mac_addr);
static int ut_rte_eth_dev_rx_queue_start(uint16_t port_id, uint16_t rx_queue_id);
static int ut_rte_eth_dev_rx_queue_stop(uint16_t port_id, uint16_t rx_queue_id);
static int ut_rte_eth_dev_get_mtu(uint16_t port_id, uint16_t* mtu);
struct mt_hdr_split_pool;
struct mt_hdr_split_slots;
static int ut_mt_hdr_split_ops_register(void);
static struct mt_hdr_split_pool* ut_mt_hdr_split_pool_create(const char* name,
                                                             uint32_t nb_mbufs,
                                                             uint32_t nb_scratch,
                                                             uint32_t scratch_size,
                                                             int socket_id);
static int ut_mt_hdr_split_pool_free(struct mt_hdr_split_pool* hp);
static struct mt_rx_flow_rsp* ut_mt_rx_flow_create(struct mtl_main_impl* impl,
                                                   enum mtl_port port, uint16_t q,
                                                   struct mt_rxq_flow* flow);
static int ut_mt_rx_flow_free(struct mtl_main_impl* impl, enum mtl_port port,
                              struct mt_rx_flow_rsp* rsp);
static int ut_mt_hdr_split_bind(struct mt_hdr_split_pool* hp,
                                struct mt_hdr_split_slots* slots);
static int ut_mt_hdr_split_unbind(struct mt_hdr_split_pool* hp);
static int ut_rte_eth_dev_stop(uint16_t port_id);
static int ut_rte_eth_stats_reset(uint16_t port_id);
static int ut_rte_eth_promiscuous_enable(uint16_t port_id);
static int ut_rte_eal_init(int argc, char** argv);
#ifndef WINDOWSENV /* dev_if_init_virtio_user() calls them on Linux alone */
static int ut_rte_eth_macaddr_get(uint16_t port_id, struct rte_ether_addr* mac_addr);
static int ut_rte_eal_hotplug_add(const char* busname, const char* devname,
                                  const char* drvargs);
#endif
static int ut_rte_mbuf_dyn_rx_timestamp_register(int* field_offset, uint64_t* flag) {
  if (ut_active_ctx->fail_rx_timestamp_register_error)
    return ut_active_ctx->fail_rx_timestamp_register_error;
  *field_offset = 128;
  *flag = RTE_BIT64(40);
  return 0;
}

static int ut_rte_eth_dev_configure(uint16_t port_id, uint16_t nb_rx_q, uint16_t nb_tx_q,
                                    const struct rte_eth_conf* conf);
static int ut_rte_eth_dev_adjust_nb_rx_tx_desc(uint16_t port_id, uint16_t* nb_rx_desc,
                                               uint16_t* nb_tx_desc);
static int ut_rte_eth_dev_get_supported_ptypes(uint16_t port_id, uint32_t ptype_mask,
                                               uint32_t* ptypes, int num);
static int ut_rte_tm_capabilities_get(uint16_t port_id, struct rte_tm_capabilities* cap,
                                      struct rte_tm_error* error);
static int ut_rte_tm_node_add(uint16_t port_id, uint32_t node_id, uint32_t parent_node_id,
                              uint32_t priority, uint32_t weight, uint32_t level_id,
                              const struct rte_tm_node_params* params,
                              struct rte_tm_error* error);
static int ut_rte_tm_node_delete(uint16_t port_id, uint32_t node_id,
                                 struct rte_tm_error* error);
static int ut_rte_tm_shaper_profile_add(uint16_t port_id, uint32_t shaper_profile_id,
                                        const struct rte_tm_shaper_params* profile,
                                        struct rte_tm_error* error);
static int ut_rte_tm_hierarchy_commit(uint16_t port_id, int clear_on_fail,
                                      struct rte_tm_error* error);
static int ut_rte_tm_node_shaper_update(uint16_t port_id, uint32_t node_id,
                                        uint32_t shaper_profile_id,
                                        struct rte_tm_error* error);
static void ut_rte_spinlock_unlock(rte_spinlock_t* sl);
static uint64_t ut_mt_l3_size(int socket);
static unsigned int ut_rte_lcore_count(void);
static enum rte_hypervisor ut_rte_hypervisor_get(void);
static int ut_rte_mbuf_dyn_rx_timestamp_register(int* field_offset, uint64_t* flag);

/* unused with a DPDK before 25.11: dev_eal_init() calls sysconf() only from 25.11 */
static __attribute__((unused)) long ut_sysconf(int name);
#ifndef WINDOWSENV
/* the PMD directory of the EAL: mt_dev.c finds it with dladdr() on Linux alone */
static int ut_dladdr(const void* addr, Dl_info* info);
static const char* ut_dev_compiled_pmd_dir(void);
static const char ut_dev_real_pmd_dir[] = RTE_EAL_PMD_PATH;

#undef RTE_EAL_PMD_PATH
#define RTE_EAL_PMD_PATH ut_dev_compiled_pmd_dir()
#define dladdr ut_dladdr
#endif
#define sysconf ut_sysconf
#define rte_eth_rx_queue_setup ut_rte_eth_rx_queue_setup
#define rte_eth_tx_queue_setup ut_rte_eth_tx_queue_setup
#define rte_eth_add_tx_callback ut_rte_eth_add_tx_callback
#define rte_eth_timesync_enable ut_rte_eth_timesync_enable
#define rte_eth_timesync_read_time ut_rte_eth_timesync_read_time
#define rte_eth_link_get_nowait ut_rte_eth_link_get_nowait
#define mt_sleep_ms ut_mt_sleep_ms
#define mt_sch_mrg_init ut_mt_sch_mrg_init
#define mt_sch_get ut_mt_sch_get
#define mt_stat_register ut_mt_stat_register
#define rte_eth_dev_start ut_rte_eth_dev_start
#define rte_eth_dev_default_mac_addr_set ut_rte_eth_dev_default_mac_addr_set
#define rte_eth_dev_rx_queue_start ut_rte_eth_dev_rx_queue_start
#define rte_eth_dev_rx_queue_stop ut_rte_eth_dev_rx_queue_stop
#define rte_eth_dev_get_mtu ut_rte_eth_dev_get_mtu
#define mt_hdr_split_ops_register ut_mt_hdr_split_ops_register
#define mt_hdr_split_pool_create ut_mt_hdr_split_pool_create
#define mt_hdr_split_pool_free ut_mt_hdr_split_pool_free
#define mt_rx_flow_create ut_mt_rx_flow_create
#define mt_rx_flow_free ut_mt_rx_flow_free
#define mt_hdr_split_bind ut_mt_hdr_split_bind
#define mt_hdr_split_unbind ut_mt_hdr_split_unbind
#define rte_eth_dev_stop ut_rte_eth_dev_stop
#define rte_eth_stats_reset ut_rte_eth_stats_reset
#define rte_eth_promiscuous_enable ut_rte_eth_promiscuous_enable
#define rte_eal_init ut_rte_eal_init
#ifndef WINDOWSENV
#define rte_eth_macaddr_get ut_rte_eth_macaddr_get
#define rte_eal_hotplug_add ut_rte_eal_hotplug_add
#endif
#define rte_eth_dev_configure ut_rte_eth_dev_configure
#define rte_eth_dev_adjust_nb_rx_tx_desc ut_rte_eth_dev_adjust_nb_rx_tx_desc
#define rte_eth_dev_get_supported_ptypes ut_rte_eth_dev_get_supported_ptypes
#define rte_tm_capabilities_get ut_rte_tm_capabilities_get
#define rte_tm_node_add ut_rte_tm_node_add
#define rte_tm_node_delete ut_rte_tm_node_delete
#define rte_tm_shaper_profile_add ut_rte_tm_shaper_profile_add
#define rte_tm_hierarchy_commit ut_rte_tm_hierarchy_commit
#define rte_tm_node_shaper_update ut_rte_tm_node_shaper_update
#define rte_spinlock_unlock ut_rte_spinlock_unlock
#define rte_eth_tx_burst ut_eth_tx_burst
#define rte_eth_tx_done_cleanup ut_eth_tx_done_cleanup
#define mt_get_tsc ut_dev_tsc
#define mt_l3_size ut_mt_l3_size
#define rte_lcore_count ut_rte_lcore_count
#define rte_hypervisor_get ut_rte_hypervisor_get
#define rte_mbuf_dyn_rx_timestamp_register ut_rte_mbuf_dyn_rx_timestamp_register
#define MT_DEV_TX_CLEANUP_FREES (ut_dev_tx_cleanup_frees)
/* The pacing tests cover the iavf queue rate clear, which needs DPDK 26.07.91_mtl_. */
#define MT_DEV_HAS_IAVF_TM_QOS_CHECK
#include "dev/mt_dev.c"
#undef rte_hypervisor_get
#undef rte_lcore_count
#undef mt_l3_size
#undef mt_get_tsc
#undef rte_eth_tx_done_cleanup
#undef rte_eth_tx_burst
#undef rte_spinlock_unlock
#undef rte_tm_node_shaper_update
#undef rte_tm_hierarchy_commit
#undef rte_tm_shaper_profile_add
#undef rte_tm_node_delete
#undef rte_tm_node_add
#undef rte_tm_capabilities_get
#undef rte_eth_dev_get_supported_ptypes
#undef rte_eth_dev_adjust_nb_rx_tx_desc
#undef rte_eth_dev_configure
#undef rte_eal_init
#undef rte_eth_promiscuous_enable
#undef rte_eth_stats_reset
#undef rte_eth_dev_stop
#undef rte_eth_dev_default_mac_addr_set
#undef mt_hdr_split_unbind
#undef mt_hdr_split_bind
#undef mt_rx_flow_free
#undef mt_rx_flow_create
#undef mt_hdr_split_pool_free
#undef mt_hdr_split_pool_create
#undef mt_hdr_split_ops_register
#undef rte_eth_dev_get_mtu
#undef rte_eth_dev_rx_queue_stop
#undef rte_eth_dev_rx_queue_start
#undef rte_eth_dev_start
#undef mt_stat_register
#undef mt_sch_get
#undef mt_sch_mrg_init
#undef mt_sleep_ms
#undef rte_eth_link_get_nowait
#undef rte_eth_timesync_read_time
#undef rte_eth_timesync_enable
#undef rte_eth_add_tx_callback
#undef rte_eth_tx_queue_setup
#undef rte_eth_rx_queue_setup
#undef sysconf
#undef dladdr

#ifndef WINDOWSENV
static int ut_dladdr(const void* addr, Dl_info* info) {
  if (!ut_active_ctx || !ut_active_ctx->eal_lib_path) return dladdr(addr, info);
  memset(info, 0, sizeof(*info));
  info->dli_fname = ut_active_ctx->eal_lib_path;
  return 1;
}
#endif

static long ut_sysconf(int name) {
  if (name == _SC_NPROCESSORS_CONF && ut_active_ctx) return ut_active_ctx->cpus;
  return sysconf(name);
}

#ifndef WINDOWSENV
static const char* ut_dev_compiled_pmd_dir(void) {
  if (!ut_active_ctx || !ut_active_ctx->compiled_pmd_dir) return ut_dev_real_pmd_dir;
  return ut_active_ctx->compiled_pmd_dir;
}
#endif

static void ut_dev_record(enum ut_dev_event event) {
  if (ut_active_ctx && ut_active_ctx->event_count < (int)RTE_DIM(ut_active_ctx->events))
    ut_active_ctx->events[ut_active_ctx->event_count++] = event;
}

static int ut_rte_eth_rx_queue_setup(uint16_t port_id, uint16_t rx_queue_id,
                                     uint16_t nb_rx_desc, unsigned int socket_id,
                                     const struct rte_eth_rxconf* rx_conf,
                                     struct rte_mempool* mb_pool) {
  (void)port_id;
  (void)rx_queue_id;
  (void)nb_rx_desc;
  (void)socket_id;
  (void)mb_pool;
  ut_dev_record(UT_DEV_EVENT_RX_QUEUE_SETUP);
  ut_active_ctx->last_rx_nseg = rx_conf->rx_nseg;
  ut_active_ctx->last_rx_deferred_start = rx_conf->rx_deferred_start;
  ut_active_ctx->last_rx_payload_pool =
      rx_conf->rx_nseg == 2 ? rx_conf->rx_seg[1].split.mp : NULL;
  ut_active_ctx->last_rx_split_len =
      rx_conf->rx_nseg == 2 ? rx_conf->rx_seg[0].split.length : 0;
  return ut_active_ctx->fail_rx_queue_setup_error;
}

static int ut_rte_eth_dev_get_mtu(uint16_t port_id, uint16_t* mtu) {
  (void)port_id;
  *mtu = ut_active_ctx->mtu;
  return 0;
}

static int ut_mt_hdr_split_ops_register(void) {
  return ut_active_ctx->fail_ops_register_error;
}

static struct mt_hdr_split_pool* ut_mt_hdr_split_pool_create(const char* name,
                                                             uint32_t nb_mbufs,
                                                             uint32_t nb_scratch,
                                                             uint32_t scratch_size,
                                                             int socket_id) {
  (void)name;
  (void)nb_scratch;
  (void)scratch_size;
  (void)socket_id;
  if (ut_active_ctx->fail_hdr_split_pool) return NULL;
  ut_active_ctx->hdr_split_pools++;
  ut_active_ctx->hdr_split_pool_mbufs = nb_mbufs;
  ut_active_ctx->bound_pool.mp = UT_DEV_INIT_PAYLOAD_POOL;
  return &ut_active_ctx->bound_pool;
}

static int ut_mt_hdr_split_pool_free(struct mt_hdr_split_pool* hp) {
  (void)hp;
  ut_active_ctx->hdr_split_pools--;
  return 0;
}

static struct mt_rx_flow_rsp* ut_mt_rx_flow_create(struct mtl_main_impl* impl,
                                                   enum mtl_port port, uint16_t q,
                                                   struct mt_rxq_flow* flow) {
  (void)impl;
  (void)port;
  (void)q;
  (void)flow;
  ut_active_ctx->flows++;
  return (struct mt_rx_flow_rsp*)(uintptr_t)0x60;
}

static int ut_mt_rx_flow_free(struct mtl_main_impl* impl, enum mtl_port port,
                              struct mt_rx_flow_rsp* rsp) {
  (void)impl;
  (void)port;
  (void)rsp;
  ut_active_ctx->flows--;
  return 0;
}

static int ut_rte_eth_dev_rx_queue_start(uint16_t port_id, uint16_t rx_queue_id) {
  (void)port_id;
  (void)rx_queue_id;
  ut_dev_record(UT_DEV_EVENT_RX_QUEUE_START);
  ut_active_ctx->rx_queue_start_calls++;
  if (ut_active_ctx->rx_queue_start_calls == ut_active_ctx->fail_rx_queue_start_call)
    return -EIO;
  return 0;
}

static int ut_rte_eth_dev_rx_queue_stop(uint16_t port_id, uint16_t rx_queue_id) {
  (void)port_id;
  (void)rx_queue_id;
  ut_dev_record(UT_DEV_EVENT_RX_QUEUE_STOP);
  return ut_active_ctx->fail_rx_queue_stop_error;
}

static int ut_mt_hdr_split_bind(struct mt_hdr_split_pool* hp,
                                struct mt_hdr_split_slots* slots) {
  ut_dev_record(UT_DEV_EVENT_HDR_SPLIT_BIND);
  if (!ut_active_ctx->fail_hdr_split_bind_error) hp->slots = slots;
  return ut_active_ctx->fail_hdr_split_bind_error;
}

static int ut_mt_hdr_split_unbind(struct mt_hdr_split_pool* hp) {
  ut_dev_record(UT_DEV_EVENT_HDR_SPLIT_UNBIND);
  if (!ut_active_ctx->fail_hdr_split_unbind_error) hp->slots = NULL;
  return ut_active_ctx->fail_hdr_split_unbind_error;
}

static int ut_rte_eth_tx_queue_setup(uint16_t port_id, uint16_t tx_queue_id,
                                     uint16_t nb_tx_desc, unsigned int socket_id,
                                     const struct rte_eth_txconf* tx_conf) {
  (void)port_id;
  (void)nb_tx_desc;
  (void)socket_id;
  if (tx_queue_id < UT_DEV_TX_QUEUES)
    ut_active_ctx->tx_free_thresh[tx_queue_id] = tx_conf->tx_free_thresh;
  ut_dev_record(UT_DEV_EVENT_TX_QUEUE_SETUP);
  return 0;
}

static const struct rte_eth_rxtx_callback* ut_rte_eth_add_tx_callback(
    uint16_t port_id, uint16_t queue_id, rte_tx_callback_fn fn, void* user_param) {
  (void)port_id;
  (void)queue_id;
  (void)fn;
  (void)user_param;
  return (const struct rte_eth_rxtx_callback*)(uintptr_t)1;
}

static int ut_rte_eth_timesync_enable(uint16_t port_id) {
  (void)port_id;
  ut_dev_record(UT_DEV_EVENT_TIMESYNC_ENABLE);
  ut_active_ctx->timesync_enable_calls++;
  if (ut_active_ctx->timesync_enable_calls == ut_active_ctx->fail_timesync_call)
    return ut_active_ctx->fail_timesync_error;
  return 0;
}

static int ut_rte_eth_link_get_nowait(uint16_t port_id, struct rte_eth_link* link) {
  if (!ut_active_ctx || !ut_active_ctx->link_stub)
    return rte_eth_link_get_nowait(port_id, link);
  ut_active_ctx->link_reads++;
  ut_dev_record(UT_DEV_EVENT_LINK_READ);
  memset(link, 0, sizeof(*link));
  bool no_link = port_id < MTL_PORT_MAX && ut_active_ctx->no_link[port_id];
  link->link_status = ut_active_ctx->link_up && !no_link &&
                      ut_active_ctx->slept_ms >= ut_active_ctx->link_up_at_ms;
  return ut_active_ctx->link_get_error;
}

/* the main scheduler of a mt_dev_create() that gets to its end; it starts no lcore */
static struct mtl_sch_impl ut_dev_main_sch;

static int ut_mt_sch_mrg_init(struct mtl_main_impl* impl, int data_quota_mbs_limit) {
  (void)impl;
  (void)data_quota_mbs_limit;
  return 0;
}

static struct mtl_sch_impl* ut_mt_sch_get(struct mtl_main_impl* impl, int quota_mbs,
                                          enum mt_sch_type type, mt_sch_mask_t mask) {
  (void)impl;
  (void)quota_mbs;
  (void)type;
  (void)mask;
  return &ut_dev_main_sch;
}

/* the ctx has no stat manager */
static int ut_mt_stat_register(struct mtl_main_impl* impl, mt_stat_cb_t cb, void* priv,
                               const char* name) {
  (void)impl;
  (void)cb;
  (void)priv;
  (void)name;
  return 0;
}

/* the waits of mt_dev.c advance the time of the link stub, not the wall clock */
static void ut_mt_sleep_ms(unsigned int ms) {
  if (ut_active_ctx) ut_active_ctx->slept_ms += ms;
}

static int ut_rte_eth_timesync_read_time(uint16_t port_id, struct timespec* time) {
  (void)port_id;
  ut_dev_record(UT_DEV_EVENT_TIMESYNC_READ);
  ut_active_ctx->timesync_read_calls++;
  if (ut_active_ctx->timesync_read_calls == ut_active_ctx->fail_timesync_read_call)
    return ut_active_ctx->fail_timesync_read_error;
  time->tv_sec = 1;
  time->tv_nsec = 0;
  return 0;
}

static int ut_rte_eth_dev_start(uint16_t port_id) {
  (void)port_id;
  ut_dev_record(UT_DEV_EVENT_PORT_START);
  if (!ut_active_ctx->fail_port_start_error)
    ut_active_ctx->link_up_at_ms =
        ut_active_ctx->slept_ms + ut_active_ctx->restart_link_down_ms;
  return ut_active_ctx->fail_port_start_error;
}

static int ut_rte_eth_dev_default_mac_addr_set(uint16_t port_id,
                                               struct rte_ether_addr* mac_addr) {
  (void)port_id;
  ut_dev_record(UT_DEV_EVENT_MAC_SET);
  ut_active_ctx->mac_set_addr = *mac_addr;
  return ut_active_ctx->fail_mac_set_error;
}

#ifndef WINDOWSENV
static int ut_rte_eth_macaddr_get(uint16_t port_id, struct rte_ether_addr* mac_addr) {
  static const struct rte_ether_addr nic = {{0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x01}};

  (void)port_id;
  *mac_addr = nic;
  return 0;
}

static int ut_rte_eal_hotplug_add(const char* busname, const char* devname,
                                  const char* drvargs) {
  (void)busname;
  (void)devname;
  snprintf(ut_active_ctx->hotplug_args, sizeof(ut_active_ctx->hotplug_args), "%s",
           drvargs);
  return -ENODEV;
}
#endif

static int ut_rte_eth_dev_stop(uint16_t port_id) {
  (void)port_id;
  ut_dev_record(UT_DEV_EVENT_PORT_STOP);
  return 0;
}

static int ut_rte_eth_stats_reset(uint16_t port_id) {
  (void)port_id;
  return 0;
}

static int ut_rte_eth_promiscuous_enable(uint16_t port_id) {
  (void)port_id;
  return 0;
}

static int ut_rte_eal_init(int argc, char** argv) {
  ut_dev_ctx* ctx = ut_active_ctx;

  ctx->eal_init_calls++;
  ctx->eal_argc = argc;
  /* argv entries point at dev_eal_init()'s stack locals, so copy them out. */
  for (int i = 0; i < argc && i < UT_DEV_EAL_ARGV_MAX; i++) {
    ctx->eal_argv[i] = strdup(argv[i]);
    if (!ctx->eal_argv[i]) return -ENOMEM;
  }
  /* Fail so dev_eal_init() returns before latching its one-shot eal_initted guard. */
  return -1;
}

static int ut_rte_eth_dev_configure(uint16_t port_id, uint16_t nb_rx_q, uint16_t nb_tx_q,
                                    const struct rte_eth_conf* conf) {
  (void)port_id;
  (void)nb_rx_q;
  (void)nb_tx_q;
  if (ut_active_ctx) ut_active_ctx->rx_offloads = conf->rxmode.offloads;
  return 0;
}

/* Clamps to rx_desc_lim.nb_max, as the real one does. */
static int ut_rte_eth_dev_adjust_nb_rx_tx_desc(uint16_t port_id, uint16_t* nb_rx_desc,
                                               uint16_t* nb_tx_desc) {
  (void)port_id;
  (void)nb_tx_desc;
  *nb_rx_desc = RTE_MIN(*nb_rx_desc,
                        ut_active_ctx->impl.inf[MTL_PORT_P].dev_info.rx_desc_lim.nb_max);
  return 0;
}

static int ut_rte_eth_dev_get_supported_ptypes(uint16_t port_id, uint32_t ptype_mask,
                                               uint32_t* ptypes, int num) {
  (void)port_id;
  (void)ptype_mask;
  (void)ptypes;
  (void)num;
  return 0;
}

static int ut_rte_tm_capabilities_get(uint16_t port_id, struct rte_tm_capabilities* cap,
                                      struct rte_tm_error* error) {
  (void)port_id;
  (void)cap;
  (void)error;
  ut_active_ctx->tm_call_count++;
  return ut_active_ctx->fail_tm_capabilities_error;
}

/* the TM tree of the stub is the tree of port P; port R has only a node add fault */
static bool ut_tm_of_port_r(uint16_t port_id) {
  return ut_active_ctx->impl.user_para.num_ports > 1 &&
         port_id == ut_active_ctx->impl.inf[MTL_PORT_R].port_id;
}

static int ut_rte_tm_node_add(uint16_t port_id, uint32_t node_id, uint32_t parent_node_id,
                              uint32_t priority, uint32_t weight, uint32_t level_id,
                              const struct rte_tm_node_params* params,
                              struct rte_tm_error* error) {
  ut_dev_ctx* ctx = ut_active_ctx;

  (void)priority;
  (void)weight;
  (void)level_id;
  (void)error;
  ctx->tm_call_count++;
  if (ut_tm_of_port_r(port_id)) return ctx->fail_port_r_tm_node_add_error;
  if (ctx->fail_tm_node_add_error) return ctx->fail_tm_node_add_error;
  if (node_id < UT_DEV_TX_QUEUES &&
      ++ctx->tm_queue_node_adds == ctx->fail_tm_queue_node_add_call)
    return ctx->fail_tm_queue_node_add_error;
  if (ctx->tm_node_count >= UT_DEV_TM_NODES_MAX) return -ENOSPC;
  /* As in the real PMD: a duplicate id, a second root, or an unknown parent fails. */
  bool is_root = parent_node_id == RTE_TM_NODE_ID_NULL;
  bool root_found = false;
  bool parent_found = false;
  for (int i = 0; i < ctx->tm_node_count; i++) {
    if (ctx->tm_nodes[i].node_id == node_id) return -EINVAL;
    if (ctx->tm_nodes[i].parent_node_id == RTE_TM_NODE_ID_NULL) root_found = true;
    if (ctx->tm_nodes[i].node_id == parent_node_id) parent_found = true;
  }
  if (is_root && root_found) return -EINVAL;
  if (!is_root && !parent_found) return -EINVAL;
  ctx->tm_nodes[ctx->tm_node_count].node_id = node_id;
  ctx->tm_nodes[ctx->tm_node_count].parent_node_id = parent_node_id;
  ctx->tm_nodes[ctx->tm_node_count].shaper_profile_id = params->shaper_profile_id;
  ctx->tm_node_count++;
  return 0;
}

static int ut_rte_tm_node_delete(uint16_t port_id, uint32_t node_id,
                                 struct rte_tm_error* error) {
  ut_dev_ctx* ctx = ut_active_ctx;

  (void)error;
  ctx->tm_call_count++;
  if (ut_tm_of_port_r(port_id)) return 0;
  /* As in the real PMD: an unknown id or a node with children fails. */
  for (int i = 0; i < ctx->tm_node_count; i++)
    if (ctx->tm_nodes[i].parent_node_id == node_id) return -EINVAL;
  for (int i = 0; i < ctx->tm_node_count; i++) {
    if (ctx->tm_nodes[i].node_id != node_id) continue;
    ctx->tm_nodes[i] = ctx->tm_nodes[--ctx->tm_node_count];
    return 0;
  }
  return -EINVAL;
}

static int ut_rte_tm_shaper_profile_add(uint16_t port_id, uint32_t shaper_profile_id,
                                        const struct rte_tm_shaper_params* profile,
                                        struct rte_tm_error* error) {
  ut_dev_ctx* ctx = ut_active_ctx;

  (void)profile;
  (void)error;
  ctx->tm_call_count++;
  if (ut_tm_of_port_r(port_id)) return 0;
  /* As in the real PMD: an id in use fails, even after the nodes using it are deleted. */
  if (shaper_profile_id >= UT_DEV_TM_PROFILES_MAX || ctx->tm_profiles[shaper_profile_id])
    return -EINVAL;
  ctx->tm_profiles[shaper_profile_id] = true;
  return 0;
}

static int ut_rte_tm_hierarchy_commit(uint16_t port_id, int clear_on_fail,
                                      struct rte_tm_error* error) {
  ut_dev_ctx* ctx = ut_active_ctx;
  int ret = ctx->fail_tm_commit_error;

  (void)port_id;
  (void)error;
  ctx->tm_call_count++;
  ctx->tm_commit_count++;
  ut_dev_record(UT_DEV_EVENT_TM_COMMIT);
  pthread_mutex_t* queues = &ctx->impl.inf[MTL_PORT_P].tx_queues_mutex;
  ctx->tm_commit_queues_locked = pthread_mutex_trylock(queues) == EBUSY;
  if (!ctx->tm_commit_queues_locked) pthread_mutex_unlock(queues);
  queues = &ctx->impl.inf[MTL_PORT_P].rx_queues_mutex;
  ctx->tm_commit_rx_queues_locked = pthread_mutex_trylock(queues) == EBUSY;
  if (!ctx->tm_commit_rx_queues_locked) pthread_mutex_unlock(queues);
  ctx->fail_tm_commit_error = 0;
  /* as iavf: a failed commit with clear_on_fail drops every node and profile */
  if (ret && clear_on_fail) {
    ctx->tm_node_count = 0;
    memset(ctx->tm_profiles, 0, sizeof(ctx->tm_profiles));
  }
  if (!ret) ctx->link_up_at_ms = ctx->slept_ms + ctx->restart_link_down_ms;
  return ret;
}

static int ut_rte_tm_node_shaper_update(uint16_t port_id, uint32_t node_id,
                                        uint32_t shaper_profile_id,
                                        struct rte_tm_error* error) {
  ut_dev_ctx* ctx = ut_active_ctx;

  (void)port_id;
  (void)error;
  ctx->tm_call_count++;
  ctx->tm_shaper_update_count++;
  pthread_mutex_t* lock = &ctx->impl.inf[MTL_PORT_P].tx_queues_mutex;
  if (pthread_mutex_trylock(lock) == 0) {
    ctx->tm_unlocked_shaper_updates++;
    mt_pthread_mutex_unlock(lock);
  }
  if (ctx->fail_tm_shaper_update_error) return ctx->fail_tm_shaper_update_error;
  /* As in the real PMD: an unknown node or profile fails. */
  if (shaper_profile_id != RTE_TM_SHAPER_PROFILE_ID_NONE &&
      (shaper_profile_id >= UT_DEV_TM_PROFILES_MAX ||
       !ctx->tm_profiles[shaper_profile_id]))
    return -EINVAL;
  for (int i = 0; i < ctx->tm_node_count; i++) {
    if (ctx->tm_nodes[i].node_id != node_id) continue;
    ctx->tm_nodes[i].shaper_profile_id = shaper_profile_id;
    return 0;
  }
  return -EINVAL;
}

static uint64_t ut_mt_l3_size(int socket) {
  ut_dev_ctx* ctx = ut_active_ctx;
  return ctx && socket == ctx->l3_socket ? ctx->l3_size : 0;
}

/* the real reader: mt_util.h, included under the #define, declared ut_mt_l3_size() */
uint64_t mt_l3_size(int socket);

uint64_t ut_dev_host_l3_size(int socket) {
  return mt_l3_size(socket);
}

uint64_t ut_dev_l3_node_share(uint64_t l3_bytes, const char* node_cpus,
                              const char* l3_cpus) {
  return mt_l3_node_share(l3_bytes, node_cpus, l3_cpus);
}

static unsigned int ut_rte_lcore_count(void) {
  ut_dev_ctx* ctx = ut_active_ctx;
  return ctx && ctx->lcore_count ? ctx->lcore_count : rte_lcore_count();
}

void ut_dev_set_lcore_count(ut_dev_ctx* ctx, unsigned int lcore_count) {
  ctx->lcore_count = lcore_count;
}

/* the host is no guest unless a test says so, whatever it runs on */
static enum rte_hypervisor ut_rte_hypervisor_get(void) {
  ut_dev_ctx* ctx = ut_active_ctx;
  return ctx ? ctx->hypervisor : RTE_HYPERVISOR_NONE;
}

void ut_dev_set_hypervisor(ut_dev_ctx* ctx, enum rte_hypervisor hypervisor) {
  ctx->hypervisor = hypervisor;
}

ut_dev_ctx* ut_dev_create_ctx(void) {
  ut_dev_ctx* ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return NULL;

  ctx->impl.type = MT_HANDLE_MAIN;
  ctx->impl.user_para.num_ports = 1;
  ctx->impl.user_para.flags = MTL_FLAG_PTP_ENABLE;
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  inf->parent = &ctx->impl;
  inf->port = MTL_PORT_P;
  inf->port_id = 0;
  inf->drv_info.drv_type = MT_DRV_IGC;
  inf->drv_info.port_type = MT_PORT_PF;
  inf->nb_rx_q = 1;
  inf->nb_tx_q = 1;
  inf->nb_rx_desc = 128;
  inf->nb_tx_desc = 128;
  inf->rx_queues = &ctx->rx_queue;
  inf->tx_queues = &ctx->tx_queues[0];
  for (int q = 0; q < UT_DEV_TX_QUEUES_MAX; q++) {
    ctx->tx_queues[q].rl_shapers_mapping = -1;
    ctx->tx_queues[q].queue_id = q;
  }
  inf->rx_mbuf_pool = (struct rte_mempool*)(uintptr_t)1;
  /* a zeroed winpthreads mutex is not valid, unlike a glibc one */
  mt_pthread_mutex_init(&inf->tx_queues_mutex, NULL);
  ctx->cpus = RTE_MAX_LCORE;
  ut_dev_tx_cleanup_frees = RTE_VERSION >= RTE_VERSION_NUM(26, 7, 0, 0);
  ut_active_ctx = ctx;
  return ctx;
}

void ut_dev_destroy_ctx(ut_dev_ctx* ctx) {
  if (ut_active_ctx == ctx) ut_active_ctx = NULL;
  mt_pthread_mutex_destroy(&ctx->impl.inf[MTL_PORT_P].tx_queues_mutex);
  dev_if_free_pad(&ctx->impl.inf[MTL_PORT_P]);
  rte_mempool_free(ctx->sys_tx_pool);
  for (int i = 0; i < UT_DEV_EAL_ARGV_MAX; i++) free(ctx->eal_argv[i]);
  free(ctx->lcores);
  free(ctx->compiled_pmd_dir);
  free(ctx->eal_lib_path);
  free(ctx);
}

void ut_dev_fail_timesync_enable(ut_dev_ctx* ctx, int call, int error) {
  ctx->fail_timesync_call = call;
  ctx->fail_timesync_error = error;
}

void ut_dev_fail_timesync_read(ut_dev_ctx* ctx, int call, int error) {
  ctx->fail_timesync_read_call = call;
  ctx->fail_timesync_read_error = error;
}

void ut_dev_fail_port_start(ut_dev_ctx* ctx, int error) {
  ctx->fail_port_start_error = error;
}

int ut_dev_set_tx_ring(ut_dev_ctx* ctx, uint16_t nb_tx_q, uint16_t nb_tx_desc,
                       uint16_t tx_rs_thresh) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  if (nb_tx_q > UT_DEV_TX_QUEUES) return -EINVAL;
  inf->nb_tx_q = nb_tx_q;
  inf->nb_tx_desc = nb_tx_desc;
  inf->dev_info.default_txconf.tx_rs_thresh = tx_rs_thresh;
  return 0;
}

uint16_t ut_dev_tx_free_thresh(const ut_dev_ctx* ctx, uint16_t queue) {
  return queue < UT_DEV_TX_QUEUES ? ctx->tx_free_thresh[queue] : 0;
}

uint16_t ut_dev_tx_reclaim_rs_thresh(ut_dev_ctx* ctx) {
  return mt_if_tx_reclaim_rs_thresh(&ctx->impl, MTL_PORT_P);
}

bool ut_dev_init_tx_deep(ut_dev_ctx* ctx) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  inf->tx_deep = dev_tx_deep(inf);
  return inf->tx_deep;
}

bool ut_dev_tx_deep(const ut_dev_ctx* ctx) {
  return ctx->impl.inf[MTL_PORT_P].tx_deep;
}

void ut_dev_set_user_nb_tx_desc(ut_dev_ctx* ctx, uint16_t nb_tx_desc) {
  ctx->impl.user_para.nb_tx_desc = nb_tx_desc;
}

void ut_dev_set_driver(ut_dev_ctx* ctx, const char* driver_name) {
  parse_driver_info(driver_name, &ctx->impl.inf[MTL_PORT_P].drv_info);
}

void ut_dev_add_port_r(ut_dev_ctx* ctx) {
  struct mt_interface* p = &ctx->impl.inf[MTL_PORT_P];
  struct mt_interface* r = &ctx->impl.inf[MTL_PORT_R];

  *r = *p;
  r->port = MTL_PORT_R;
  r->port_id = 1;
  r->rx_queues = &ctx->rx_queue_r;
  r->tx_queues = &ctx->tx_queues_r[0];
  ctx->impl.user_para.num_ports = 2;
}

void ut_dev_use_non_igc_driver(ut_dev_ctx* ctx) {
  ctx->impl.inf[MTL_PORT_P].drv_info.drv_type = MT_DRV_ICE;
}

void ut_dev_set_ptp_enabled(ut_dev_ctx* ctx, bool enabled) {
  if (enabled)
    ctx->impl.user_para.flags |= MTL_FLAG_PTP_ENABLE;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_PTP_ENABLE;
}

void ut_dev_set_tsn_port(ut_dev_ctx* ctx, bool ptp_shared_memory) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  inf->drv_info.drv_type = MT_DRV_ICE;
  inf->tx_pacing_way = ST21_TX_PACING_WAY_TSN;
  inf->feature |= MT_IF_FEATURE_TX_OFFLOAD_SEND_ON_TIMESTAMP | MT_IF_FEATURE_TIMESYNC;
  if (ptp_shared_memory) ctx->impl.user_para.flags |= MTL_FLAG_PTP_SHARED_MEMORY;
}

void ut_dev_set_port(ut_dev_ctx* ctx, enum mtl_port port, const char* bdf,
                     uint32_t rl_burst_size) {
  struct mtl_init_params* p = &ctx->impl.user_para;

  snprintf(p->port[port], MTL_PORT_MAX_LEN, "%s", bdf);
  p->port_params[port].rl_burst_size = rl_burst_size;
}

size_t ut_dev_pci_devarg_size(void) {
  return MT_EAL_PORT_ARG_MAX_LEN;
}

void ut_dev_build_pci_devarg(ut_dev_ctx* ctx, enum mtl_port port, char* out, size_t len) {
  dev_build_pci_devarg(&ctx->impl.user_para, port, out, len);
}

void ut_dev_set_user_mac(ut_dev_ctx* ctx, const uint8_t mac[6]) {
  memcpy(ctx->impl.user_para.port_params[MTL_PORT_P].mac_addr, mac, MTL_MAC_ADDR_LEN);
}

void ut_dev_fail_mac_set(ut_dev_ctx* ctx, int error) {
  ctx->fail_mac_set_error = error;
}

void ut_dev_mac_set_addr(const ut_dev_ctx* ctx, uint8_t mac[6]) {
  memcpy(mac, ctx->mac_set_addr.addr_bytes, MTL_MAC_ADDR_LEN);
}

static int ut_dev_warns;

static void ut_dev_log_printer(enum mtl_log_level level, const char* format, ...) {
  (void)format;
  if (level == MTL_LOG_LEVEL_WARNING) ut_dev_warns++;
}

void ut_dev_log_start(void) {
  ut_dev_warns = 0;
  mtl_set_log_printer(ut_dev_log_printer);
}

void ut_dev_log_stop(void) {
  mtl_set_log_printer(NULL);
}

int ut_dev_warn_lines(void) {
  return ut_dev_warns;
}

int ut_dev_start_port(ut_dev_ctx* ctx) {
  ut_active_ctx = ctx;
  return dev_start_port(&ctx->impl.inf[MTL_PORT_P]);
}

const char* ut_dev_virtio_user_args(ut_dev_ctx* ctx) {
  ut_active_ctx = ctx;
  ctx->hotplug_args[0] = '\0';
  dev_if_init_virtio_user(&ctx->impl.inf[MTL_PORT_P]);
  return ctx->hotplug_args;
}

int ut_dev_config_port_nb_rx_desc(ut_dev_ctx* ctx, bool iavf, bool hw_timestamp,
                                  uint16_t nb_rx_desc, uint16_t nb_max) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  int ret;

  inf->drv_info.drv_type = iavf ? MT_DRV_IAVF : MT_DRV_ICE;
  if (hw_timestamp) inf->feature |= MT_IF_FEATURE_RX_OFFLOAD_TIMESTAMP;
  inf->dev_info.rx_desc_lim.nb_max = nb_max;
  ctx->impl.user_para.nb_rx_desc = nb_rx_desc;
  ut_active_ctx = ctx;
  ret = dev_config_port(inf);
  return ret < 0 ? ret : inf->nb_rx_desc;
}

void ut_dev_set_hw_timestamp(ut_dev_ctx* ctx, bool enabled) {
  if (enabled)
    ctx->impl.user_para.flags |= MTL_FLAG_ENABLE_HW_TIMESTAMP;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_ENABLE_HW_TIMESTAMP;
}

void ut_dev_set_rx_timestamp_capa(ut_dev_ctx* ctx, bool capa) {
  struct rte_eth_dev_info* dev_info = &ctx->impl.inf[MTL_PORT_P].dev_info;

  if (capa)
    dev_info->rx_offload_capa |= RTE_ETH_RX_OFFLOAD_TIMESTAMP;
  else
    dev_info->rx_offload_capa &= ~RTE_ETH_RX_OFFLOAD_TIMESTAMP;
}

void ut_dev_fail_rx_timestamp_register(ut_dev_ctx* ctx, int error) {
  ctx->fail_rx_timestamp_register_error = error;
}

int ut_dev_config_port_rx_timestamp(ut_dev_ctx* ctx, enum mtl_port port) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  int ret;

  ut_active_ctx = ctx;
  inf->port = port;
  ret = dev_if_init_rx_timestamp(inf);
  inf->port = MTL_PORT_P;
  if (ret < 0) return ret;
  ret = dev_config_port(inf);
  if (ret < 0) return ret;
  return (ctx->rx_offloads & RTE_ETH_RX_OFFLOAD_TIMESTAMP) ? 1 : 0;
}

bool ut_dev_sessions_hw_timestamp(ut_dev_ctx* ctx) {
  return mt_if_has_offload_timestamp(&ctx->impl, MTL_PORT_P);
}

int ut_dev_init_mono_rx_queues(ut_dev_ctx* ctx, uint16_t nb_rx_q, uint16_t port_id,
                               uint16_t* queue_ids, uint16_t* port_ids,
                               enum mtl_port* ports) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_R];
  enum mtl_port saved_port = inf->port;
  uint16_t saved_port_id = inf->port_id, saved_nb_rx_q = inf->nb_rx_q;
  struct mt_rx_queue* saved_rx_queues = inf->rx_queues;
  uint64_t flags = ctx->impl.user_para.flags;
  int ret;

  if (ut_eal_init() < 0) return -EIO;
  ctx->impl.user_para.flags |= MTL_FLAG_RX_MONO_POOL;
  inf->port = MTL_PORT_R;
  inf->port_id = port_id;
  inf->nb_rx_q = nb_rx_q;
  ret = dev_if_init_rx_queues(&ctx->impl, inf);
  if (!ret) {
    for (uint16_t q = 0; q < nb_rx_q; q++) {
      queue_ids[q] = inf->rx_queues[q].queue_id;
      port_ids[q] = inf->rx_queues[q].port_id;
      ports[q] = inf->rx_queues[q].port;
    }
    mt_rte_free(inf->rx_queues);
  }
  inf->port = saved_port;
  inf->port_id = saved_port_id;
  inf->nb_rx_q = saved_nb_rx_q;
  inf->rx_queues = saved_rx_queues;
  ctx->impl.user_para.flags = flags;
  return ret;
}

uint16_t ut_dev_rx_desc_by_l3(uint64_t l3_size, uint32_t nb_rx_q, uint32_t elem_size) {
  return dev_rx_desc_by_l3(l3_size, nb_rx_q, elem_size);
}

void ut_dev_set_l3_size(ut_dev_ctx* ctx, int socket, uint64_t l3_size) {
  ctx->l3_socket = socket;
  ctx->l3_size = l3_size;
}

void ut_dev_set_rx_port(ut_dev_ctx* ctx, enum mtl_port port, int socket,
                        uint16_t rx_queues_cnt) {
  ctx->impl.inf[port].socket_id = socket;
  ctx->impl.user_para.rx_queues_cnt[port] = rx_queues_cnt;
}

void ut_dev_set_port_pmd(ut_dev_ctx* ctx, enum mtl_port port, enum mtl_pmd_type pmd) {
  ctx->impl.user_para.pmd[port] = pmd;
}

void ut_dev_set_max_rx_queues(ut_dev_ctx* ctx, enum mtl_port port,
                              uint16_t max_rx_queues) {
  ctx->impl.inf[port].dev_info.max_rx_queues = max_rx_queues;
}

void ut_dev_set_rx_sessions_cnt_max(ut_dev_ctx* ctx, uint16_t cnt) {
  ctx->impl.user_para.rx_sessions_cnt_max = cnt;
}

void ut_dev_set_rx_mono_pool(ut_dev_ctx* ctx) {
  ctx->impl.user_para.flags |= MTL_FLAG_RX_MONO_POOL;
}

void ut_dev_set_rx_pool_data_size(ut_dev_ctx* ctx, uint16_t size) {
  ctx->impl.rx_pool_data_size = size;
}

uint32_t ut_dev_socket_rx_queues(ut_dev_ctx* ctx, int socket) {
  return dev_socket_rx_queues(&ctx->impl, socket);
}

int ut_dev_config_port_driver_nb_rx_desc(ut_dev_ctx* ctx, const char* driver_name) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  int ret;

  parse_driver_info(driver_name, &inf->drv_info);
  inf->dev_info.rx_desc_lim.nb_max = 4096;
  ctx->impl.user_para.nb_rx_desc = 0;
  ut_active_ctx = ctx;
  ret = dev_config_port(inf);
  return ret < 0 ? ret : inf->nb_rx_desc;
}

void ut_dev_force_shared_rxq(ut_dev_ctx* ctx) {
  dev_force_shared_rxq(&ctx->impl);
}

int ut_dev_config_port_rx_l3_fit(ut_dev_ctx* ctx, const char* driver_name,
                                 uint16_t nb_rx_desc) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  int ret;

  parse_driver_info(driver_name, &inf->drv_info);
  inf->dev_info.rx_desc_lim.nb_max = 4096;
  ctx->impl.user_para.nb_rx_desc = nb_rx_desc;
  ut_active_ctx = ctx;
  ret = dev_config_port(inf);
  return ret < 0 ? ret : inf->rx_l3_fit;
}

uint32_t ut_dev_rx_l3_desc(const ut_dev_ctx* ctx) {
  return ctx->impl.inf[MTL_PORT_P].rx_l3_desc;
}

uint16_t ut_dev_nb_rx_desc(const ut_dev_ctx* ctx) {
  return ctx->impl.inf[MTL_PORT_P].nb_rx_desc;
}

void ut_dev_set_tasklet_thread(ut_dev_ctx* ctx) {
  ctx->impl.user_para.flags |= MTL_FLAG_TASKLET_THREAD;
}

void ut_dev_set_shared_rx_queue(ut_dev_ctx* ctx) {
  ctx->impl.user_para.flags |= MTL_FLAG_SHARED_RX_QUEUE;
}

void ut_dev_set_shared_rss(ut_dev_ctx* ctx) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  inf->rss_mode = MTL_RSS_MODE_L3_L4;
  inf->dev_info.flow_type_rss_offloads |= RTE_ETH_RSS_NONFRAG_IPV4_UDP;
}

uint32_t ut_dev_rx_elem_size(ut_dev_ctx* ctx) {
  return dev_rx_elem_size(&ctx->impl, &ctx->impl.inf[MTL_PORT_P]);
}

uint32_t ut_dev_rx_pool_obj_size(ut_dev_ctx* ctx) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  uint16_t system_rx_queues_end = inf->system_rx_queues_end;
  uint32_t size = 0;

  if (ut_eal_init() < 0) return 0;
  if (mt_user_rx_mono_pool(&ctx->impl)) {
    struct rte_mempool* mono =
        mt_mempool_create_common(&ctx->impl, MTL_PORT_P, "ut_mono", 1024);
    if (!mono) return 0;
    size = mt_mempool_obj_size(mono);
    mt_mempool_free(mono);
    return size;
  }
  inf->nb_rx_q = 2;
  inf->system_rx_queues_end = 1;
  inf->rx_queues = NULL;
  if (dev_if_init_rx_queues(&ctx->impl, inf) >= 0) {
    size = mt_mempool_obj_size(inf->rx_queues[1].mbuf_pool);
    dev_if_uinit_rx_queues(inf);
  }
  inf->rx_queues = &ctx->rx_queue;
  inf->nb_rx_q = 1;
  inf->system_rx_queues_end = system_rx_queues_end;
  return size;
}

void ut_dev_set_tx_pacing(ut_dev_ctx* ctx, enum st21_tx_pacing_way pacing) {
  ctx->impl.inf[MTL_PORT_P].tx_pacing_way = pacing;
}

int ut_dev_config_port_nb_tx_desc(ut_dev_ctx* ctx, uint16_t nb_tx_desc) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  int ret;

  ctx->impl.user_para.nb_tx_desc = nb_tx_desc;
  ut_active_ctx = ctx;
  ret = dev_config_port(inf);
  return ret < 0 ? ret : inf->nb_tx_desc;
}

uint16_t ut_dev_nb_tx_desc(const ut_dev_ctx* ctx) {
  return ctx->impl.inf[MTL_PORT_P].nb_tx_desc;
}

int ut_dev_config_rss_reta(ut_dev_ctx* ctx, uint16_t nb_rx_q, uint16_t reta_size) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  inf->nb_rx_q = nb_rx_q;
  inf->dev_info.reta_size = reta_size;
  ut_active_ctx = ctx;
  return dev_config_rss_reta(inf);
}

bool ut_dev_get_hdr_split_rx_queue(ut_dev_ctx* ctx, bool has_hdr_split, bool payload_pool,
                                   bool runtime_rx_queue) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  struct mt_rxq_flow flow;

  if (has_hdr_split) inf->feature |= MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
  if (runtime_rx_queue) inf->feature |= MT_IF_FEATURE_RUNTIME_RX_QUEUE;
  ctx->rx_queue.mbuf_payload_pool = payload_pool ? UT_DEV_INIT_PAYLOAD_POOL : NULL;
  ctx->rx_queue.hdr_split = payload_pool ? &ctx->bound_pool : NULL;
  inf->nb_rx_desc = 0; /* no ring to flush, the port is not started */
  memset(&flow, 0, sizeof(flow));
  /* MT_RXQ_FLOW_F_SYS_QUEUE skips the rte_flow rule */
  flow.flags = MT_RXQ_FLOW_F_HDR_SPLIT;
  if (!ctx->steer_flow) flow.flags |= MT_RXQ_FLOW_F_SYS_QUEUE;
  flow.hdr_split_slots = UT_DEV_HDR_SPLIT_SLOTS;
  ut_active_ctx = ctx;
  return mt_dev_get_rx_queue(&ctx->impl, MTL_PORT_P, &flow) != NULL;
}

bool ut_dev_rx_queue_taken(const ut_dev_ctx* ctx) {
  return ctx->rx_queue.active;
}

void ut_dev_fail_hdr_split_bind(ut_dev_ctx* ctx, int error) {
  ctx->fail_hdr_split_bind_error = error;
}

void ut_dev_fail_hdr_split_unbind(ut_dev_ctx* ctx, int error) {
  ctx->fail_hdr_split_unbind_error = error;
}

void ut_dev_fail_rx_queue_start(ut_dev_ctx* ctx, int call) {
  ctx->fail_rx_queue_start_call = call;
}

int ut_dev_hdr_split_check(ut_dev_ctx* ctx, bool iova_va, uint16_t nb_rx_desc,
                           uint16_t rx_free_thresh, uint32_t hdr_split_slots) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  inf->feature |= MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
  inf->system_rx_queues_end = 0;
  inf->hdr_split_rx_queues_end = 1;
  inf->nb_rx_desc = nb_rx_desc;
  inf->dev_info.default_rxconf.rx_free_thresh = rx_free_thresh;
  ctx->impl.iova_mode = iova_va ? RTE_IOVA_VA : RTE_IOVA_PA;
  ctx->impl.user_para.hdr_split_slots = hdr_split_slots;
  ut_active_ctx = ctx;
  return dev_hdr_split_check(&ctx->impl, inf);
}

void ut_dev_add_hdr_split_pool(ut_dev_ctx* ctx, bool bound) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  inf->feature |= MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
  inf->system_rx_queues_end = 0;
  inf->hdr_split_rx_queues_end = 1;
  ctx->bound_pool.slots = bound ? &ctx->bound_slots : NULL;
  ctx->rx_queue.hdr_split = &ctx->bound_pool;
}

int ut_dev_set_rl_rate(ut_dev_ctx* ctx, uint64_t bytes_per_sec) {
  ut_active_ctx = ctx;
  return dev_tx_queue_set_rl_rate(&ctx->impl.inf[MTL_PORT_P], 0, bytes_per_sec);
}

bool ut_dev_commit_held_rx_queues(const ut_dev_ctx* ctx) {
  return ctx->tm_commit_rx_queues_locked;
}

bool ut_dev_hdr_split_nic_buf_ok(ut_dev_ctx* ctx, uint16_t data_room, uint16_t mtu) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  static int pool_idx;
  char name[32];

  if (ut_eal_init() < 0) return false;
  snprintf(name, sizeof(name), "ut_dev_hs_%d", pool_idx++);
  struct rte_mempool* mp =
      rte_pktmbuf_pool_create(name, 63, 0, 0, data_room, (int)rte_socket_id());
  if (!mp) return false;
  inf->feature |= MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
  inf->system_rx_queues_end = 0;
  inf->hdr_split_rx_queues_end = 1;
  ctx->mtu = mtu;
  ut_active_ctx = ctx;
  bool ok = dev_hdr_split_nic_buf_ok(inf, mp);
  rte_mempool_free(mp);
  return ok;
}

bool ut_dev_has_hdr_split_queues(const ut_dev_ctx* ctx) {
  const struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  return (inf->feature & MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT) &&
         (inf->hdr_split_rx_queues_end > inf->system_rx_queues_end);
}

int ut_dev_put_rx_queue(ut_dev_ctx* ctx) {
  ut_active_ctx = ctx;
  return mt_dev_put_rx_queue(&ctx->impl, &ctx->rx_queue);
}

int ut_dev_start_hdr_split_port(ut_dev_ctx* ctx) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  inf->feature |= MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT | MT_IF_FEATURE_RUNTIME_RX_QUEUE;
  ctx->rx_queue.mbuf_payload_pool = UT_DEV_INIT_PAYLOAD_POOL;
  ut_active_ctx = ctx;
  return dev_start_port(inf);
}

int ut_dev_last_rx_nseg(const ut_dev_ctx* ctx) {
  return ctx->last_rx_nseg;
}

int ut_dev_setup_rx_queue(ut_dev_ctx* ctx, bool header_pool, bool split_st2110,
                          int error) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  if (!header_pool) inf->rx_mbuf_pool = NULL;
  inf->feature |= MT_IF_FEATURE_RUNTIME_RX_QUEUE;
  ctx->impl.user_para.hdr_split_mode =
      split_st2110 ? MTL_HDR_SPLIT_ST2110 : MTL_HDR_SPLIT_UDP;
  ctx->fail_rx_queue_setup_error = error;
  ut_active_ctx = ctx;
  return dev_rx_queue_setup(inf, 0, UT_DEV_INIT_PAYLOAD_POOL);
}

bool ut_dev_last_rx_deferred_start(const ut_dev_ctx* ctx) {
  return ctx->last_rx_deferred_start;
}

uint32_t ut_dev_last_rx_split_len(const ut_dev_ctx* ctx) {
  return ctx->last_rx_split_len;
}

void ut_dev_fail_rx_queue_stop(ut_dev_ctx* ctx, int error) {
  ctx->fail_rx_queue_stop_error = error;
}

void ut_dev_steer_rx_flow(ut_dev_ctx* ctx) {
  ctx->steer_flow = true;
}

int ut_dev_rx_flows(const ut_dev_ctx* ctx) {
  return ctx->flows;
}

int ut_dev_init_hdr_split_queues(ut_dev_ctx* ctx, uint32_t slots, bool fail,
                                 uint32_t* pool_mbufs) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  struct mt_rx_queue* rx_queues = inf->rx_queues;

  if (ut_eal_init() < 0) return -EIO;
  ut_active_ctx = ctx;
  ctx->fail_hdr_split_pool = fail;
  ctx->mtu = 1500;
  ctx->impl.user_para.hdr_split_slots = slots;
  inf->feature |= MT_IF_FEATURE_RXQ_OFFLOAD_BUFFER_SPLIT;
  inf->nb_rx_q = 2;
  inf->system_rx_queues_end = 1;
  inf->hdr_split_rx_queues_end = 2;
  inf->rx_queues = NULL;
  int ret = dev_if_init_rx_queues(&ctx->impl, inf);
  *pool_mbufs = ctx->hdr_split_pool_mbufs;
  if (ret >= 0 && (inf->rx_queues[0].hdr_split || !inf->rx_queues[1].hdr_split ||
                   ctx->hdr_split_pools != 1))
    ret = -EINVAL;
  if (ret >= 0) dev_if_uinit_rx_queues(inf);
  /* a failed init frees the array and the pools it made */
  if (inf->rx_queues) ret = -EADDRINUSE;
  inf->rx_queues = rx_queues;
  inf->nb_rx_q = 1;
  return ret;
}

int ut_dev_hdr_split_pools(const ut_dev_ctx* ctx) {
  return ctx->hdr_split_pools;
}

int ut_dev_init_ops_register(ut_dev_ctx* ctx, int error) {
  struct mtl_init_params p;

  memset(&p, 0, sizeof(p));
  p.nb_rx_hdr_split_queues = 1;
  ctx->fail_ops_register_error = error;
  ut_active_ctx = ctx;
  return mt_dev_init(&p, &ctx->kport_info);
}

enum ut_dev_pool ut_dev_last_rx_payload_pool(const ut_dev_ctx* ctx) {
  if (!ctx->last_rx_payload_pool) return UT_DEV_POOL_NONE;
  if (ctx->last_rx_payload_pool == UT_DEV_INIT_PAYLOAD_POOL)
    return UT_DEV_POOL_INIT_PAYLOAD;
  return UT_DEV_POOL_OTHER;
}

int ut_dev_create_ports(ut_dev_ctx* ctx) {
  ut_active_ctx = ctx;
  return mt_dev_create(&ctx->impl);
}

int ut_dev_event_count(const ut_dev_ctx* ctx) {
  return ctx->event_count;
}

enum ut_dev_event ut_dev_event_at(const ut_dev_ctx* ctx, int index) {
  return ctx->events[index];
}

bool ut_dev_port_started(const ut_dev_ctx* ctx) {
  return ctx->impl.inf[MTL_PORT_P].status & MT_IF_STAT_PORT_STARTED;
}

bool ut_dev_timesync_feature(const ut_dev_ctx* ctx) {
  return ctx->impl.inf[MTL_PORT_P].feature & MT_IF_FEATURE_TIMESYNC;
}

int ut_dev_eal_max_args(void) {
  return MT_EAL_MAX_ARGS;
}

int ut_dev_eal_lcores_max_len(void) {
  return MT_EAL_LCORES_MAX_LEN;
}

#ifndef WINDOWSENV
int ut_dev_eal_pmd_dir(const char* compiled_dir, const char* eal_dir, char* out,
                       size_t len) {
  return dev_eal_pmd_dir(compiled_dir, eal_dir, out, len);
}
#endif

void ut_dev_set_eal_pmd_paths(ut_dev_ctx* ctx, const char* compiled_dir,
                              const char* eal_lib_path) {
  free(ctx->compiled_pmd_dir);
  free(ctx->eal_lib_path);
  ctx->compiled_pmd_dir = compiled_dir ? strdup(compiled_dir) : NULL;
  ctx->eal_lib_path = eal_lib_path ? strdup(eal_lib_path) : NULL;
}

int ut_dev_eal_init(ut_dev_ctx* ctx) {
  ut_active_ctx = ctx;
  for (int i = 0; i < UT_DEV_EAL_ARGV_MAX; i++) {
    free(ctx->eal_argv[i]);
    ctx->eal_argv[i] = NULL;
  }
  ctx->eal_argc = 0;

  enum mtl_log_level level = mt_get_log_global_level();
  int ret = dev_eal_init(&ctx->impl.user_para, &ctx->kport_info);
  /* dev_eal_init() applies p->log_level process wide; keep it off the rest of the suite.
   */
  mt_set_log_global_level(level);
  return ret;
}

int ut_dev_eal_argc(const ut_dev_ctx* ctx) {
  return ctx->eal_argc;
}

const char* ut_dev_eal_argv(const ut_dev_ctx* ctx, int index) {
  if (index < 0 || index >= ctx->eal_argc || index >= UT_DEV_EAL_ARGV_MAX) return NULL;
  return ctx->eal_argv[index];
}

int ut_dev_eal_init_calls(const ut_dev_ctx* ctx) {
  return ctx->eal_init_calls;
}

void ut_dev_set_num_ports(ut_dev_ctx* ctx, int num_ports) {
  ctx->impl.user_para.num_ports = num_ports;
}

void ut_dev_set_dma_dev_ports(ut_dev_ctx* ctx, uint8_t num) {
  struct mtl_init_params* p = &ctx->impl.user_para;

  p->num_dma_dev_port = num;
  for (uint8_t i = 0; i < num && i < MTL_DMA_DEV_MAX; i++)
    snprintf(p->dma_dev_port[i], MTL_PORT_MAX_LEN, "0000:00:01.%u", i);
}

void ut_dev_set_lcores(ut_dev_ctx* ctx, uint32_t main_lcore, const char* lcores) {
  struct mtl_init_params* p = &ctx->impl.user_para;

  p->main_lcore = main_lcore;
  free(ctx->lcores);
  ctx->lcores = lcores ? strdup(lcores) : NULL;
  p->lcores = ctx->lcores;
}

void ut_dev_set_cpus(ut_dev_ctx* ctx, long cpus) {
  ctx->cpus = cpus;
}

void ut_dev_set_iova_mode(ut_dev_ctx* ctx, enum mtl_iova_mode mode) {
  ctx->impl.user_para.iova_mode = mode;
}

void ut_dev_set_log_level(ut_dev_ctx* ctx, enum mtl_log_level level) {
  ctx->impl.user_para.log_level = level;
}

void ut_dev_enable_rxtx_simd_512(ut_dev_ctx* ctx) {
  ctx->impl.user_para.flags |= MTL_FLAG_RXTX_SIMD_512;
}

void ut_dev_use_sw_stats(ut_dev_ctx* ctx) {
  ctx->impl.inf[MTL_PORT_P].dev_stats_sw = &ctx->sw_stats;
}

/* Holds stats_lock across a two-step update of user_stats_port, as a concurrent
 * dev_inf_get_stat() would, with the lock held long enough to be observed. */
static void* ut_dev_stats_writer(void* arg) {
  ut_dev_ctx* ctx = arg;
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  rte_spinlock_lock(&inf->stats_lock);
  inf->user_stats_port.rx_packets += UT_DEV_STATS_WRITER_STEP;
  rte_atomic32_set(&ctx->stats_writer_holding, 1);
  mt_sleep_ms(50);
  inf->user_stats_port.tx_packets += UT_DEV_STATS_WRITER_STEP;
  rte_spinlock_unlock(&inf->stats_lock);
  return NULL;
}

int ut_dev_stats_writer_start(ut_dev_ctx* ctx) {
  rte_atomic32_set(&ctx->stats_writer_holding, 0);
  int ret = pthread_create(&ctx->stats_writer, NULL, ut_dev_stats_writer, ctx);
  if (ret) return -ret;
  ctx->stats_writer_started = true;
  while (!rte_atomic32_read(&ctx->stats_writer_holding)) rte_pause();
  return 0;
}

int ut_dev_stats_writer_join(ut_dev_ctx* ctx) {
  if (!ctx->stats_writer_started) return -ENOENT;
  ctx->stats_writer_started = false;
  return -pthread_join(ctx->stats_writer, NULL);
}

void ut_dev_stats_writer_start_on_unlock(ut_dev_ctx* ctx) {
  ctx->stats_writer_on_unlock = true;
}

static void ut_rte_spinlock_unlock(rte_spinlock_t* sl) {
  ut_dev_ctx* ctx = ut_active_ctx;

  rte_spinlock_unlock(sl);
  if (ctx && ctx->stats_writer_on_unlock && sl == &ctx->impl.inf[MTL_PORT_P].stats_lock) {
    ctx->stats_writer_on_unlock = false;
    ut_dev_stats_writer_start(ctx);
  }
}

int ut_dev_get_port_stats(ut_dev_ctx* ctx, struct mtl_port_status* stats) {
  return mtl_get_port_stats(&ctx->impl, MTL_PORT_P, stats);
}

int ut_dev_reset_port_stats(ut_dev_ctx* ctx) {
  return mtl_reset_port_stats(&ctx->impl, MTL_PORT_P);
}

void ut_dev_user_port_stats(const ut_dev_ctx* ctx, struct mtl_port_status* stats) {
  *stats = ctx->impl.inf[MTL_PORT_P].user_stats_port;
}

void ut_dev_set_pacing_port(ut_dev_ctx* ctx, bool iavf, enum st21_tx_pacing_way pacing) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  inf->drv_info.drv_type = iavf ? MT_DRV_IAVF : MT_DRV_ICE;
  inf->drv_info.rl_type = MT_RL_TYPE_TM;
  inf->nb_tx_q = UT_DEV_TX_QUEUES;
  inf->tx_pacing_way = pacing;
  ctx->impl.user_para.pacing = pacing;
  inf->status |= MT_IF_STAT_PORT_STARTED;
  ut_dev_set_link(ctx, true, 0);
}

void ut_dev_drop_link_at_port_restart(ut_dev_ctx* ctx, unsigned int down_ms) {
  ctx->restart_link_down_ms = down_ms;
}

uint64_t ut_dev_link_down_ms_left(const ut_dev_ctx* ctx) {
  return ctx->link_up_at_ms > ctx->slept_ms ? ctx->link_up_at_ms - ctx->slept_ms : 0;
}

void ut_dev_allow_port_down(ut_dev_ctx* ctx, enum mtl_port port) {
  ctx->impl.user_para.port_params[port].flags |= MTL_PORT_FLAG_ALLOW_DOWN_INITIALIZATION;
}

void ut_dev_set_no_link(ut_dev_ctx* ctx, enum mtl_port port) {
  ctx->no_link[ctx->impl.inf[port].port_id] = true;
}

uint64_t ut_dev_slept_ms(const ut_dev_ctx* ctx) {
  return ctx->slept_ms;
}

bool ut_dev_port_is_down(ut_dev_ctx* ctx, enum mtl_port port) {
  return mt_if_port_is_down(&ctx->impl, port);
}

int ut_dev_set_pacing_tx_queues(ut_dev_ctx* ctx, uint16_t nb_tx_q) {
  if (nb_tx_q > UT_DEV_TX_QUEUES_MAX) return -EINVAL;
  ctx->impl.inf[MTL_PORT_P].nb_tx_q = nb_tx_q;
  return 0;
}

void ut_dev_set_shared_txq(ut_dev_ctx* ctx) {
  ctx->impl.user_para.flags |= MTL_FLAG_SHARED_TX_QUEUE;
}

void ut_dev_set_user_flags(ut_dev_ctx* ctx, uint64_t flags) {
  ctx->impl.user_para.flags = flags;
}

static uint64_t ut_dev_user_ptp_time(void* priv) {
  (void)priv;
  return 0;
}

void ut_dev_set_user_ptp_time_fn(ut_dev_ctx* ctx) {
  ctx->impl.user_para.ptp_get_time_fn = ut_dev_user_ptp_time;
}

void ut_dev_set_tsn_features(ut_dev_ctx* ctx, bool launch_time, bool timesync) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  if (launch_time)
    inf->feature |= MT_IF_FEATURE_TX_OFFLOAD_SEND_ON_TIMESTAMP;
  else
    inf->feature &= ~MT_IF_FEATURE_TX_OFFLOAD_SEND_ON_TIMESTAMP;

  if (timesync)
    inf->feature |= MT_IF_FEATURE_TIMESYNC;
  else
    inf->feature &= ~MT_IF_FEATURE_TIMESYNC;
}

bool ut_dev_get_tx_queue_bps(ut_dev_ctx* ctx, uint64_t bytes_per_sec) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  struct mt_txq_flow flow;
  struct mt_tx_queue* txq;

  memset(&flow, 0, sizeof(flow));
  flow.bytes_per_sec = bytes_per_sec;
  ut_active_ctx = ctx;
  txq = mt_dev_get_tx_queue(&ctx->impl, MTL_PORT_P, &flow);
  if (txq) txq->active = false;
  ctx->tx_queues_left_locked = pthread_mutex_trylock(&inf->tx_queues_mutex) != 0;
  mt_pthread_mutex_unlock(&inf->tx_queues_mutex);
  return txq != NULL;
}

bool ut_dev_tx_queues_left_locked(const ut_dev_ctx* ctx) {
  return ctx->tx_queues_left_locked;
}

int ut_dev_active_tx_queues(const ut_dev_ctx* ctx) {
  int n = 0;

  for (int q = 0; q < UT_DEV_TX_QUEUES; q++)
    if (ctx->tx_queues[q].active) n++;
  return n;
}

void ut_dev_set_tx_queues_cnt(ut_dev_ctx* ctx, enum mtl_port port, uint16_t cnt) {
  ctx->impl.user_para.tx_queues_cnt[port] = cnt;
}

void ut_dev_set_tx_sessions_cnt_max(ut_dev_ctx* ctx, uint16_t cnt) {
  ctx->impl.user_para.tx_sessions_cnt_max = cnt;
}

enum st21_tx_pacing_way ut_dev_if_pacing_way(ut_dev_ctx* ctx, enum mtl_port port,
                                             enum st21_tx_pacing_way pacing) {
  ctx->impl.user_para.pacing = pacing;
  return dev_if_pacing_way(&ctx->impl, port);
}

void ut_dev_fail_tm_capabilities(ut_dev_ctx* ctx, int error) {
  ctx->fail_tm_capabilities_error = error;
}

void ut_dev_fail_tm_node_add(ut_dev_ctx* ctx, int error) {
  ctx->fail_tm_node_add_error = error;
}

void ut_dev_fail_port_r_tm_node_add(ut_dev_ctx* ctx, int error) {
  ctx->fail_port_r_tm_node_add_error = error;
}

void ut_dev_fail_tm_queue_node_add(ut_dev_ctx* ctx, int call, int error) {
  ctx->fail_tm_queue_node_add_call = call;
  ctx->fail_tm_queue_node_add_error = error;
}

void ut_dev_fail_tm_commit(ut_dev_ctx* ctx, int error) {
  ctx->fail_tm_commit_error = error;
}

void ut_dev_fail_tm_shaper_update(ut_dev_ctx* ctx, int error) {
  ctx->fail_tm_shaper_update_error = error;
}

int ut_dev_init_pacing(ut_dev_ctx* ctx) {
  ut_active_ctx = ctx;
  return dev_if_init_pacing(&ctx->impl.inf[MTL_PORT_P]);
}

enum st21_tx_pacing_way ut_dev_pacing_way(const ut_dev_ctx* ctx) {
  return ctx->impl.inf[MTL_PORT_P].tx_pacing_way;
}

int ut_dev_nb_tx_queues(void) {
  return UT_DEV_TX_QUEUES;
}

int ut_dev_tm_call_count(const ut_dev_ctx* ctx) {
  return ctx->tm_call_count;
}

int ut_dev_tm_commit_count(const ut_dev_ctx* ctx) {
  return ctx->tm_commit_count;
}

bool ut_dev_tm_commit_queues_locked(const ut_dev_ctx* ctx) {
  return ctx->tm_commit_queues_locked;
}

int ut_dev_tm_shaper_update_count(const ut_dev_ctx* ctx) {
  return ctx->tm_shaper_update_count;
}

int ut_dev_tm_unlocked_shaper_updates(const ut_dev_ctx* ctx) {
  return ctx->tm_unlocked_shaper_updates;
}

int ut_dev_tm_node_count(const ut_dev_ctx* ctx) {
  return ctx->tm_node_count;
}

struct ut_dev_tm_node ut_dev_tm_node_at(const ut_dev_ctx* ctx, int index) {
  return ctx->tm_nodes[index];
}

uint32_t ut_dev_tm_shaper_none(void) {
  return RTE_TM_SHAPER_PROFILE_ID_NONE;
}

int ut_dev_tx_queue_rl_mapping(const ut_dev_ctx* ctx, int queue) {
  return ctx->tx_queues[queue].rl_shapers_mapping;
}

uint64_t ut_dev_tx_queue_bps(const ut_dev_ctx* ctx, int queue) {
  return ctx->tx_queues[queue].bps;
}

void ut_dev_set_tx_cleanup_frees(ut_dev_ctx* ctx, bool frees) {
  (void)ctx;
  ut_dev_tx_cleanup_frees = frees;
}

int ut_dev_attach_tx_ring(ut_dev_ctx* ctx, uint16_t queue, struct ut_txr* ring) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  if (queue >= UT_DEV_TX_QUEUES || ut_eal_init() < 0) return -EIO;
  struct mt_tx_queue* tx_queue = &ctx->tx_queues[queue];
  if (!ctx->sys_tx_pool) {
    ctx->sys_tx_pool = rte_pktmbuf_pool_create(
        "ut_dev_sys_tx", 63, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE, (int)rte_socket_id());
    if (!ctx->sys_tx_pool) return -ENOMEM;
    inf->tx_mbuf_pool = ctx->sys_tx_pool;
  }
  if (!inf->pad) {
    inf->pad = dev_if_build_pad(&ctx->impl, MTL_PORT_P);
    if (!inf->pad) return -ENOMEM;
  }
  tx_queue->port = MTL_PORT_P;
  tx_queue->port_id = inf->port_id;
  tx_queue->queue_id = queue;
  ut_eth_attach_tx_ring(inf->port_id, queue, ring);
  return 0;
}

struct rte_mbuf* ut_dev_pad(ut_dev_ctx* ctx) {
  return ctx->impl.inf[MTL_PORT_P].pad;
}

void ut_dev_free_pad(ut_dev_ctx* ctx) {
  dev_if_free_pad(&ctx->impl.inf[MTL_PORT_P]);
}

uint16_t ut_dev_tx_pkt_check(ut_dev_ctx* ctx, struct rte_mbuf** pkts, uint16_t nb_pkts) {
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];
  return dev_tx_pkt_check(inf->port_id, 0, pkts, nb_pkts, inf);
}

unsigned int ut_dev_sys_tx_pool_in_use(const ut_dev_ctx* ctx) {
  return rte_mempool_in_use_count(ctx->sys_tx_pool);
}

void ut_dev_set_tx_queue_bps(ut_dev_ctx* ctx, uint16_t queue, uint64_t bps) {
  ctx->tx_queues[queue].bps = bps;
}

int ut_dev_get_tx_queue(ut_dev_ctx* ctx, uint64_t bytes_per_sec, bool launch_time) {
  struct mt_txq_flow flow;
  memset(&flow, 0, sizeof(flow));
  flow.bytes_per_sec = bytes_per_sec;
  if (launch_time) flow.flags |= MT_TXQ_FLOW_F_LAUNCH_TIME;
  ut_active_ctx = ctx;
  struct mt_tx_queue* q = mt_dev_get_tx_queue(&ctx->impl, MTL_PORT_P, &flow);
  return q ? (int)(q - ctx->tx_queues) : -1;
}

int ut_dev_put_tx_queue(ut_dev_ctx* ctx, uint16_t queue) {
  ut_active_ctx = ctx;
  return mt_dev_put_tx_queue(&ctx->impl, &ctx->tx_queues[queue]);
}

int ut_dev_set_tx_bps(ut_dev_ctx* ctx, uint16_t queue, uint64_t bytes_per_sec) {
  ut_active_ctx = ctx;
  ctx->tx_queues[queue].port = MTL_PORT_P;
  ctx->tx_queues[queue].queue_id = queue;
  return mt_dev_set_tx_bps(&ctx->impl, &ctx->tx_queues[queue], bytes_per_sec);
}

void ut_dev_set_link_speed(ut_dev_ctx* ctx, uint32_t mbps) {
  ctx->impl.inf[MTL_PORT_P].link_speed = mbps;
}

void ut_dev_set_link_down(ut_dev_ctx* ctx, bool down) {
  rte_atomic32_set(&ctx->impl.inf[MTL_PORT_P].link_down, down ? 1 : 0);
}

struct rte_mempool* ut_dev_tx_sys_pool(ut_dev_ctx* ctx) {
  return ctx->sys_tx_pool;
}

int ut_dev_flush_tx_queue(ut_dev_ctx* ctx, uint16_t queue) {
  ut_active_ctx = ctx;
  return mt_dpdk_flush_tx_queue(&ctx->impl, &ctx->tx_queues[queue],
                                ctx->impl.inf[MTL_PORT_P].pad, true);
}

int ut_dev_recovery_flush_tx_queue(ut_dev_ctx* ctx, uint16_t queue) {
  ut_active_ctx = ctx;
  return mt_dpdk_flush_tx_queue(&ctx->impl, &ctx->tx_queues[queue],
                                ctx->impl.inf[MTL_PORT_P].pad, false);
}

int ut_dev_tx_done_cleanup(ut_dev_ctx* ctx, uint16_t queue) {
  ut_active_ctx = ctx;
  return mt_dev_tx_done_cleanup(&ctx->impl, &ctx->tx_queues[queue]);
}

unsigned int ut_dev_tx_sys_pool_elements(ut_dev_ctx* ctx, uint16_t nb_tx_q,
                                         uint16_t nb_tx_desc, bool mono) {
  if (ut_eal_init() < 0) return 0;
  struct mt_interface* inf = &ctx->impl.inf[MTL_PORT_P];

  ut_active_ctx = ctx;
  inf->nb_tx_q = nb_tx_q;
  inf->nb_tx_desc = nb_tx_desc;
  inf->tx_deep = nb_tx_desc == MT_DEV_TX_DESC_DEEP;
  if (mono)
    ctx->impl.user_para.flags |= MTL_FLAG_TX_MONO_POOL;
  else
    ctx->impl.user_para.flags &= ~MTL_FLAG_TX_MONO_POOL;
  return dev_tx_sys_pool_elements(&ctx->impl, inf);
}

unsigned int ut_dev_mempool_size(ut_dev_ctx* ctx, unsigned int elements) {
  if (ut_eal_init() < 0) return 0;
  struct rte_mempool* mp = mt_mempool_create_by_ops(&ctx->impl, "ut_dev_size", elements,
                                                    0, 0, 0, NULL, (int)rte_socket_id());
  unsigned int size = mp ? mp->size : 0;

  if (mp) mt_mempool_free(mp);
  return size;
}

void ut_dev_set_link(ut_dev_ctx* ctx, bool up, int get_error) {
  ctx->link_stub = true;
  ctx->link_up = up;
  ctx->link_get_error = get_error;
}

int ut_dev_link_reads(const ut_dev_ctx* ctx) {
  return ctx->link_reads;
}

void ut_dev_set_pmd(ut_dev_ctx* ctx, enum mtl_pmd_type pmd) {
  ctx->impl.user_para.pmd[MTL_PORT_P] = pmd;
}

void ut_dev_link_poll(ut_dev_ctx* ctx) {
  ut_active_ctx = ctx;
  mt_dev_link_poll(&ctx->impl);
}

bool ut_dev_link_down(ut_dev_ctx* ctx) {
  ut_active_ctx = ctx;
  return mt_dev_link_down(&ctx->impl, MTL_PORT_P);
}
