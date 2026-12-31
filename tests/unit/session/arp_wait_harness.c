/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session/arp_wait_harness.h"

#include <pthread.h>
#include <stdlib.h>

#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "mt_sch.h"
#include "mt_util.h"
#include "st2110/st_tx_video_session.h"

#define UT_ARP_PORT "kernel:lo"
#define UT_ARP_FRAME_SIZE 192

static const uint8_t ut_arp_no_answer[MTL_IP_ADDR_LEN] = {127, 0, 0, 77};
static const uint8_t ut_arp_old[MTL_IP_ADDR_LEN] = {239, 0, 0, 1};

struct ut_arp {
  struct mtl_main_impl* impl;
  struct mtl_sch_impl* sch;
  enum ut_arp_session session;
  struct ut_arp_result* result;
  void* handle; /* of the session to update, NULL for a create */
};

static uint64_t ut_arp_time(struct mtl_main_impl* impl, enum mtl_port port) {
  (void)impl;
  (void)port;
  return mt_get_monotonic_time();
}

static int ut_arp_next(void* priv, uint16_t* idx, void* meta) {
  (void)priv;
  (void)meta;
  *idx = 0;
  return -EBUSY;
}

static int ut_arp_ready(void* priv, void* frame, void* meta) {
  (void)priv;
  (void)frame;
  (void)meta;
  return -EIO;
}

/* the members that the ops of all sessions have */
#define UT_ARP_OPS(ops, addr)                                       \
  do {                                                              \
    (ops).num_port = 1;                                             \
    snprintf((ops).port[0], MTL_PORT_MAX_LEN, "%s", UT_ARP_PORT);   \
    memcpy((ops).addr[0], ut_arp_no_answer, sizeof((ops).addr[0])); \
    (ops).udp_port[0] = 20000;                                      \
    (ops).payload_type = 112;                                       \
    (ops).framebuff_cnt = 2;                                        \
  } while (0)

#define UT_ARP_VIDEO_OPS(ops) \
  do {                        \
    (ops).width = 1920;       \
    (ops).height = 1080;      \
    (ops).fps = ST_FPS_P25;   \
  } while (0)

static void* ut_arp_call_create(struct ut_arp* a) {
  switch (a->session) {
    case UT_ARP_TX_ST20: {
      struct st20_tx_ops ops = {.type = ST20_TYPE_FRAME_LEVEL};
      UT_ARP_OPS(ops, dip_addr);
      UT_ARP_VIDEO_OPS(ops);
      ops.fmt = ST20_FMT_YUV_422_10BIT;
      ops.get_next_frame = (void*)ut_arp_next;
      return st20_tx_create(a->impl, &ops);
    }
    case UT_ARP_TX_ST22: {
      struct st22_tx_ops ops = {.type = ST22_TYPE_FRAME_LEVEL};
      UT_ARP_OPS(ops, dip_addr);
      UT_ARP_VIDEO_OPS(ops);
      ops.pack_type = ST22_PACK_CODESTREAM;
      ops.framebuff_max_size = (size_t)1920 * 1080;
      ops.get_next_frame = (void*)ut_arp_next;
      return st22_tx_create(a->impl, &ops);
    }
    case UT_ARP_TX_ST30: {
      struct st30_tx_ops ops = {.type = ST30_TYPE_FRAME_LEVEL};
      UT_ARP_OPS(ops, dip_addr);
      ops.fmt = ST30_FMT_PCM16;
      ops.channel = 2;
      ops.sampling = ST30_SAMPLING_48K;
      ops.ptime = ST30_PTIME_1MS;
      ops.framebuff_size = UT_ARP_FRAME_SIZE;
      ops.flags = ST30_TX_FLAG_DEDICATE_QUEUE;
      ops.get_next_frame = (void*)ut_arp_next;
      return st30_tx_create(a->impl, &ops);
    }
    case UT_ARP_TX_ST40: {
      struct st40_tx_ops ops = {.type = ST40_TYPE_FRAME_LEVEL};
      UT_ARP_OPS(ops, dip_addr);
      ops.fps = ST_FPS_P25;
      ops.flags = ST40_TX_FLAG_DEDICATE_QUEUE;
      ops.get_next_frame = (void*)ut_arp_next;
      return st40_tx_create(a->impl, &ops);
    }
    case UT_ARP_RX_ST20: {
      struct st20_rx_ops ops = {.type = ST20_TYPE_FRAME_LEVEL};
      UT_ARP_OPS(ops, ip_addr);
      UT_ARP_VIDEO_OPS(ops);
      ops.fmt = ST20_FMT_YUV_422_10BIT;
      ops.flags = ST20_RX_FLAG_ENABLE_RTCP;
      ops.notify_frame_ready = (void*)ut_arp_ready;
      return st20_rx_create(a->impl, &ops);
    }
    default: {
      struct st22_rx_ops ops = {.type = ST22_TYPE_FRAME_LEVEL};
      UT_ARP_OPS(ops, ip_addr);
      UT_ARP_VIDEO_OPS(ops);
      ops.pack_type = ST22_PACK_CODESTREAM;
      ops.framebuff_max_size = (size_t)1920 * 1080;
      ops.flags = ST22_RX_FLAG_ENABLE_RTCP;
      ops.notify_frame_ready = (void*)ut_arp_ready;
      return st22_rx_create(a->impl, &ops);
    }
  }
}

