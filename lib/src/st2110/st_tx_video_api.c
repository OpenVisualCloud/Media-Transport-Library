/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st_tx_video_priv.h"

#define TV_RTP_PKT_MAX_SIZE (ST_PKT_MAX_ETHER_BYTES - sizeof(struct mt_udp_hdr))

static int tvs_tasklet_start(void* priv) {
  struct st_tx_video_sessions_mgr* mgr = priv;
  struct mtl_main_impl* impl = mgr->parent;
  struct st_tx_video_session_impl* s;

  for (int sidx = 0; sidx < mgr->max_idx; sidx++) {
    s = tx_video_session_get(mgr, sidx);
    if (!s) continue;
    /* re-calculate the vsync */
    if (s->ops.flags & ST20_TX_FLAG_ENABLE_VSYNC) st_vsync_calculate(impl, &s->vsync);
    for (int i = 0; i < s->ops.num_port; i++) {
      s->last_burst_succ_time_tsc[i] = mt_get_tsc(impl);
    }
    /* calculate the pacing epoch */
    tv_reset_pacing_epoch(impl, s);
    tx_video_session_put(mgr, sidx);
  }

  return 0;
}

static int tv_session_bind(struct st_tx_video_session_impl* s, int idx) {
  s->idx = idx;
  s->lead_min_ns = INT64_MAX;
  /* a call of the transmitter it leaves may match one of its new scheduler's */
  memset(s->trs_released, 0, sizeof(s->trs_released));
  return 0;
}

static struct st_tx_video_session_impl* tv_mgr_attach(
    struct mtl_sch_impl* sch, struct st20_tx_ops* ops, enum mt_handle_type s_type,
    struct st22_tx_ops* st22_frame_ops, const struct rte_ether_addr* dst_mac) {
  struct st_tx_video_sessions_mgr* mgr = &sch->tx_video_mgr;
  int midx = mgr->idx;
  struct mtl_main_impl* impl = mgr->parent;
  int ret;
  struct st_tx_video_session_impl* s;
  int socket = mt_sch_socket_id(sch);

  /* find one empty slot in the mgr */
  for (int i = 0; i < ST_SCH_MAX_TX_VIDEO_SESSIONS; i++) {
    if (!tx_video_session_get_empty(mgr, i)) continue;

    s = mt_rte_zmalloc_socket(sizeof(*s), socket);
    if (!s) {
      err("%s(%d), session malloc fail on %d\n", __func__, midx, i);
      tx_video_session_put(mgr, i);
      return NULL;
    }
    s->socket_id = socket;
    ret = tv_session_bind(s, i);
    if (ret < 0) {
      err("%s(%d), init fail on %d\n", __func__, midx, i);
      tx_video_session_put(mgr, i);
      mt_rte_free(s);
      return NULL;
    }
    ret = tv_attach(impl, mgr, s, ops, s_type, st22_frame_ops, dst_mac);
    if (ret < 0) {
      err("%s(%d), attach fail on %d\n", __func__, midx, i);
      tx_video_session_put(mgr, i);
      mt_rte_free(s);
      return NULL;
    }
    mgr->sessions[i] = s;
    mgr->max_idx = RTE_MAX(mgr->max_idx, i + 1);
    tx_video_session_put(mgr, i);
    return s;
  }

  err("%s(%d), fail\n", __func__, midx);
  return NULL;
}

/* under the session's lock */
static void tv_mgr_free_session(struct st_tx_video_sessions_mgr* mgr,
                                struct st_tx_video_session_impl* s) {
  int idx = s->idx;

  tv_detach(mgr, s);
  mgr->sessions[idx] = NULL;
  mt_rte_free(s);
}

static int tv_mgr_detach(struct st_tx_video_sessions_mgr* mgr,
                         struct st_tx_video_session_impl* s) {
  int midx = mgr->idx;
  int idx = s->idx;

  s = tx_video_session_get(mgr, idx); /* get the lock */
  if (!s) {
    err("%s(%d,%d), get session fail\n", __func__, midx, idx);
    return -EIO;
  }
  tv_mgr_free_session(mgr, s);
  tx_video_session_put(mgr, idx);
  return 0;
}

/* 0 with the lock of s held and its slot in *mgr / *idx; -EIO if neither try found s in
 * the slot it read, i.e. migrations raced both. */
static int tv_api_lock(struct st_tx_video_session_impl* s,
                       struct st_tx_video_sessions_mgr** mgr, int* idx) {
  /* a migration moves s before it releases the old slot, so one retry finds it */
  for (int tries = 0; tries < 2; tries++) {
    struct st_tx_video_sessions_mgr* m = s->mgr;
    int i = s->idx;

    if (!tx_video_session_get(m, i)) continue;
    if (m->sessions[i] == s) {
      *mgr = m;
      *idx = i;
      return 0;
    }
    tx_video_session_put(m, i);
  }
  return -EIO;
}

static int tv_dst_macs(struct mtl_main_impl* impl, struct st20_tx_ops* ops,
                       uint8_t dip[][MTL_IP_ADDR_LEN], struct rte_ether_addr* mac) {
  uint32_t user = 0;

  if (ops->flags & ST20_TX_FLAG_USER_P_MAC) user |= MTL_BIT32(MTL_SESSION_PORT_P);
  if (ops->flags & ST20_TX_FLAG_USER_R_MAC) user |= MTL_BIT32(MTL_SESSION_PORT_R);
  return mt_dst_macs(impl, ops->num_port, ops->port, dip, ops->tx_dst_mac, user,
                     impl->arp_timeout_ms, mac);
}

static int tv_mgr_update_dst(struct st_tx_video_session_impl* s,
                             struct st_tx_dest_info* dst) {
  struct st_tx_video_sessions_mgr* mgr = s->mgr;
  struct rte_ether_addr dst_mac[MTL_SESSION_PORT_MAX];
  int idx;

  /* in a callback the ARP lookup of the new destination would stall the scheduler */
  if (mt_sch_on_own_thread(mt_sch_instance(mgr->parent, mgr->idx))) return -EBUSY;
  int ret = tv_dst_macs(mgr->parent, &s->ops, dst->dip_addr, dst_mac);
  if (ret < 0) return ret;
  ret = tv_api_lock(s, &mgr, &idx);
  if (ret < 0) return ret;

  ret = tv_update_dst(mgr->parent, s, dst, dst_mac);
  tx_video_session_put(mgr, idx);
  if (ret < 0) {
    err("%s(%d,%d), fail %d\n", __func__, mgr->idx, idx, ret);
    return ret;
  }

  return 0;
}

static int tv_mgr_init(struct mtl_main_impl* impl, struct mtl_sch_impl* sch,
                       struct st_tx_video_sessions_mgr* mgr) {
  int idx = sch->idx;
  struct mtl_tasklet_ops ops;
  int i;

  RTE_BUILD_BUG_ON(sizeof(struct st_rfc4175_video_hdr) != 62);
  /* tv_copy_udp_hdr() copies s_hdr as a mt_udp_hdr */
  RTE_BUILD_BUG_ON(offsetof(struct st_rfc4175_video_hdr, ipv4) !=
                   offsetof(struct mt_udp_hdr, ipv4));
  RTE_BUILD_BUG_ON(offsetof(struct st_rfc4175_video_hdr, udp) !=
                   offsetof(struct mt_udp_hdr, udp));
  RTE_BUILD_BUG_ON(sizeof(struct st_rfc3550_hdr) != 54);
  RTE_BUILD_BUG_ON(sizeof(struct st22_rfc9134_video_hdr) != 58);
  RTE_BUILD_BUG_ON(sizeof(struct st22_boxes) != 60);

  mgr->parent = impl;
  mgr->idx = idx;

  for (i = 0; i < ST_SCH_MAX_TX_VIDEO_SESSIONS; i++) {
    rte_spinlock_init(&mgr->mutex[i]);
  }
  mt_sch_dp_slot_init(&mgr->dp_slot);

  memset(&ops, 0x0, sizeof(ops));
  ops.priv = mgr;
  ops.name = "tx_video_sessions_mgr";
  ops.start = tvs_tasklet_start;
  ops.handler = tvs_tasklet_handler;

  mgr->tasklet = mtl_sch_register_tasklet(sch, &ops);
  if (!mgr->tasklet) {
    err("%s(%d), mtl_sch_register_tasklet fail\n", __func__, idx);
    return -EIO;
  }

  info("%s(%d), succ\n", __func__, idx);
  return 0;
}

static int tv_mgr_uinit(struct st_tx_video_sessions_mgr* mgr) {
  int m_idx = mgr->idx;
  struct st_tx_video_session_impl* s;

  if (mgr->tasklet) {
    mtl_sch_unregister_tasklet(mgr->tasklet);
    mgr->tasklet = NULL;
  }

  for (int i = 0; i < ST_SCH_MAX_TX_VIDEO_SESSIONS; i++) {
    s = tx_video_session_get(mgr, i);
    if (!s) continue;

    warn("%s(%d), session %d still attached\n", __func__, m_idx, i);
    tv_mgr_free_session(mgr, s);
    tx_video_session_put(mgr, i);
  }

  info("%s(%d), succ\n", __func__, m_idx);
  return 0;
}

static int tv_mgr_update(struct st_tx_video_sessions_mgr* mgr) {
  int max_idx = 0;
  struct mtl_main_impl* impl = mgr->parent;
  uint64_t sleep_us = mt_sch_default_sleep_us(impl);
  struct st_tx_video_session_impl* s;

  for (int i = 0; i < ST_SCH_MAX_TX_VIDEO_SESSIONS; i++) {
    s = mgr->sessions[i];
    if (!s) continue;
    max_idx = i + 1;
    sleep_us = RTE_MIN(s->advice_sleep_us, sleep_us);
  }
  dbg("%s(%d), sleep us %" PRIu64 ", max_idx %d\n", __func__, mgr->idx, sleep_us,
      max_idx);
  mgr->max_idx = max_idx;
  if (mgr->tasklet) mt_tasklet_set_sleep(mgr->tasklet, sleep_us);
  return 0;
}

int st_tx_video_sessions_sch_init(struct mtl_main_impl* impl, struct mtl_sch_impl* sch) {
  int ret, idx = sch->idx;

  if (sch->tx_video_init) return 0;

  /* create tx video context */
  struct st_tx_video_sessions_mgr* tx_video_mgr = &sch->tx_video_mgr;
  ret = tv_mgr_init(impl, sch, tx_video_mgr);
  if (ret < 0) {
    err("%s(%d), st_tv_mgr_init fail %d\n", __func__, idx, ret);
    return ret;
  }

  ret = st_video_transmitter_init(impl, sch, tx_video_mgr, &sch->video_transmitter);
  if (ret < 0) {
    tv_mgr_uinit(tx_video_mgr);
    err("%s(%d), st_video_transmitter_init fail %d\n", __func__, idx, ret);
    return ret;
  }

  mt_stat_register(impl, tv_sessions_stat, tx_video_mgr, "tx_video");
  sch->tx_video_init = true;
  return 0;
}

int st_tx_video_sessions_sch_uinit(struct mtl_main_impl* impl, struct mtl_sch_impl* sch) {
  if (!sch->tx_video_init) return 0;

  struct st_tx_video_sessions_mgr* tx_video_mgr = &sch->tx_video_mgr;

  mt_stat_unregister(impl, tv_sessions_stat, tx_video_mgr);
  st_video_transmitter_uinit(&sch->video_transmitter);
  tv_mgr_uinit(tx_video_mgr);
  sch->tx_video_init = false;

  return 0;
}

int st_tx_video_session_migrate(struct st_tx_video_sessions_mgr* mgr,
                                struct st_tx_video_session_impl* s, int idx) {
  /* the lead it measured on the scheduler it leaves */
  tv_behind_err(s->mgr->idx, 0, INFINITY, s->lead_min_ns, 0);
  /* under both slots' locks: the new scheduler's late entries wait for its retry too */
  uint8_t refused =
      atomic_exchange_explicit(&s->mgr->trs_refused[s->idx], 0, memory_order_relaxed);
  s->mgr = mgr;
  tv_session_bind(s, idx);
  atomic_store_explicit(&mgr->trs_refused[idx], refused, memory_order_relaxed);
  return 0;
}

/* Remove any session ports that map to a down physical port.
 * When a down port is found at index i, all further entries are shifted down
 * one slot (port[i] = port[i+1], ...) and num_port is decremented.
 * Only ops->port[] is shifted — all other per-port arrays (dip_addr, udp_port, etc.)
 * are left untouched; with the reduced num_port they are simply never indexed.
 * Returns -EIO if every port is down (caller must abort). */
static int tv_ops_prune_down_ports(struct mtl_main_impl* impl, struct st20_tx_ops* ops) {
  int num_ports = ops->num_port;

  if (num_ports > MTL_SESSION_PORT_MAX || num_ports <= 0) {
    err("%s, invalid num_ports %d\n", __func__, num_ports);
    return -EINVAL;
  }

  for (int i = 0; i < num_ports; i++) {
    enum mtl_port phy = mt_port_by_name(impl, ops->port[i]);
    if (phy >= MTL_PORT_MAX || !mt_if_port_is_down(impl, phy)) continue;

    warn("%s(%d), port %s is down, it will not be used\n", __func__, i, ops->port[i]);

    /* shift all further port names one slot down */
    for (int j = i; j < num_ports - 1; j++) {
      mt_memcpy(ops->port[j], ops->port[j + 1], MTL_PORT_MAX_LEN);
      mt_memcpy(ops->dip_addr[j], ops->dip_addr[j + 1], MTL_IP_ADDR_LEN);
      mt_memcpy(ops->tx_dst_mac[j], ops->tx_dst_mac[j + 1], MTL_MAC_ADDR_LEN);
      ops->udp_port[j] = ops->udp_port[j + 1];
      ops->udp_src_port[j] = ops->udp_src_port[j + 1];
    }

    num_ports--;
    i--;
  }

  if (num_ports == 0) {
    err("%s, all %d port(s) are down, cannot create session\n", __func__, ops->num_port);
    return -EIO;
  }

  if (num_ports < ops->num_port) {
    info("%s, reduced num_port %d -> %d after pruning down ports\n", __func__,
         ops->num_port, num_ports);
    ops->num_port = num_ports;
  }

  return 0;
}