static int ut_arp_call_update(struct ut_arp* a) {
  struct st_tx_dest_info dst = {.udp_port = {20000}};
  struct st_rx_source_info src = {.udp_port = {20000}};

  memcpy(dst.dip_addr[0], ut_arp_no_answer, sizeof(dst.dip_addr[0]));
  memcpy(src.ip_addr[0], ut_arp_no_answer, sizeof(src.ip_addr[0]));
  switch (a->session) {
    case UT_ARP_TX_ST20:
      return st20_tx_update_destination(a->handle, &dst);
    case UT_ARP_TX_ST22:
      return st22_tx_update_destination(a->handle, &dst);
    case UT_ARP_TX_ST30:
      return st30_tx_update_destination(a->handle, &dst);
    case UT_ARP_TX_ST40:
      return st40_tx_update_destination(a->handle, &dst);
    case UT_ARP_RX_ST20:
      return st20_rx_update_source(a->handle, &src);
    default:
      return st22_rx_update_source(a->handle, &src);
  }
}

static void* ut_arp_call(void* arg) {
  struct ut_arp* a = arg;
  uint64_t start = mt_get_monotonic_time();

  if (a->handle)
    a->result->failed = ut_arp_call_update(a) < 0;
  else
    a->result->failed = !ut_arp_call_create(a);
  a->result->ms = (int)((mt_get_monotonic_time() - start) / (uint64_t)NS_PER_MS);
  return NULL;
}

static bool ut_arp_try_mutex(pthread_mutex_t* mutex) {
  if (pthread_mutex_trylock(mutex)) return false;
  mt_pthread_mutex_unlock(mutex);
  return true;
}

static bool ut_arp_try_spinlock(rte_spinlock_t* lock) {
  if (!rte_spinlock_trylock(lock)) return false;
  rte_spinlock_unlock(lock);
  return true;
}

/* makes the call and looks at the locks in the middle of its wait */
static int ut_arp_run(struct ut_arp* a) {
  struct mtl_sch_impl* sch = a->sch;
  pthread_t tid;

  if (pthread_create(&tid, NULL, ut_arp_call, a)) return -ENOMEM;
  mt_sleep_ms(UT_ARP_TIMEOUT_MS / 2);
  a->result->lock_free = ut_arp_try_mutex(&sch->tx_video_mgr_mutex) &&
                         ut_arp_try_mutex(&sch->rx_video_mgr_mutex) &&
                         ut_arp_try_mutex(&sch->tx_a_mgr_mutex) &&
                         ut_arp_try_mutex(&sch->tx_anc_mgr_mutex);
  a->result->tasklet_runs = ut_arp_try_spinlock(&sch->tx_video_mgr.mutex[0]) &&
                            ut_arp_try_spinlock(&sch->rx_video_mgr.mutex[0]) &&
                            ut_arp_try_spinlock(&sch->tx_a_mgr.mutex[0]) &&
                            ut_arp_try_spinlock(&sch->tx_anc_mgr.mutex[0]);
  pthread_join(tid, NULL);
  return 0;
}

/* an instance on a kernel port with one scheduler that is ready for each session */
static int ut_arp_init(struct ut_arp* a) {
  struct mtl_main_impl* impl = calloc(1, sizeof(*impl));

  a->impl = impl;
  if (!impl || ut_eal_init() < 0) return -ENOMEM;
  struct mtl_init_params* p = mt_get_user_params(impl);
  struct mt_interface* inf = mt_if(impl, MTL_PORT_P);
  const uint8_t sip[MTL_IP_ADDR_LEN] = {127, 0, 0, 1};
  const uint8_t netmask[MTL_IP_ADDR_LEN] = {255, 0, 0, 0};

  impl->type = MT_HANDLE_MAIN;
  impl->arp_timeout_ms = UT_ARP_TIMEOUT_MS;
  impl->pkt_udp_suggest_max_size = MTL_PKT_MAX_RTP_BYTES;
  impl->tx_audio_sessions_max_per_sch = impl->rx_audio_sessions_max_per_sch = 1;
  p->num_ports = 1;
  p->pmd[MTL_PORT_P] = MTL_PMD_KERNEL_SOCKET;
  snprintf(p->port[MTL_PORT_P], MTL_PORT_MAX_LEN, "%s", UT_ARP_PORT);
  snprintf(impl->kport_info.kernel_if[MTL_PORT_P], MTL_PORT_MAX_LEN, "lo");
  memcpy(p->sip_addr[MTL_PORT_P], sip, sizeof(sip));
  memcpy(p->netmask[MTL_PORT_P], netmask, sizeof(netmask));
  inf->parent = impl;
  inf->drv_info.flags = MT_DRV_F_USE_KERNEL_CTL | MT_DRV_F_NOT_DPDK_PMD;
  inf->ptp_get_time_fn = ut_arp_time;
  inf->socket_id = (int)rte_socket_id();

  struct mtl_sch_impl* sch = mt_sch_instance(impl, 0);
  a->sch = impl->main_sch = sch;
  sch->parent = impl;
  sch->socket_id = inf->socket_id;
  sch->data_quota_mbs_limit = INT32_MAX;
  mt_sch_dp_slot_init(&sch->tx_video_mgr.dp_slot);
  sch->tx_video_init = sch->rx_video_init = sch->tx_a_init = sch->tx_anc_init = true;
  sch->tx_video_mgr.parent = sch->rx_video_mgr.parent = impl;
  sch->tx_a_mgr.parent = sch->tx_anc_mgr.parent = impl;
  rte_atomic32_set(&sch->active, 1);
  rte_atomic32_set(&sch->ref_cnt, 2);
  return 0;
}