static int tv_ops_check(struct st20_tx_ops* ops) {
  int num_ports = ops->num_port, ret;
  uint8_t* ip = NULL;

  if ((num_ports > MTL_SESSION_PORT_MAX) || (num_ports <= 0)) {
    err("%s, invalid num_ports %d\n", __func__, num_ports);
    return -EINVAL;
  }

  for (int i = 0; i < num_ports; i++) {
    ip = ops->dip_addr[i];
    ret = mt_ip_addr_check(ip);
    if (ret < 0) {
      err("%s(%d), invalid ip %d.%d.%d.%d\n", __func__, i, ip[0], ip[1], ip[2], ip[3]);
      return -EINVAL;
    }
  }

  if (num_ports > 1) {
    if (0 == memcmp(ops->dip_addr[0], ops->dip_addr[1], MTL_IP_ADDR_LEN)) {
      err("%s, same %d.%d.%d.%d for both ip\n", __func__, ip[0], ip[1], ip[2], ip[3]);
      return -EINVAL;
    }
  }

  if (st20_is_frame_type(ops->type)) {
    if ((ops->framebuff_cnt < 2) || (ops->framebuff_cnt > ST20_FB_MAX_COUNT)) {
      err("%s, invalid framebuff_cnt %d, should in range [2:%d]\n", __func__,
          ops->framebuff_cnt, ST20_FB_MAX_COUNT);
      return -EINVAL;
    }
    if (!ops->get_next_frame) {
      err("%s, pls set get_next_frame\n", __func__);
      return -EINVAL;
    }
    if (ops->type == ST20_TYPE_SLICE_LEVEL) {
      if (!ops->query_frame_lines_ready) {
        err("%s, pls set query_frame_lines_ready\n", __func__);
        return -EINVAL;
      }
    }
  } else if (ops->type == ST20_TYPE_RTP_LEVEL) {
    if (ops->rtp_ring_size <= 0) {
      err("%s, invalid rtp_ring_size %d\n", __func__, ops->rtp_ring_size);
      return -EINVAL;
    }
    if (ops->rtp_frame_total_pkts <= 0) {
      err("%s, invalid rtp_frame_total_pkts %d\n", __func__, ops->rtp_frame_total_pkts);
      return -EINVAL;
    }
    if (!ops->rtp_pkt_size || ops->rtp_pkt_size > TV_RTP_PKT_MAX_SIZE) {
      err("%s, invalid rtp_pkt_size %u, allowed [1:%zu]\n", __func__, ops->rtp_pkt_size,
          TV_RTP_PKT_MAX_SIZE);
      return -EINVAL;
    }
    if (!ops->notify_rtp_done) {
      err("%s, pls set notify_rtp_done\n", __func__);
      return -EINVAL;
    }
  }

  if (!st_is_valid_payload_type(ops->payload_type)) {
    err("%s, invalid payload_type %d\n", __func__, ops->payload_type);
    return -EINVAL;
  }

  if (ops->flags & ST20_TX_FLAG_EXACT_USER_PACING &&
      !(ops->flags & ST20_TX_FLAG_USER_PACING)) {
    err("%s, invalid flags 0x%x, need set USER_PACING with EXACT_USER_PACING\n", __func__,
        ops->flags);
    return -EINVAL;
  }

  return 0;
}

static int tv_st22_ops_prune_down_ports(struct mtl_main_impl* impl,
                                        struct st22_tx_ops* ops) {
  int num_ports = ops->num_port;

  if (num_ports > MTL_SESSION_PORT_MAX || num_ports <= 0) {
    err("%s, invalid num_ports %d\n", __func__, num_ports);
    return -EINVAL;
  }

  for (int i = 0; i < num_ports; i++) {
    enum mtl_port phy = mt_port_by_name(impl, ops->port[i]);
    if (phy >= MTL_PORT_MAX || !mt_if_port_is_down(impl, phy)) continue;

    warn("%s(%d), port %s is down, it will not be used\n", __func__, i, ops->port[i]);

    for (int j = i; j < num_ports - 1; j++) {
      mt_memcpy(ops->port[j], ops->port[j + 1], MTL_PORT_MAX_LEN);
      mt_memcpy(ops->dip_addr[j], ops->dip_addr[j + 1], MTL_IP_ADDR_LEN);
      mt_memcpy(ops->tx_dst_mac[j], ops->tx_dst_mac[j + 1], MTL_MAC_ADDR_LEN);
      ops->udp_port[j] = ops->udp_port[j + 1];
      ops->udp_src_port[j] = ops->udp_src_port[j + 1];
    }

    num_ports--;
    i--;
  }

  if (num_ports == 0) {
    err("%s, all %d port(s) are down, cannot create session\n", __func__, ops->num_port);
    return -EIO;
  }

  if (num_ports < ops->num_port) {
    info("%s, reduced num_port %d -> %d after pruning down ports\n", __func__,
         ops->num_port, num_ports);
    ops->num_port = num_ports;
  }

  return 0;
}

static int tv_st22_ops_check(struct st22_tx_ops* ops) {
  int num_ports = ops->num_port, ret;
  uint8_t* ip = NULL;

  if ((num_ports > MTL_SESSION_PORT_MAX) || (num_ports <= 0)) {
    err("%s, invalid num_ports %d\n", __func__, num_ports);
    return -EINVAL;
  }

  for (int i = 0; i < num_ports; i++) {
    ip = ops->dip_addr[i];
    ret = mt_ip_addr_check(ip);
    if (ret < 0) {
      err("%s(%d), invalid ip %d.%d.%d.%d\n", __func__, i, ip[0], ip[1], ip[2], ip[3]);
      return -EINVAL;
    }
  }

  if (num_ports > 1) {
    if (0 == memcmp(ops->dip_addr[0], ops->dip_addr[1], MTL_IP_ADDR_LEN)) {
      err("%s, same %d.%d.%d.%d for both ip\n", __func__, ip[0], ip[1], ip[2], ip[3]);
      return -EINVAL;
    }
  }

  if (ops->type == ST22_TYPE_FRAME_LEVEL) {
    if ((ops->framebuff_cnt < 2) || (ops->framebuff_cnt > ST22_FB_MAX_COUNT)) {
      err("%s, invalid framebuff_cnt %d, should in range [2:%d]\n", __func__,
          ops->framebuff_cnt, ST22_FB_MAX_COUNT);
      return -EINVAL;
    }
    if (ops->pack_type != ST22_PACK_CODESTREAM) {
      err("%s, invalid pack_type %d\n", __func__, ops->pack_type);
      return -EINVAL;
    }
    if (!ops->framebuff_max_size) {
      err("%s, pls set framebuff_max_size\n", __func__);
      return -EINVAL;
    }
    if (!ops->get_next_frame) {
      err("%s, pls set get_next_frame\n", __func__);
      return -EINVAL;
    }
  }

  if (ops->type == ST22_TYPE_RTP_LEVEL) {
    if (ops->rtp_ring_size <= 0) {
      err("%s, invalid rtp_ring_size %d\n", __func__, ops->rtp_ring_size);
      return -EINVAL;
    }
    if (!ops->rtp_pkt_size || ops->rtp_pkt_size > TV_RTP_PKT_MAX_SIZE) {
      err("%s, invalid rtp_pkt_size %u, allowed [1:%zu]\n", __func__, ops->rtp_pkt_size,
          TV_RTP_PKT_MAX_SIZE);
      return -EINVAL;
    }
    if (!ops->notify_rtp_done) {
      err("%s, pls set notify_rtp_done\n", __func__);
      return -EINVAL;
    }
  }

  if (!st_is_valid_payload_type(ops->payload_type)) {
    err("%s, invalid payload_type %d\n", __func__, ops->payload_type);
    return -EINVAL;
  }

  return 0;
}

/* the socket of the session's P port, or the one the app forces */
static int tv_api_socket(struct mtl_main_impl* impl, const char* port_name,
                         bool force_numa, int socket_id, int* socket) {
  enum mtl_port port = mt_port_by_name(impl, port_name);

  if (port >= MTL_PORT_MAX) return -EINVAL;
  *socket = mt_socket_id(impl, port);
  if (force_numa) {
    *socket = socket_id;
    info("%s, FORCE_NUMA to socket %d\n", __func__, *socket);
  }
  return 0;
}

static bool tv_mgr_full(const struct st_tx_video_sessions_mgr* mgr) {
  for (int i = 0; i < ST_SCH_MAX_TX_VIDEO_SESSIONS; i++)
    if (!mgr->sessions[i]) return false;
  return true;
}

/* A scheduler with quota_mbs and a free TX video slot, returned with its
 * tx_video_mgr_mutex held: one whose slots are all taken gives the quota back, and the
 * next is tried. */
static struct mtl_sch_impl* tv_sch_get(struct mtl_main_impl* impl, int quota_mbs,
                                       int socket) {
  mt_sch_mask_t mask = MT_SCH_MASK_ALL;

  while (mask) {
    struct mtl_sch_impl* sch =
        mt_sch_get_by_socket(impl, quota_mbs, MT_SCH_TYPE_DEFAULT, mask, socket);
    if (!sch) return NULL;
    mt_pthread_mutex_lock(&sch->tx_video_mgr_mutex);
    if (!tv_mgr_full(&sch->tx_video_mgr)) return sch;
    mt_pthread_mutex_unlock(&sch->tx_video_mgr_mutex);
    info("%s(%d), no free tx video session slot, try another sch\n", __func__, sch->idx);
    mt_sch_put(sch, quota_mbs);
    mask &= ~MTL_BIT64(sch->idx);
  }
  return NULL;
}

/* a session on a scheduler of socket with quota_mbs to spare and a free slot; NULL with
 * no scheduler taken */
static struct st_tx_video_session_impl* tv_api_create(struct mtl_main_impl* impl,
                                                      int quota_mbs, int socket,
                                                      struct st20_tx_ops* ops,
                                                      enum mt_handle_type s_type,
                                                      struct st22_tx_ops* st22_frame_ops,
                                                      struct mtl_sch_impl** sch_out) {
  struct st_tx_video_session_impl* s;
  struct mtl_sch_impl* sch;
  struct rte_ether_addr dst_mac[MTL_SESSION_PORT_MAX];
  int ret;

  if (tv_dst_macs(impl, ops, ops->dip_addr, dst_mac) < 0) return NULL;
  sch = tv_sch_get(impl, quota_mbs, socket);
  if (!sch) {
    err("%s, get sch fail\n", __func__);
    return NULL;
  }

  ret = st_tx_video_sessions_sch_init(impl, sch);
  if (ret < 0) {
    mt_pthread_mutex_unlock(&sch->tx_video_mgr_mutex);
    err("%s, tx video sch init fail %d\n", __func__, ret);
    mt_sch_put(sch, quota_mbs);
    return NULL;
  }

  s = tv_mgr_attach(sch, ops, s_type, st22_frame_ops, dst_mac);
  mt_pthread_mutex_unlock(&sch->tx_video_mgr_mutex);
  if (!s) {
    err("%s(%d), st_tx_sessions_mgr_attach fail\n", __func__, sch->idx);
    mt_sch_put(sch, quota_mbs);
    return NULL;
  }
  *sch_out = sch;
  return s;
}

static bool tv_api_drained(void* session) {
  struct st_tx_video_session_impl* s = session;
  struct st_tx_video_sessions_mgr* mgr;
  int idx;

  if (tv_api_lock(s, &mgr, &idx) < 0) return false;
  bool drained = tv_drained(s);
  tx_video_session_put(mgr, idx);
  return drained;
}

bool st_tx_video_session_idle(struct st_tx_video_session_impl* s) {
  struct st_tx_video_sessions_mgr* mgr;
  int idx;

  if (tv_api_lock(s, &mgr, &idx) < 0) return false;
  bool idle = tv_empty(s);
  tx_video_session_put(mgr, idx);
  return idle;
}

static void tv_api_drain(struct mtl_main_impl* impl, struct mtl_sch_impl* sch,
                         struct st_tx_video_session_impl* s) {
  st_tx_drain(impl, sch, (uint64_t)s->pacing.frame_time, tv_api_drained, s,
              &s->free_deadline_ns);
}

/* detaches the session and gives its quota back to its scheduler, *handle_sch */
static int tv_api_free(struct mtl_sch_impl** handle_sch,
                       struct st_tx_video_session_impl* s, int quota_mbs) {
  struct mtl_sch_impl* sch = *handle_sch;
  int ret;

  mt_pthread_mutex_lock(&sch->tx_video_mgr_mutex);
  /* a migration, which holds the mutex of both schedulers, may have moved it since */
  while (sch != *handle_sch) {
    mt_pthread_mutex_unlock(&sch->tx_video_mgr_mutex);
    sch = *handle_sch;
    mt_pthread_mutex_lock(&sch->tx_video_mgr_mutex);
  }
  int sch_idx = sch->idx, idx = s->idx;
  ret = tv_mgr_detach(&sch->tx_video_mgr, s);
  mt_pthread_mutex_unlock(&sch->tx_video_mgr_mutex);
  if (ret < 0) {
    err("%s(%d,%d), st_tx_sessions_mgr_detach fail\n", __func__, sch_idx, idx);
    return ret;
  }

  ret = mt_sch_put(sch, quota_mbs);
  if (ret < 0) err("%s(%d, %d), mt_sch_put fail\n", __func__, sch_idx, idx);

  /* update mgr status */
  mt_pthread_mutex_lock(&sch->tx_video_mgr_mutex);
  tv_mgr_update(&sch->tx_video_mgr);
  mt_pthread_mutex_unlock(&sch->tx_video_mgr_mutex);
  return 0;
}

static int tv_api_update_destination(struct mtl_sch_impl* sch,
                                     struct st_tx_video_session_impl* s,
                                     struct st_tx_dest_info* dst) {
  int idx = s->idx, sch_idx = sch->idx;
  int ret;

  ret = st_tx_dest_info_check(dst, s->ops.num_port);
  if (ret < 0) return ret;

  ret = tv_mgr_update_dst(s, dst);
  if (ret == -EBUSY) {
    warn("%s(%d), not from a callback of its scheduler\n", __func__, idx);
    return ret;
  }
  if (ret < 0) {
    err("%s(%d), online update fail %d\n", __func__, idx, ret);
    return ret;
  }

  info("%s(%d,%d), succ\n", __func__, sch_idx, idx);
  return 0;
}