int ut_arp_create(enum ut_arp_session session, struct ut_arp_result* result) {
  struct ut_arp a = {.session = session, .result = result};

  *result = (struct ut_arp_result){0};
  int ret = ut_arp_init(&a);
  if (ret == 0) ret = ut_arp_run(&a);
  free(a.impl);
  return ret;
}

/* updates a session that has the old address */
#define UT_ARP_UPDATE(a, handle_struct, handle_type, session_struct, mgr_ptr, mgr_field, \
                      addr, more)                                                        \
  do {                                                                                   \
    struct session_struct* s = calloc(1, sizeof(*s));                                    \
    struct handle_struct h = {.parent = (a)->impl, .type = (handle_type)};               \
    if (!s) return -ENOMEM;                                                              \
    h.sch = (a)->sch;                                                                    \
    h.impl = s;                                                                          \
    (a)->handle = &h;                                                                    \
    (mgr_ptr)->sessions[0] = s;                                                          \
    s->mgr_field = (mgr_ptr);                                                            \
    s->ops.num_port = 1;                                                                 \
    snprintf(s->ops.port[0], MTL_PORT_MAX_LEN, "%s", UT_ARP_PORT);                       \
    memcpy(s->ops.addr[0], ut_arp_old, sizeof(ut_arp_old));                              \
    more;                                                                                \
    int ret = ut_arp_run(a);                                                             \
    (a)->result->address_kept = !memcmp(s->ops.addr[0], ut_arp_old, sizeof(ut_arp_old)); \
    free(s);                                                                             \
    return ret;                                                                          \
  } while (0)

static int ut_arp_update_session(struct ut_arp* a) {
  struct mtl_sch_impl* sch = a->sch;

  switch (a->session) {
    case UT_ARP_TX_ST20:
      UT_ARP_UPDATE(a, st_tx_video_session_handle_impl, MT_HANDLE_TX_VIDEO,
                    st_tx_video_session_impl, &sch->tx_video_mgr, mgr, dip_addr, {});
    case UT_ARP_TX_ST22:
      UT_ARP_UPDATE(a, st22_tx_video_session_handle_impl, MT_ST22_HANDLE_TX_VIDEO,
                    st_tx_video_session_impl, &sch->tx_video_mgr, mgr, dip_addr, {});
    case UT_ARP_TX_ST30:
      UT_ARP_UPDATE(a, st_tx_audio_session_handle_impl, MT_HANDLE_TX_AUDIO,
                    st_tx_audio_session_impl, &sch->tx_a_mgr, mgr, dip_addr, {});
    case UT_ARP_TX_ST40:
      UT_ARP_UPDATE(a, st_tx_ancillary_session_handle_impl, MT_HANDLE_TX_ANC,
                    st_tx_ancillary_session_impl, &sch->tx_anc_mgr, mgr, dip_addr, {});
    case UT_ARP_RX_ST20:
      UT_ARP_UPDATE(a, st_rx_video_session_handle_impl, MT_HANDLE_RX_VIDEO,
                    st_rx_video_session_impl, &sch->rx_video_mgr, parent, ip_addr,
                    s->ops.flags = ST20_RX_FLAG_ENABLE_RTCP);
    default:
      UT_ARP_UPDATE(a, st22_rx_video_session_handle_impl, MT_ST22_HANDLE_RX_VIDEO,
                    st_rx_video_session_impl, &sch->rx_video_mgr, parent, ip_addr,
                    s->ops.flags = ST20_RX_FLAG_ENABLE_RTCP);
  }
}

int ut_arp_update(enum ut_arp_session session, struct ut_arp_result* result) {
  struct ut_arp a = {.session = session, .result = result};

  *result = (struct ut_arp_result){0};
  int ret = ut_arp_init(&a);
  if (ret == 0) ret = ut_arp_update_session(&a);
  free(a.impl);
  return ret;
}