static void* tv_api_get_mbuf(struct st_tx_video_session_impl* s, void** usrptr) {
  struct rte_mbuf* pkt;
  int idx = s->idx;
  struct rte_ring* packet_ring = s->packet_ring;

  if (!packet_ring) {
    err("%s(%d), packet ring is not created\n", __func__, idx);
    return NULL;
  }

  if (rte_ring_full(packet_ring)) {
    dbg("%s(%d), packet ring is full\n", __func__, idx);
    return NULL;
  }

  struct rte_mempool* mp =
      s->tx_no_chain
          ? __atomic_load_n(&s->mbuf_mempool_hdr[MTL_SESSION_PORT_P], __ATOMIC_ACQUIRE)
          : __atomic_load_n(&s->mbuf_mempool_chain, __ATOMIC_ACQUIRE);
  pkt = rte_pktmbuf_alloc(mp);
  if (!pkt) {
    dbg("%s(%d), pkt alloc fail\n", __func__, idx);
    return NULL;
  }

  size_t hdr_offset = s->tx_no_chain ? sizeof(struct mt_udp_hdr) : 0;
  *usrptr = rte_pktmbuf_mtod_offset(pkt, void*, hdr_offset);
  return pkt;
}

/* queues the packet for the session, frees it on failure */
static int tv_api_put_mbuf_tai(struct st_tx_video_session_impl* s, void* mbuf,
                               uint16_t len, uint64_t tai) {
  struct rte_mbuf* pkt = (struct rte_mbuf*)mbuf;
  int idx = s->idx;
  struct rte_ring* packet_ring = s->packet_ring;
  int ret;

  if (!packet_ring) {
    err("%s(%d), packet ring is not created\n", __func__, idx);
    rte_pktmbuf_free(mbuf);
    return -EIO;
  }

  if (len > s->rtp_pkt_max_size) {
    err("%s(%d), invalid len %u, allowed %u\n", __func__, idx, len, s->rtp_pkt_max_size);
    rte_pktmbuf_free(mbuf);
    return -EIO;
  }

  if (s->tx_no_chain) len += sizeof(struct mt_udp_hdr);

  if (s->ops.flags & ST20_TX_FLAG_USER_PACING)
    *RTE_MBUF_DYNFIELD(pkt, s->user_tai_offset, uint64_t*) = tai;
  pkt->data_len = pkt->pkt_len = len;
  ret = rte_ring_sp_enqueue(packet_ring, (void*)pkt);
  if (ret < 0) {
    err("%s(%d), can not enqueue to the rte ring\n", __func__, idx);
    rte_pktmbuf_free(mbuf);
    return -EBUSY;
  }

  return 0;
}

/* the scheduler quota of an st20 session, Mb/s on all its ports */
static int tv_st20_quota_mbs(struct mtl_main_impl* impl, struct st20_tx_ops* ops,
                             int* quota_mbs) {
  int height = (int)(ops->interlaced ? (ops->height >> 1) : ops->height);
  uint64_t bps;
  int ret = st20_get_bandwidth_bps((int)ops->width, height, ops->fmt, ops->fps,
                                   ops->interlaced, &bps);
  if (ret < 0) {
    err("%s, st20_get_bandwidth_bps fail\n", __func__);
    return ret;
  }
  *quota_mbs = (int)(bps / (uint64_t)(1000 * 1000));
  *quota_mbs *= ops->num_port;
  if (!mt_user_quota_active(impl)) {
    if (ST20_TYPE_RTP_LEVEL == ops->type) {
      *quota_mbs = *quota_mbs * ST_QUOTA_TX1080P_PER_SCH / ST_QUOTA_TX1080P_RTP_PER_SCH;
    }
  }
  return 0;
}

st20_tx_handle st20_tx_create(mtl_handle mt, struct st20_tx_ops* ops) {
  struct mtl_main_impl* impl = mt;
  struct mtl_sch_impl* sch;
  struct st_tx_video_session_handle_impl* s_impl;
  struct st_tx_video_session_impl* s;
  int quota_mbs, socket, ret;
  notice("%s, start for %s\n", __func__, mt_string_safe(ops->name));

  if (impl->type != MT_HANDLE_MAIN) {
    err("%s, invalid type %d\n", __func__, impl->type);
    return NULL;
  }

  ret = tv_ops_prune_down_ports(impl, ops);
  if (ret < 0) {
    err("%s, tv_ops_prune_down_ports fail %d\n", __func__, ret);
    return NULL;
  }

  ret = tv_ops_check(ops);
  if (ret < 0) {
    err("%s, st_tv_ops_check fail %d\n", __func__, ret);
    return NULL;
  }
  if (tv_st20_quota_mbs(impl, ops, &quota_mbs) < 0) return NULL;
  if (tv_api_socket(impl, ops->port[MTL_SESSION_PORT_P],
                    ops->flags & ST20_TX_FLAG_FORCE_NUMA, ops->socket_id, &socket) < 0)
    return NULL;

  s_impl = mt_rte_zmalloc_socket(sizeof(*s_impl), socket);
  if (!s_impl) {
    err("%s, s_impl malloc fail on socket %d\n", __func__, socket);
    return NULL;
  }
  s = tv_api_create(impl, quota_mbs, socket, ops, MT_HANDLE_TX_VIDEO, NULL, &sch);
  if (!s) {
    mt_rte_free(s_impl);
    return NULL;
  }

  /* update mgr status */
  mt_pthread_mutex_lock(&sch->tx_video_mgr_mutex);
  tv_mgr_update(&sch->tx_video_mgr);
  mt_pthread_mutex_unlock(&sch->tx_video_mgr_mutex);

  s_impl->parent = impl;
  s_impl->type = MT_HANDLE_TX_VIDEO;
  s_impl->sch = sch;
  s_impl->impl = s;
  s_impl->quota_mbs = quota_mbs;

  /* the admin takes a session by its handle, under this lock */
  rte_spinlock_lock(&sch->tx_video_mgr.mutex[s->idx]);
  s->st20_handle = s_impl;
  rte_spinlock_unlock(&sch->tx_video_mgr.mutex[s->idx]);

  rte_atomic32_inc(&impl->st20_tx_sessions_cnt);
  notice("%s(%d,%d), succ on %p\n", __func__, sch->idx, s->idx, s);
  return s_impl;
}

int st20_tx_set_ext_frame(st20_tx_handle handle, uint16_t idx,
                          struct st20_ext_frame* ext_frame) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  struct st_tx_video_session_impl* s;
  int s_idx;
  int ret;

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_HANDLE_TX_VIDEO, -EINVAL);

  if (!ext_frame) {
    err("%s, NULL ext frame\n", __func__);
    ret = -EIO;
    goto out;
  }

  s = s_impl->impl;
  s_idx = s->idx;

  if (ext_frame->buf_len < s->st20_fb_size) {
    err("%s(%d), ext framebuffer size %" PRIu64 " can not hold frame, need %" PRIu64 "\n",
        __func__, s_idx, ext_frame->buf_len, s->st20_fb_size);
    ret = -EIO;
    goto out;
  }
  void* addr = ext_frame->buf_addr;
  if (!addr) {
    err("%s(%d), invalid ext frame address\n", __func__, s_idx);
    ret = -EIO;
    goto out;
  }
  rte_iova_t iova_addr = ext_frame->buf_iova;
  if (iova_addr == MTL_BAD_IOVA || iova_addr == 0) {
    err("%s(%d), invalid ext frame iova 0x%" PRIx64 "\n", __func__, s_idx, iova_addr);
    ret = -EIO;
    goto out;
  }

  for (int i = 0; i < s->st20_frames_cnt; i++) {
    if (addr == s->st20_frames[i].addr) {
      warn_once("%s(%d), buffer %p still in tansport!\n", __func__, s_idx, addr);
    }
  }

  if (idx >= s->st20_frames_cnt) {
    err("%s(%d), invalid idx %d, should be in range [0, %d]\n", __func__, s_idx, idx,
        s->st20_frames_cnt);
    ret = -EIO;
    goto out;
  }
  if (!s->st20_frames) {
    err("%s(%d), st20_frames not valid\n", __func__, s_idx);
    ret = -EINVAL;
    goto out;
  }
  struct st_frame_trans* frame = &s->st20_frames[idx];
  int refcnt = rte_atomic32_read(&frame->refcnt);
  if (refcnt) {
    err("%s(%d), frame %d are not free, refcnt %d\n", __func__, s_idx, idx, refcnt);
    ret = -EINVAL;
    goto out;
  }
  if (!(frame->flags & ST_FT_FLAG_EXT)) {
    err("%s(%d), frame %d are not ext enabled\n", __func__, s_idx, idx);
    ret = -EINVAL;
    goto out;
  }

  frame->addr = addr;
  frame->iova = iova_addr;
  ret = 0;
out:
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

void* st20_tx_get_framebuffer(st20_tx_handle handle, uint16_t idx) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  struct st_tx_video_session_impl* s;
  void* ret_addr = NULL;

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_HANDLE_TX_VIDEO, NULL);

  s = s_impl->impl;

  if (idx >= s->st20_frames_cnt) {
    err("%s, invalid idx %d, should be in range [0, %d]\n", __func__, idx,
        s->st20_frames_cnt);
    goto out;
  }
  if (!s->st20_frames) {
    err("%s, st20_frames not allocated\n", __func__);
    goto out;
  }

  ret_addr = s->st20_frames[idx].addr;
  /* an ext frame inside its notify_frame_done */
  if (!ret_addr) ret_addr = s->st20_frames[idx].done_addr;
  if (!ret_addr) err("%s, st20_frames not allocated\n", __func__);
out:
  MT_HANDLE_RELEASE(s_impl);
  return ret_addr;
}

size_t st20_tx_get_framebuffer_size(st20_tx_handle handle) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  struct st_tx_video_session_impl* s;
  size_t ret;

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_HANDLE_TX_VIDEO, 0);

  s = s_impl->impl;
  ret = s->st20_fb_size;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_tx_get_framebuffer_count(st20_tx_handle handle) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  struct st_tx_video_session_impl* s;
  int ret;

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_HANDLE_TX_VIDEO, -EINVAL);

  s = s_impl->impl;
  ret = s->st20_frames_cnt;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

void* st20_tx_get_mbuf(st20_tx_handle handle, void** usrptr) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  void* pkt;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_TX_VIDEO, NULL);
  pkt = tv_api_get_mbuf(s_impl->impl, usrptr);
  MT_HANDLE_RELEASE(s_impl);
  return pkt;
}

int st20_tx_put_mbuf(st20_tx_handle handle, void* mbuf, uint16_t len) {
  return st20_tx_put_mbuf_tai(handle, mbuf, len, 0);
}

int st20_tx_put_mbuf_tai(st20_tx_handle handle, void* mbuf, uint16_t len, uint64_t tai) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  int ret;

  if (!len) {
    rte_pktmbuf_free(mbuf);
    return -EIO;
  }

  /* Acquire ref; on failure free the caller's mbuf and return -EIO. */
  if (mt_handle_acquire(&s_impl->lc_destroying, &s_impl->lc_refcnt, &s_impl->type,
                        MT_HANDLE_TX_VIDEO) < 0) {
    rte_pktmbuf_free(mbuf);
    return -EIO;
  }

  ret = tv_api_put_mbuf_tai(s_impl->impl, mbuf, len, tai);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_tx_get_sch_idx(st20_tx_handle handle) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_HANDLE_TX_VIDEO, -EINVAL);

  ret = s_impl->sch->idx;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_tx_get_pacing_params(st20_tx_handle handle, double* tr_offset_ns, double* trs_ns,
                              uint32_t* vrx_pkts) {
  struct st_tx_video_session_handle_impl* s_impl = handle;

  if (!handle) {
    err("%s, invalid handle %p\n", __func__, handle);
    return -EINVAL;
  }

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_HANDLE_TX_VIDEO, -EINVAL);

  struct st_tx_video_session_impl* s = s_impl->impl;
  if (tr_offset_ns) *tr_offset_ns = (double)s->pacing.tr_offset;
  if (trs_ns) *trs_ns = (double)s->pacing.trs;
  if (vrx_pkts) *vrx_pkts = s->pacing.vrx;
  MT_HANDLE_RELEASE(s_impl);
  return 0;
}

#define TV_USER_STATS_CNT (29) /* the uint64_t fields of struct st20_tx_user_stats */

int st20_tx_get_session_stats(st20_tx_handle handle, struct st20_tx_user_stats* stats) {
  struct st_tx_video_session_handle_impl* s_impl = handle;

  if (!handle || !stats) {
    err("%s, invalid handle %p or stats %p\n", __func__, handle, stats);
    return -EINVAL;
  }

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_HANDLE_TX_VIDEO, -EINVAL);
  struct st_tx_video_session_impl* s = s_impl->impl;
  const uint64_t* cur = (const uint64_t*)&s->port_user_stats;
  const uint64_t* base = (const uint64_t*)&s->stat_api_base;
  uint64_t* out = (uint64_t*)stats;

  RTE_BUILD_BUG_ON(sizeof(*stats) != TV_USER_STATS_CNT * sizeof(uint64_t));
  RTE_BUILD_BUG_ON(sizeof(void*) != 8);
  /* base[i] is a value cur[i] had, so cur[i] loaded after its acquire is no smaller */
  for (size_t i = 0; i < TV_USER_STATS_CNT; i++) {
    uint64_t b = __atomic_load_n(&base[i], __ATOMIC_ACQUIRE);
    out[i] = __atomic_load_n(&cur[i], __ATOMIC_RELAXED) - b;
  }
  MT_HANDLE_RELEASE(s_impl);
  return 0;
}

int st20_tx_reset_session_stats(st20_tx_handle handle) {
  struct st_tx_video_session_handle_impl* s_impl = handle;

  if (!handle) {
    err("%s, invalid handle %p\n", __func__, handle);
    return -EINVAL;
  }

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_HANDLE_TX_VIDEO, -EINVAL);
  struct st_tx_video_session_impl* s = s_impl->impl;
  const uint64_t* cur = (const uint64_t*)&s->port_user_stats;
  uint64_t* base = (uint64_t*)&s->stat_api_base;

  rte_spinlock_lock(&s->stat_reset_lock);
  for (size_t i = 0; i < TV_USER_STATS_CNT; i++)
    __atomic_store_n(&base[i], __atomic_load_n(&cur[i], __ATOMIC_RELAXED),
                     __ATOMIC_RELEASE);
  rte_spinlock_unlock(&s->stat_reset_lock);
  MT_HANDLE_RELEASE(s_impl);
  return 0;
}

int st20_tx_free(st20_tx_handle handle) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  struct mtl_main_impl* impl;
  int sch_idx, idx, ret;

  /* in a callback on its scheduler the calling tasklet may still use the session */
  if (s_impl->type == MT_HANDLE_TX_VIDEO && mt_sch_on_own_thread(s_impl->sch)) {
    warn("%s, not from a callback of its scheduler\n", __func__);
    return -EBUSY;
  }

  int _gd =
      mt_handle_begin_destroy(&s_impl->lc_destroying, &s_impl->type, MT_HANDLE_TX_VIDEO);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s, invalid type %d\n", __func__, s_impl->type);
    return _gd;
  }
  mt_handle_drain(&s_impl->lc_refcnt);
  tv_api_drain(s_impl->parent, s_impl->sch, s_impl->impl);

  impl = s_impl->parent;
  idx = s_impl->impl->idx;
  sch_idx = s_impl->sch->idx;
  notice("%s(%d,%d), start\n", __func__, sch_idx, idx);

  ret = tv_api_free(&s_impl->sch, s_impl->impl, s_impl->quota_mbs);
  if (ret < 0) return ret;
  mt_rte_free(s_impl);
  rte_atomic32_dec(&impl->st20_tx_sessions_cnt);
  notice("%s(%d,%d), succ\n", __func__, sch_idx, idx);
  return 0;
}

int st20_tx_update_destination(st20_tx_handle handle, struct st_tx_dest_info* dst) {
  struct st_tx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_TX_VIDEO, -EIO);
  ret = tv_api_update_destination(s_impl->sch, s_impl->impl, dst);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

/* the scheduler quota of an st22 session, Mb/s on all its ports */
static int tv_st22_quota_mbs(struct mtl_main_impl* impl, struct st22_tx_ops* ops,
                             int* quota_mbs) {
  uint64_t bps;
  int ret;

  if (ST22_TYPE_RTP_LEVEL == ops->type) {
    ret = st22_rtp_bandwidth_bps(ops->rtp_frame_total_pkts, ops->rtp_pkt_size, ops->fps,
                                 &bps);
    if (ret < 0) {
      err("%s, rtp_bandwidth_bps fail\n", __func__);
      return ret;
    }
    *quota_mbs = (int)(bps / (uint64_t)(1000 * 1000));
    *quota_mbs *= ops->num_port;
    if (!mt_user_quota_active(impl)) {
      *quota_mbs = *quota_mbs * ST_QUOTA_TX1080P_PER_SCH / ST_QUOTA_TX1080P_RTP_PER_SCH;
    }
  } else {
    ret = st22_frame_bandwidth_bps(ops->framebuff_max_size, ops->fps, &bps);
    if (ret < 0) {
      err("%s, frame_bandwidth_bps fail\n", __func__);
      return ret;
    }
    *quota_mbs = (int)(bps / (uint64_t)(1000 * 1000));
    *quota_mbs *= ops->num_port;
  }
  return 0;
}

/* the st20 ops an st22 session runs on: frame level, or rtp level */
static void tv_st22_to_st20_ops(struct st22_tx_ops* ops, struct st20_tx_ops* st20_ops) {
  memset(st20_ops, 0, sizeof(*st20_ops));
  st20_ops->name = ops->name;
  st20_ops->priv = ops->priv;
  st20_ops->num_port = ops->num_port;
  for (int i = 0; i < ops->num_port; i++) {
    memcpy(st20_ops->dip_addr[i], ops->dip_addr[i], MTL_IP_ADDR_LEN);
    snprintf(st20_ops->port[i], MTL_PORT_MAX_LEN, "%s", ops->port[i]);
    st20_ops->udp_src_port[i] = ops->udp_src_port[i];
    st20_ops->udp_port[i] = ops->udp_port[i];
  }
  if (ops->flags & ST22_TX_FLAG_USER_P_MAC) {
    memcpy(&st20_ops->tx_dst_mac[MTL_SESSION_PORT_P][0],
           &ops->tx_dst_mac[MTL_SESSION_PORT_P][0], MTL_MAC_ADDR_LEN);
    st20_ops->flags |= ST20_TX_FLAG_USER_P_MAC;
  }
  if (ops->num_port > 1) {
    if (ops->flags & ST22_TX_FLAG_USER_R_MAC) {
      memcpy(&st20_ops->tx_dst_mac[MTL_SESSION_PORT_R][0],
             &ops->tx_dst_mac[MTL_SESSION_PORT_R][0], MTL_MAC_ADDR_LEN);
      st20_ops->flags |= ST20_TX_FLAG_USER_R_MAC;
    }
  }
  if (ops->flags & ST22_TX_FLAG_USER_PACING) st20_ops->flags |= ST20_TX_FLAG_USER_PACING;
  if (ops->flags & ST22_TX_FLAG_USER_TIMESTAMP)
    st20_ops->flags |= ST20_TX_FLAG_USER_TIMESTAMP;
  if (ops->flags & ST22_TX_FLAG_ENABLE_VSYNC)
    st20_ops->flags |= ST20_TX_FLAG_ENABLE_VSYNC;
  if (ops->flags & ST22_TX_FLAG_ENABLE_RTCP) {
    st20_ops->flags |= ST20_TX_FLAG_ENABLE_RTCP;
    st20_ops->rtcp = ops->rtcp;
  }
  if (ops->flags & ST22_TX_FLAG_DISABLE_BULK)
    st20_ops->flags |= ST20_TX_FLAG_DISABLE_BULK;
  st20_ops->pacing = ops->pacing;
  if (ST22_TYPE_RTP_LEVEL == ops->type)
    st20_ops->type = ST20_TYPE_RTP_LEVEL;
  else
    st20_ops->type = ST20_TYPE_FRAME_LEVEL;
  st20_ops->width = ops->width;
  st20_ops->height = ops->height;
  st20_ops->fps = ops->fps;
  st20_ops->interlaced = ops->interlaced;
  st20_ops->fmt = ST20_FMT_YUV_422_10BIT;
  st20_ops->framebuff_cnt = ops->framebuff_cnt;
  st20_ops->payload_type = ops->payload_type;
  st20_ops->ssrc = ops->ssrc;
  st20_ops->rtp_ring_size = ops->rtp_ring_size;
  st20_ops->rtp_frame_total_pkts = ops->rtp_frame_total_pkts;
  st20_ops->rtp_pkt_size = ops->rtp_pkt_size;
  st20_ops->notify_rtp_done = ops->notify_rtp_done;
  st20_ops->notify_event = ops->notify_event;
  st20_ops->notify_frame_late = ops->notify_frame_late;
}

st22_tx_handle st22_tx_create(mtl_handle mt, struct st22_tx_ops* ops) {
  struct mtl_main_impl* impl = mt;
  struct mtl_sch_impl* sch;
  struct st22_tx_video_session_handle_impl* s_impl;
  struct st_tx_video_session_impl* s;
  int quota_mbs, socket, ret;
  struct st20_tx_ops st20_ops;
  notice("%s, start for %s\n", __func__, mt_string_safe(ops->name));

  if (impl->type != MT_HANDLE_MAIN) {
    err("%s, invalid type %d\n", __func__, impl->type);
    return NULL;
  }

  ret = tv_st22_ops_prune_down_ports(impl, ops);
  if (ret < 0) {
    err("%s, tv_st22_ops_prune_down_ports fail %d\n", __func__, ret);
    return NULL;
  }

  ret = tv_st22_ops_check(ops);
  if (ret < 0) {
    err("%s, st_tv_ops_check fail %d\n", __func__, ret);
    return NULL;
  }
  if (tv_st22_quota_mbs(impl, ops, &quota_mbs) < 0) return NULL;
  if (tv_api_socket(impl, ops->port[MTL_SESSION_PORT_P],
                    ops->flags & ST22_TX_FLAG_FORCE_NUMA, ops->socket_id, &socket) < 0)
    return NULL;

  s_impl = mt_rte_zmalloc_socket(sizeof(*s_impl), socket);
  if (!s_impl) {
    err("%s, s_impl malloc fail on socket %d\n", __func__, socket);
    return NULL;
  }
  tv_st22_to_st20_ops(ops, &st20_ops);
  s = tv_api_create(impl, quota_mbs, socket, &st20_ops, MT_ST22_HANDLE_TX_VIDEO,
                    ST22_TYPE_RTP_LEVEL == ops->type ? NULL : ops, &sch);
  if (!s) {
    mt_rte_free(s_impl);
    return NULL;
  }

  s_impl->parent = impl;
  s_impl->type = MT_ST22_HANDLE_TX_VIDEO;
  s_impl->sch = sch;
  s_impl->impl = s;
  s_impl->quota_mbs = quota_mbs;
  /* the admin takes a session by its handle, under this lock */
  rte_spinlock_lock(&sch->tx_video_mgr.mutex[s->idx]);
  s->st22_handle = s_impl;
  rte_spinlock_unlock(&sch->tx_video_mgr.mutex[s->idx]);

  rte_atomic32_inc(&impl->st22_tx_sessions_cnt);
  notice("%s(%d,%d), succ on %p\n", __func__, sch->idx, s->idx, s);
  return s_impl;
}

int st22_tx_free(st22_tx_handle handle) {
  struct st22_tx_video_session_handle_impl* s_impl = handle;
  struct mtl_main_impl* impl;
  int sch_idx, idx, ret;

  /* in a callback on its scheduler the calling tasklet may still use the session */
  if (s_impl->type == MT_ST22_HANDLE_TX_VIDEO && mt_sch_on_own_thread(s_impl->sch)) {
    warn("%s, not from a callback of its scheduler\n", __func__);
    return -EBUSY;
  }

  int _gd = mt_handle_begin_destroy(&s_impl->lc_destroying, &s_impl->type,
                                    MT_ST22_HANDLE_TX_VIDEO);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s, invalid type %d\n", __func__, s_impl->type);
    return _gd;
  }
  mt_handle_drain(&s_impl->lc_refcnt);
  tv_api_drain(s_impl->parent, s_impl->sch, s_impl->impl);

  impl = s_impl->parent;
  idx = s_impl->impl->idx;
  sch_idx = s_impl->sch->idx;
  notice("%s(%d,%d), start\n", __func__, sch_idx, idx);

  ret = tv_api_free(&s_impl->sch, s_impl->impl, s_impl->quota_mbs);
  if (ret < 0) return ret;
  mt_rte_free(s_impl);
  rte_atomic32_dec(&impl->st22_tx_sessions_cnt);
  notice("%s(%d,%d), succ\n", __func__, sch_idx, idx);
  return 0;
}

int st22_tx_update_destination(st22_tx_handle handle, struct st_tx_dest_info* dst) {
  struct st22_tx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_TX_VIDEO, -EIO);
  ret = tv_api_update_destination(s_impl->sch, s_impl->impl, dst);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

void* st22_tx_get_mbuf(st22_tx_handle handle, void** usrptr) {
  struct st22_tx_video_session_handle_impl* s_impl = handle;
  void* pkt;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_TX_VIDEO, NULL);
  pkt = tv_api_get_mbuf(s_impl->impl, usrptr);
  MT_HANDLE_RELEASE(s_impl);
  return pkt;
}

int st22_tx_put_mbuf(st22_tx_handle handle, void* mbuf, uint16_t len) {
  return st22_tx_put_mbuf_tai(handle, mbuf, len, 0);
}

int st22_tx_put_mbuf_tai(st22_tx_handle handle, void* mbuf, uint16_t len, uint64_t tai) {
  struct st22_tx_video_session_handle_impl* s_impl = handle;
  int ret;

  if (!len) {
    rte_pktmbuf_free(mbuf);
    return -EIO;
  }

  /* Acquire ref; on failure free the caller's mbuf and return -EIO. */
  if (mt_handle_acquire(&s_impl->lc_destroying, &s_impl->lc_refcnt, &s_impl->type,
                        MT_ST22_HANDLE_TX_VIDEO) < 0) {
    rte_pktmbuf_free(mbuf);
    return -EIO;
  }

  ret = tv_api_put_mbuf_tai(s_impl->impl, mbuf, len, tai);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st22_tx_get_sch_idx(st22_tx_handle handle) {
  struct st22_tx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_ST22_HANDLE_TX_VIDEO, -EINVAL);

  ret = s_impl->sch->idx;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

void* st22_tx_get_fb_addr(st22_tx_handle handle, uint16_t idx) {
  struct st22_tx_video_session_handle_impl* s_impl = handle;
  struct st_tx_video_session_impl* s;
  void* ret_addr = NULL;

  MT_HANDLE_GUARD_CLOSING(s_impl, MT_ST22_HANDLE_TX_VIDEO, NULL);

  s = s_impl->impl;

  if (idx >= s->st20_frames_cnt) {
    err("%s, invalid idx %d, should be in range [0, %d]\n", __func__, idx,
        s->st20_frames_cnt);
    goto out;
  }
  if (!s->st20_frames || !s->st20_frames[idx].addr) {
    err("%s, st22_frames not allocated\n", __func__);
    goto out;
  }

  if (tv_is_st22_frame(s)) {
    ret_addr = s->st20_frames[idx].addr + s->st22_box_hdr_length;
  } else {
    ret_addr = s->st20_frames[idx].addr;
  }
out:
  MT_HANDLE_RELEASE(s_impl);
  return ret_addr;
}
