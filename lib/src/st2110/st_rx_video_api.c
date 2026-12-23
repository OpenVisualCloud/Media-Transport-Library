/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "../datapath/mt_queue.h"
#include "../mt_handle_guard.h"
#include "../mt_log.h"
#include "../mt_stat.h"
#include "st_rx_common.h"
#include "st_rx_video_priv.h"

static int rv_session_bind(struct st_rx_video_sessions_mgr* mgr,
                           struct st_rx_video_session_impl* s, int idx) {
  s->idx = idx;
  s->parent = mgr;
  return 0;
}

static int rvs_tasklet_start(void* priv) {
  struct st_rx_video_sessions_mgr* mgr = priv;
  int idx = mgr->idx;
  struct mtl_main_impl* impl = mgr->parent;
  struct st_rx_video_session_impl* s;

  for (int sidx = 0; sidx < mgr->max_idx; sidx++) {
    s = rx_video_session_try_get(mgr, sidx);
    if (!s) continue;
    /* re-calculate the vsync */
    st_vsync_calculate(impl, &s->vsync);
    rx_video_session_put(mgr, sidx);
  }

  info("%s(%d), succ\n", __func__, idx);
  return 0;
}

static int rv_mgr_init(struct mtl_main_impl* impl, struct mtl_sch_impl* sch,
                       struct st_rx_video_sessions_mgr* mgr) {
  int idx = sch->idx;
  struct mtl_tasklet_ops ops;

  mgr->parent = impl;
  mgr->idx = idx;

  for (int i = 0; i < ST_SCH_MAX_RX_VIDEO_SESSIONS; i++) {
    rte_spinlock_init(&mgr->mutex[i]);
  }

  memset(&ops, 0x0, sizeof(ops));
  ops.priv = mgr;
  ops.name = "rvs_pkt_rx";
  ops.start = rvs_tasklet_start;
  ops.handler = rvs_tasklet_handler;

  mgr->pkt_rx_tasklet = mtl_sch_register_tasklet(sch, &ops);
  if (!mgr->pkt_rx_tasklet) {
    err("%s(%d), pkt_rx_tasklet register fail\n", __func__, idx);
    return -EIO;
  }

  info("%s(%d), succ\n", __func__, idx);
  return 0;
}

static int rv_mgr_free_session(struct st_rx_video_sessions_mgr* mgr,
                               struct st_rx_video_session_impl* s, int idx) {
  int ret = rv_detach(mgr->parent, mgr, s);
  mgr->sessions[idx] = NULL;
  mt_rte_free(s);
  return ret;
}

static int rv_mgr_uinit(struct st_rx_video_sessions_mgr* mgr) {
  int m_idx = mgr->idx;
  struct st_rx_video_session_impl* s;

  if (mgr->pkt_rx_tasklet) {
    mtl_sch_unregister_tasklet(mgr->pkt_rx_tasklet);
    mgr->pkt_rx_tasklet = NULL;
  }

  for (int i = 0; i < ST_SCH_MAX_RX_VIDEO_SESSIONS; i++) {
    s = rx_video_session_get(mgr, i);
    if (!s) continue;

    warn("%s(%d), session %d still attached\n", __func__, m_idx, i);
    rv_mgr_free_session(mgr, s, i);
    rx_video_session_put(mgr, i);
  }

  info("%s(%d), succ\n", __func__, m_idx);
  return 0;
}

static struct st_rx_video_session_impl* rv_mgr_attach(struct mtl_sch_impl* sch,
                                                      struct st20_rx_ops* ops,
                                                      struct st22_rx_ops* st22_ops) {
  struct st_rx_video_sessions_mgr* mgr = &sch->rx_video_mgr;
  int midx = mgr->idx;
  int ret;
  struct st_rx_video_session_impl* s;
  int socket = mt_sch_socket_id(sch);

  /* find one empty slot in the mgr */
  for (int i = 0; i < ST_SCH_MAX_RX_VIDEO_SESSIONS; i++) {
    if (!rx_video_session_get_empty(mgr, i)) continue;

    s = mt_rte_zmalloc_socket(sizeof(*s), socket);
    if (!s) {
      err("%s(%d), session malloc fail on %d\n", __func__, midx, i);
      rx_video_session_put(mgr, i);
      return NULL;
    }
    s->socket_id = socket;
    ret = rv_session_bind(mgr, s, i);
    if (ret < 0) {
      err("%s(%d), init fail on %d\n", __func__, midx, i);
      rx_video_session_put(mgr, i);
      mt_rte_free(s);
      return NULL;
    }
    ret = rv_attach(mgr->parent, mgr, s, ops, st22_ops);
    if (ret < 0) {
      err("%s(%d), attach fail on %d\n", __func__, midx, i);
      rx_video_session_put(mgr, i);
      mt_rte_free(s);
      return NULL;
    }

    mgr->sessions[i] = s;
    mgr->max_idx = RTE_MAX(mgr->max_idx, i + 1);
    rx_video_session_put(mgr, i);
    return s;
  }

  err("%s(%d), fail\n", __func__, midx);
  return NULL;
}

static int rv_mgr_detach(struct st_rx_video_sessions_mgr* mgr,
                         struct st_rx_video_session_impl* s) {
  int midx = mgr->idx;
  int idx = s->idx;

  s = rx_video_session_get(mgr, idx); /* get the lock */
  if (!s) {
    err("%s(%d,%d), get session fail\n", __func__, midx, idx);
    return -EIO;
  }

  int ret = rv_mgr_free_session(mgr, s, idx);

  rx_video_session_put(mgr, idx);

  return ret;
}

int rv_mgr_update(struct st_rx_video_sessions_mgr* mgr) {
  int max_idx = 0;
  struct mtl_main_impl* impl = mgr->parent;
  uint64_t sleep_us = mt_sch_default_sleep_us(impl);
  struct st_rx_video_session_impl* s;

  for (int i = 0; i < ST_SCH_MAX_RX_VIDEO_SESSIONS; i++) {
    s = mgr->sessions[i];
    if (!s) continue;
    max_idx = i + 1;
    sleep_us = RTE_MIN(s->advice_sleep_us, sleep_us);
  }
  dbg("%s(%d), sleep us %" PRIu64 ", max_idx %d\n", __func__, mgr->idx, sleep_us,
      max_idx);
  mgr->max_idx = max_idx;
  if (mgr->pkt_rx_tasklet) mt_tasklet_set_sleep(mgr->pkt_rx_tasklet, sleep_us);
  return 0;
}

static int rv_mgr_update_src(struct st_rx_video_sessions_mgr* mgr,
                             struct st_rx_video_session_impl* s,
                             struct st_rx_source_info* src) {
  int ret = -EIO, midx = mgr->idx, idx = s->idx;

  /* in a callback the scheduler may hold the lock, and the flow setup would stall it */
  if (mt_sch_on_own_thread(mt_sch_instance(mgr->parent, mgr->idx))) return -EBUSY;
  s = rx_video_session_get(mgr, idx); /* get the lock */
  if (!s) {
    err("%s(%d,%d), get session fail\n", __func__, midx, idx);
    return -EIO;
  }
  ret = rv_update_src(mgr, s, src);
  rx_video_session_put(mgr, idx);
  if (ret < 0) {
    err("%s(%d,%d), fail %d\n", __func__, midx, idx, ret);
    return ret;
  }

  return 0;
}

int st_rx_video_sessions_sch_init(struct mtl_main_impl* impl, struct mtl_sch_impl* sch) {
  int ret, idx = sch->idx;

  if (sch->rx_video_init) return 0;

  struct st_rx_video_sessions_mgr* rx_video_mgr = &sch->rx_video_mgr;

  /* create video context */
  ret = rv_mgr_init(impl, sch, rx_video_mgr);
  if (ret < 0) {
    err("%s(%d), rv_mgr_init fail %d\n", __func__, idx, ret);
    return ret;
  }

  mt_stat_register(impl, rv_sessions_stat, rx_video_mgr, "rx_video");
  sch->rx_video_init = true;
  return 0;
}

int st_rx_video_sessions_sch_uinit(struct mtl_main_impl* impl, struct mtl_sch_impl* sch) {
  if (!sch->rx_video_init) return 0;

  struct st_rx_video_sessions_mgr* rx_video_mgr = &sch->rx_video_mgr;

  mt_stat_unregister(impl, rv_sessions_stat, rx_video_mgr);
  rv_mgr_uinit(rx_video_mgr);
  sch->rx_video_init = false;

  return 0;
}

int st_rx_video_session_migrate(struct mtl_main_impl* impl,
                                struct st_rx_video_sessions_mgr* mgr,
                                struct st_rx_video_session_impl* s, int idx) {
  rv_session_bind(mgr, s, idx);
  if (s->dma_dev) rv_migrate_dma(impl, s);
  return 0;
}

/* Remove any session ports that map to a down physical port.
 * When a down port is found at index i, all further entries are shifted down
 * one slot (port[i] = port[i+1], ...) and num_port is decremented.
 * Only ops->port[] is shifted — all other per-port arrays (ip_addr, udp_port, etc.)
 * are left untouched; with the reduced num_port they are simply never indexed.
 * Returns -EIO if every port is down (caller must abort). */
static int rv_ops_prune_down_ports(struct mtl_main_impl* impl, struct st20_rx_ops* ops) {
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
      mt_memcpy(ops->ip_addr[j], ops->ip_addr[j + 1], MTL_IP_ADDR_LEN);
      mt_memcpy(ops->mcast_sip_addr[j], ops->mcast_sip_addr[j + 1], MTL_IP_ADDR_LEN);
      ops->udp_port[j] = ops->udp_port[j + 1];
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

static int rv_ops_check(struct st20_rx_ops* ops) {
  int num_ports = ops->num_port, ret;
  uint8_t* ip;
  enum st20_type type = ops->type;

  if ((num_ports > MTL_SESSION_PORT_MAX) || (num_ports <= 0)) {
    err("%s, invalid num_ports %d\n", __func__, num_ports);
    return -EINVAL;
  }

  for (int i = 0; i < num_ports; i++) {
    ip = ops->ip_addr[i];
    ret = mt_ip_addr_check(ip);
    if (ret < 0) {
      err("%s(%d), invalid ip %d.%d.%d.%d\n", __func__, i, ip[0], ip[1], ip[2], ip[3]);
      return -EINVAL;
    }
  }

  if (num_ports > 1 && !mt_is_multicast_ip(ops->ip_addr[0])) {
    if (0 == memcmp(ops->ip_addr[0], ops->ip_addr[1], MTL_IP_ADDR_LEN)) {
      err("%s, same %d.%d.%d.%d for both ip\n", __func__, ip[0], ip[1], ip[2], ip[3]);
      return -EINVAL;
    }
  }

  if (st20_is_frame_type(type)) {
    if ((ops->framebuff_cnt < 2) || (ops->framebuff_cnt > ST20_FB_MAX_COUNT)) {
      err("%s, invalid framebuff_cnt %d, should in range [2:%d]\n", __func__,
          ops->framebuff_cnt, ST20_FB_MAX_COUNT);
      return -EINVAL;
    }
    if (!ops->notify_frame_ready) {
      err("%s, pls set notify_frame_ready\n", __func__);
      return -EINVAL;
    }
    if (ops->type == ST20_TYPE_SLICE_LEVEL) {
      if (!ops->notify_slice_ready) {
        err("%s, pls set notify_slice_ready\n", __func__);
        return -EINVAL;
      }
    }
    if (ops->flags & ST20_RX_FLAG_AUTO_DETECT) {
      if (!ops->notify_detected) {
        err("%s, pls set notify_detected\n", __func__);
        return -EINVAL;
      }
    }
    if (ops->query_ext_frame) {
      if (!(ops->flags & ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME)) {
        err("%s, pls enable incomplete frame flag for query ext mode\n", __func__);
        return -EINVAL;
      }
    }
    if (ops->flags & ST20_RX_FLAG_HDR_SPLIT) {
      if (num_ports > 1) {
        /* only 1 port allowed since the pkt payload is assigned to frame directly */
        err("%s, hdr split only support 1 port, num_ports %d\n", __func__, num_ports);
        return -EINVAL;
      }
      if (ops->flags & ST20_RX_FLAG_AUTO_DETECT) {
        /* the slots are sized from the ops before any packet */
        err("%s, hdr split needs the format, no auto detect\n", __func__);
        return -EINVAL;
      }
      if (ops->flags &
          (ST20_RX_FLAG_TIMING_PARSER_STAT | ST20_RX_FLAG_TIMING_PARSER_META)) {
        /* the detector reads RTP from the header mbuf, which ends at UDP */
        err("%s, hdr split has no timing parser\n", __func__);
        return -EINVAL;
      }
    }
  }

  if (ops->uframe_size) {
    if (!ops->uframe_pg_callback) {
      err("%s, pls set uframe_pg_callback\n", __func__);
      return -EINVAL;
    }
  }

  if (type == ST20_TYPE_RTP_LEVEL) {
    if (ops->rtp_ring_size <= 0) {
      err("%s, invalid rtp_ring_size %d\n", __func__, ops->rtp_ring_size);
      return -EINVAL;
    }
    if (!ops->notify_rtp_ready) {
      err("%s, pls set notify_rtp_ready\n", __func__);
      return -EINVAL;
    }
  }

  if (type == ST20_TYPE_SLICE_LEVEL) {
    if (!(ops->flags & ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME)) {
      err("%s, pls enable ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME for silce mode\n",
          __func__);
      return -EINVAL;
    }
  }

  /* Zero means disable the payload_type check */
  if (!st_is_valid_payload_type(ops->payload_type)) {
    err("%s, invalid payload_type %d\n", __func__, ops->payload_type);
    return -EINVAL;
  }

  return 0;
}

static int rv_st22_ops_prune_down_ports(struct mtl_main_impl* impl,
                                        struct st22_rx_ops* ops) {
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
      mt_memcpy(ops->ip_addr[j], ops->ip_addr[j + 1], MTL_IP_ADDR_LEN);
      mt_memcpy(ops->mcast_sip_addr[j], ops->mcast_sip_addr[j + 1], MTL_IP_ADDR_LEN);
      ops->udp_port[j] = ops->udp_port[j + 1];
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

static int rv_st22_ops_check(struct st22_rx_ops* ops) {
  int num_ports = ops->num_port, ret;
  uint8_t* ip;

  if ((num_ports > MTL_SESSION_PORT_MAX) || (num_ports <= 0)) {
    err("%s, invalid num_ports %d\n", __func__, num_ports);
    return -EINVAL;
  }

  for (int i = 0; i < num_ports; i++) {
    ip = ops->ip_addr[i];
    ret = mt_ip_addr_check(ip);
    if (ret < 0) {
      err("%s(%d), invalid ip %d.%d.%d.%d\n", __func__, i, ip[0], ip[1], ip[2], ip[3]);
      return -EINVAL;
    }
  }

  if (num_ports > 1 && !mt_is_multicast_ip(ops->ip_addr[0])) {
    if (0 == memcmp(ops->ip_addr[0], ops->ip_addr[1], MTL_IP_ADDR_LEN)) {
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
    if (!ops->notify_frame_ready) {
      err("%s, pls set notify_frame_ready\n", __func__);
      return -EINVAL;
    }
  }

  if (ops->type == ST22_TYPE_RTP_LEVEL) {
    if (ops->rtp_ring_size <= 0) {
      err("%s, invalid rtp_ring_size %d\n", __func__, ops->rtp_ring_size);
      return -EINVAL;
    }
    if (!ops->notify_rtp_ready) {
      err("%s, pls set notify_rtp_ready\n", __func__);
      return -EINVAL;
    }
  }

  /* Zero means disable the payload_type check */
  if (!st_is_valid_payload_type(ops->payload_type)) {
    err("%s, invalid payload_type %d\n", __func__, ops->payload_type);
    return -EINVAL;
  }

  return 0;
}

/* every port has a ring of 512 to 1024 and an L3 that holds a 1024 one */
static bool rv_ops_rx_ring_dense(struct mtl_main_impl* impl, struct st20_rx_ops* ops) {
  for (int i = 0; i < ops->num_port; i++) {
    enum mtl_port port = mt_port_by_name(impl, ops->port[i]);
    if (port >= MTL_PORT_MAX) return false;
    uint16_t nb_rx_desc = mt_if_nb_rx_desc(impl, port);
    if (!mt_if_rx_l3_fit(impl, port) ||
        mt_if_rx_l3_desc(impl, port) < ST_QUOTA_RX1080P_NO_DMA_FRAME_DESC_MAX ||
        nb_rx_desc < ST_QUOTA_RX1080P_NO_DMA_FRAME_DESC_MIN ||
        nb_rx_desc > ST_QUOTA_RX1080P_NO_DMA_FRAME_DESC_MAX)
      return false;
  }
  return true;
}

static int rv_quota_mbs_wo_dma(struct mtl_main_impl* impl, struct st20_rx_ops* ops,
                               int quota_mbs) {
  int per_sch = ST_QUOTA_RX1080P_NO_DMA_PER_SCH;

  if (ST20_TYPE_FRAME_LEVEL == ops->type && rv_ops_rx_ring_dense(impl, ops))
    per_sch = ST_QUOTA_RX1080P_NO_DMA_FRAME_PER_SCH;
  return quota_mbs * ST_QUOTA_TX1080P_PER_SCH / per_sch;
}

static int rv_api_update_source(struct mtl_sch_impl* sch,
                                struct st_rx_video_session_impl* s,
                                struct st_rx_source_info* src) {
  int idx = s->idx;
  int ret;

  ret = st_rx_source_info_check(src, s->ops.num_port);
  if (ret < 0) return ret;

  ret = rv_mgr_update_src(&sch->rx_video_mgr, s, src);
  if (ret == -EBUSY) {
    warn("%s(%d), not from a callback of its scheduler\n", __func__, idx);
    return ret;
  }
  if (ret < 0) {
    err("%s(%d), online update fail %d\n", __func__, idx, ret);
    return ret;
  }

  info("%s, succ on session %d\n", __func__, idx);
  return 0;
}

/* detaches the session and gives its quota back to the scheduler; returns the error of
 * the detach, the session is gone also then */
static int rv_api_free(struct mtl_sch_impl* sch, struct st_rx_video_session_impl* s,
                       int quota_mbs) {
  int sch_idx = sch->idx, idx = s->idx;
  int ret, detach_ret;

  mt_pthread_mutex_lock(&sch->rx_video_mgr_mutex);
  detach_ret = rv_mgr_detach(&sch->rx_video_mgr, s);
  mt_pthread_mutex_unlock(&sch->rx_video_mgr_mutex);
  if (detach_ret < 0)
    err("%s(%d,%d), st_rx_video_sessions_mgr_detach fail\n", __func__, sch_idx, idx);

  ret = mt_sch_put(sch, quota_mbs);
  if (ret < 0) err("%s(%d,%d), mt_sch_put fail\n", __func__, sch_idx, idx);

  /* update mgr status */
  mt_pthread_mutex_lock(&sch->rx_video_mgr_mutex);
  rv_mgr_update(&sch->rx_video_mgr);
  mt_pthread_mutex_unlock(&sch->rx_video_mgr_mutex);
  return detach_ret;
}

static int rv_api_put_framebuff(struct st_rx_video_session_impl* s, void* framebuff) {
  for (int i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* st20_frame = &s->st20_frames[i];

    /* slotted hdr split can give two frames one address, take one that is out */
    if (st20_frame->addr == framebuff && rte_atomic32_read(&st20_frame->refcnt) > 0) {
      dbg("%s(%d), put frame at %d\n", __func__, s->idx, i);
      return rv_frames_put(s, st20_frame);
    }
  }

  err("%s(%d), invalid frame %p\n", __func__, s->idx, framebuff);
  return -EIO;
}

/* the next packet of the rtp ring, NULL when it is empty */
static void* rv_api_get_mbuf(struct st_rx_video_session_impl* s, void** usrptr,
                             uint16_t* len) {
  struct rte_ring* rtps_ring = s->rtps_ring;
  struct rte_mbuf* pkt = NULL;
  int idx = s->idx;

  if (!rtps_ring) {
    err("%s(%d), rtp ring is not created\n", __func__, idx);
    return NULL;
  }
  if (rte_ring_sc_dequeue(rtps_ring, (void**)&pkt) < 0) {
    dbg("%s(%d), rtp ring is empty\n", __func__, idx);
    return NULL;
  }

  size_t hdr_len = sizeof(struct rte_ether_hdr) + sizeof(struct rte_ipv4_hdr) +
                   sizeof(struct rte_udp_hdr);
  *len = pkt->data_len - hdr_len;
  *usrptr = rte_pktmbuf_mtod_offset(pkt, void*, hdr_len);
  return pkt;
}

static void rv_api_get_queue_meta(struct st_rx_video_session_impl* s,
                                  struct st_queue_meta* meta) {
  memset(meta, 0x0, sizeof(*meta));
  meta->num_port = RTE_MIN(s->ops.num_port, MTL_SESSION_PORT_MAX);
  for (uint8_t i = 0; i < meta->num_port; i++) {
    meta->queue_id[i] = rv_queue_id(s, i);
  }
}

/* its scheduler thread holds the lock in the session's callbacks: try it only there */
static int rv_stats_lock(struct st_rx_video_sessions_mgr* mgr, int idx) {
  if (!mt_sch_on_own_thread(mt_sch_instance(mgr->parent, mgr->idx))) {
    rte_spinlock_lock(&mgr->mutex[idx]);
    return 0;
  }
  return rte_spinlock_trylock(&mgr->mutex[idx]) ? 0 : -EBUSY;
}

/* gets a scheduler with the quota and attaches the session to it */
static struct st_rx_video_session_impl* rv_api_create(
    struct mtl_main_impl* impl, struct st20_rx_ops* ops, struct st22_rx_ops* st22_ops,
    mt_sch_mask_t sch_mask, int socket, int quota_mbs, struct mtl_sch_impl** sch_out) {
  struct mtl_sch_impl* sch;
  struct st_rx_video_session_impl* s;
  int ret;

  enum mt_sch_type type =
      mt_user_rxv_separate_sch(impl) ? MT_SCH_TYPE_RX_VIDEO_ONLY : MT_SCH_TYPE_DEFAULT;
  sch = mt_sch_get_by_socket(impl, quota_mbs, type, sch_mask, socket);
  if (!sch) {
    err("%s, get sch fail\n", __func__);
    return NULL;
  }

  mt_pthread_mutex_lock(&sch->rx_video_mgr_mutex);
  ret = st_rx_video_sessions_sch_init(impl, sch);
  mt_pthread_mutex_unlock(&sch->rx_video_mgr_mutex);
  if (ret < 0) {
    err("%s, st_rx_video_init fail %d\n", __func__, ret);
    mt_sch_put(sch, quota_mbs);
    return NULL;
  }

  mt_pthread_mutex_lock(&sch->rx_video_mgr_mutex);
  s = rv_mgr_attach(sch, ops, st22_ops);
  mt_pthread_mutex_unlock(&sch->rx_video_mgr_mutex);
  if (!s) {
    err("%s(%d), rv_mgr_attach fail\n", __func__, sch->idx);
    mt_sch_put(sch, quota_mbs);
    return NULL;
  }

  *sch_out = sch;
  return s;
}

/* the st20 ops of an st22 session, which runs as an st20 session */
static void rv_st22_to_st20_ops(struct st22_rx_ops* ops, struct st20_rx_ops* st20_ops) {
  memset(st20_ops, 0, sizeof(*st20_ops));
  st20_ops->name = ops->name;
  st20_ops->priv = ops->priv;
  st20_ops->num_port = ops->num_port;
  for (int i = 0; i < ops->num_port; i++) {
    memcpy(st20_ops->ip_addr[i], ops->ip_addr[i], MTL_IP_ADDR_LEN);
    memcpy(st20_ops->mcast_sip_addr[i], ops->mcast_sip_addr[i], MTL_IP_ADDR_LEN);
    snprintf(st20_ops->port[i], MTL_PORT_MAX_LEN, "%s", ops->port[i]);
    st20_ops->udp_port[i] = ops->udp_port[i];
  }
  if (ops->flags & ST22_RX_FLAG_DATA_PATH_ONLY)
    st20_ops->flags |= ST20_RX_FLAG_DATA_PATH_ONLY;
  if (ops->flags & ST22_RX_FLAG_ENABLE_VSYNC)
    st20_ops->flags |= ST20_RX_FLAG_ENABLE_VSYNC;
  if (ops->flags & ST22_RX_FLAG_RECEIVE_INCOMPLETE_FRAME)
    st20_ops->flags |= ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  if (ops->flags & ST22_RX_FLAG_ENABLE_RTCP) {
    st20_ops->flags |= ST20_RX_FLAG_ENABLE_RTCP;
    st20_ops->rtcp = ops->rtcp;
  }
  if (ops->flags & ST22_RX_FLAG_SIMULATE_PKT_LOSS)
    st20_ops->flags |= ST20_RX_FLAG_SIMULATE_PKT_LOSS;
  st20_ops->pacing = ops->pacing;
  if (ops->type == ST22_TYPE_RTP_LEVEL)
    st20_ops->type = ST20_TYPE_RTP_LEVEL;
  else
    st20_ops->type = ST20_TYPE_FRAME_LEVEL;
  st20_ops->width = ops->width;
  st20_ops->height = ops->height;
  st20_ops->fps = ops->fps;
  st20_ops->interlaced = ops->interlaced;
  st20_ops->fmt = ST20_FMT_YUV_422_10BIT;
  st20_ops->payload_type = ops->payload_type;
  st20_ops->ssrc = ops->ssrc;
  st20_ops->rtp_ring_size = ops->rtp_ring_size;
  st20_ops->notify_rtp_ready = ops->notify_rtp_ready;
  st20_ops->framebuff_cnt = ops->framebuff_cnt;
  st20_ops->notify_event = ops->notify_event;
}

st20_rx_handle st20_rx_create_with_mask(struct mtl_main_impl* impl,
                                        struct st20_rx_ops* ops, mt_sch_mask_t sch_mask) {
  struct mtl_sch_impl* sch;
  struct st_rx_video_session_handle_impl* s_impl;
  struct st_rx_video_session_impl* s;
  int quota_mbs, ret, quota_mbs_wo_dma = 0;
  uint64_t bps;

  if (impl->type != MT_HANDLE_MAIN) {
    err("%s, invalid type %d\n", __func__, impl->type);
    return NULL;
  }

  ret = rv_ops_prune_down_ports(impl, ops);
  if (ret < 0) {
    err("%s, rv_ops_prune_down_ports fail %d\n", __func__, ret);
    return NULL;
  }

  ret = rv_ops_check(ops);
  if (ret < 0) {
    err("%s, st_rv_ops_check fail %d\n", __func__, ret);
    return NULL;
  }

  if (ops->flags & ST20_RX_FLAG_AUTO_DETECT) {
    ret = st20_get_bandwidth_bps(1920, 1080, ops->fmt, ST_FPS_P59_94, false, &bps);
  } else {
    ret = st20_get_bandwidth_bps((int)ops->width, (int)ops->height, ops->fmt, ops->fps,
                                 ops->interlaced, &bps);
  }
  if (ret < 0) {
    err("%s, st20_get_bandwidth_bps fail\n", __func__);
    return NULL;
  }

  quota_mbs = (int)(bps / (uint64_t)(1000 * 1000));
  quota_mbs *= ops->num_port;
  if (!mt_user_quota_active(impl)) {
    if (ST20_TYPE_RTP_LEVEL == ops->type) {
      quota_mbs = quota_mbs * ST_QUOTA_TX1080P_PER_SCH / ST_QUOTA_RX1080P_RTP_PER_SCH;
    } else {
      quota_mbs_wo_dma = rv_quota_mbs_wo_dma(impl, ops, quota_mbs);
      quota_mbs = quota_mbs * ST_QUOTA_TX1080P_PER_SCH / ST_QUOTA_RX1080P_PER_SCH;
    }
  }

  enum mtl_port port = mt_port_by_name(impl, ops->port[MTL_SESSION_PORT_P]);
  if (port >= MTL_PORT_MAX) return NULL;
  int socket = mt_socket_id(impl, port);

  if (ops->flags & ST20_RX_FLAG_FORCE_NUMA) {
    socket = ops->socket_id;
    info("%s, ST20_RX_FLAG_FORCE_NUMA to socket %d\n", __func__, socket);
  }

  s_impl = mt_rte_zmalloc_socket(sizeof(*s_impl), socket);
  if (!s_impl) {
    err("%s, s_impl malloc fail on socket %d\n", __func__, socket);
    return NULL;
  }

  s = rv_api_create(impl, ops, NULL, sch_mask, socket, quota_mbs, &sch);
  if (!s) {
    mt_rte_free(s_impl);
    return NULL;
  }

  if (!mt_user_quota_active(impl) && st20_is_frame_type(ops->type) && !s->dma_dev) {
    int extra_quota_mbs = quota_mbs_wo_dma - quota_mbs;
    ret = mt_sch_top_up_quota(sch, quota_mbs, extra_quota_mbs);
    if (ret >= 0) quota_mbs += extra_quota_mbs;
  }

  /* update mgr status */
  mt_pthread_mutex_lock(&sch->rx_video_mgr_mutex);
  rv_mgr_update(&sch->rx_video_mgr);
  mt_pthread_mutex_unlock(&sch->rx_video_mgr_mutex);

  s_impl->parent = impl;
  s_impl->type = MT_HANDLE_RX_VIDEO;
  s_impl->sch = sch;
  s_impl->impl = s;
  s_impl->quota_mbs = quota_mbs;
  /* the admin takes a session by its handle, under this lock */
  rte_spinlock_lock(&sch->rx_video_mgr.mutex[s->idx]);
  s->st20_handle = s_impl;
  rte_spinlock_unlock(&sch->rx_video_mgr.mutex[s->idx]);

  rte_atomic32_inc(&impl->st20_rx_sessions_cnt);
  info("%s, succ on sch %d session %d\n", __func__, sch->idx, s->idx);
  return s_impl;
}

st20_rx_handle st20_rx_create(mtl_handle mt, struct st20_rx_ops* ops) {
  return st20_rx_create_with_mask(mt, ops, MT_SCH_MASK_ALL);
}

int st20_rx_update_source(st20_rx_handle handle, struct st_rx_source_info* src) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EIO);
  ret = rv_api_update_source(s_impl->sch, s_impl->impl, src);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_rx_get_sch_idx(st20_rx_handle handle) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EINVAL);

  ret = s_impl->sch->idx;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_rx_pcapng_dump(st20_rx_handle handle, uint32_t max_dump_packets, bool sync,
                        struct st_pcap_dump_meta* meta) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  struct st_rx_video_session_impl* s = s_impl->impl;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EINVAL);

  ret = rv_start_pcap_dump(s, max_dump_packets, sync, meta);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_rx_get_session_stats(st20_rx_handle handle, struct st20_rx_user_stats* stats) {
  struct st_rx_video_session_handle_impl* s_impl = handle;

  if (!handle || !stats) {
    err("%s, invalid handle %p or stats %p\n", __func__, handle, stats);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EINVAL);
  struct st_rx_video_session_impl* s = s_impl->impl;
  struct st_rx_video_sessions_mgr* mgr = s->parent;
  int idx = s->idx;
  int ret = rv_stats_lock(mgr, idx);

  if (!ret) {
    memcpy(stats, &s->port_user_stats, sizeof(*stats));
    rx_video_session_put(mgr, idx);
  }
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_rx_reset_session_stats(st20_rx_handle handle) {
  struct st_rx_video_session_handle_impl* s_impl = handle;

  if (!handle) {
    err("%s, invalid handle %p\n", __func__, handle);
    return -EINVAL;
  }

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EINVAL);
  struct st_rx_video_session_impl* s = s_impl->impl;
  struct st_rx_video_sessions_mgr* mgr = s->parent;
  int idx = s->idx;
  int ret = rv_stats_lock(mgr, idx);

  if (!ret) {
    memset(&s->port_user_stats, 0, sizeof(s->port_user_stats));
    memset(&s->stat_snapshot, 0, sizeof(s->stat_snapshot));
    rte_atomic32_set(&s->stat_frames_received, 0);
    rx_video_session_put(mgr, idx);
  }
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_rx_put_framebuff(st20_rx_handle handle, void* framebuff) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EIO);
  ret = rv_api_put_framebuff(s_impl->impl, framebuff);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_rx_sync_framebuff(st20_rx_handle handle, void* framebuff) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  struct st_rx_video_hdr_split_info* hs;
  int ret = 0;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EIO);

  hs = &s_impl->impl->hdr_split_info;
  if (hs->gpu_scatter) {
    size_t offset = (uint8_t*)framebuff - (uint8_t*)hs->slots->frames;
    size_t frame = offset / hs->slots->frame_stride;

    if ((offset % hs->slots->frame_stride) ||
        (frame >= (size_t)s_impl->impl->st20_frames_cnt)) {
      err("%s(%d), invalid frame %p\n", __func__, s_impl->impl->idx, framebuff);
      ret = -EINVAL;
    } else {
      ret = mt_gpu_scatter_run(hs->gpu_scatter, frame);
    }
  }

  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

size_t st20_rx_get_framebuffer_size(st20_rx_handle handle) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  struct st_rx_video_session_impl* s;
  size_t ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, 0);

  s = s_impl->impl;
  ret = s->st20_fb_size;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_rx_get_framebuffer_count(st20_rx_handle handle) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  struct st_rx_video_session_impl* s;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EINVAL);

  s = s_impl->impl;
  ret = s->st20_frames_cnt;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

void* st20_rx_get_mbuf(st20_rx_handle handle, void** usrptr, uint16_t* len) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  void* pkt;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, NULL);
  pkt = rv_api_get_mbuf(s_impl->impl, usrptr, len);
  MT_HANDLE_RELEASE(s_impl);
  return pkt;
}

void st20_rx_put_mbuf(st20_rx_handle handle, void* mbuf) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  struct rte_mbuf* pkt = (struct rte_mbuf*)mbuf;

  if (pkt) rte_pktmbuf_free(pkt);

  MT_HANDLE_GUARD_VOID(s_impl, MT_HANDLE_RX_VIDEO);
  MT_HANDLE_RELEASE(s_impl);
}

bool st20_rx_dma_enabled(st20_rx_handle handle) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  struct st_rx_video_session_impl* s;
  bool ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EIO);

  s = s_impl->impl;
  ret = s->dma_dev ? true : false;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st20_rx_get_queue_meta(st20_rx_handle handle, struct st_queue_meta* meta) {
  struct st_rx_video_session_handle_impl* s_impl = handle;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EIO);
  rv_api_get_queue_meta(s_impl->impl, meta);
  MT_HANDLE_RELEASE(s_impl);
  return 0;
}

int st20_rx_timing_parser_critical(st20_rx_handle handle, struct st20_rx_tp_pass* pass) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EIO);

  struct st_rx_video_session_impl* s = s_impl->impl;
  int idx = s->idx;
  if (!s->enable_timing_parser) {
    err("%s(%d), timing parser control not enabled\n", __func__, idx);
    ret = -EIO;
    goto out;
  }
  if (!s->tp) {
    err("%s(%d), timing parser info not init\n", __func__, idx);
    ret = -EBUSY;
    goto out;
  }

  mt_memcpy(pass, &s->tp->pass, sizeof(*pass));
  ret = 0;
out:
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int rv_st20_free(st20_rx_handle handle) {
  struct st_rx_video_session_handle_impl* s_impl = handle;

  int _gd =
      mt_handle_begin_destroy(&s_impl->lc_destroying, &s_impl->type, MT_HANDLE_RX_VIDEO);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s, invalid type %d\n", __func__, s_impl->type);
    return _gd;
  }
  mt_handle_drain(&s_impl->lc_refcnt);

  struct mtl_main_impl* impl = s_impl->parent;
  struct mtl_sch_impl* sch = s_impl->sch;
  int sch_idx = sch->idx, idx = s_impl->impl->idx;

  notice("%s(%d,%d), start\n", __func__, sch_idx, idx);
  int ret = rv_api_free(sch, s_impl->impl, s_impl->quota_mbs);
  mt_rte_free(s_impl);
  rte_atomic32_dec(&impl->st20_rx_sessions_cnt);
  notice("%s, succ on sch %d session %d\n", __func__, sch_idx, idx);
  /* -EADDRINUSE: a hdr split rx queue still holds the frames, ext frames must stay */
  return ret;
}

int st20_rx_free(st20_rx_handle handle) {
  struct st_rx_video_session_handle_impl* s_impl = handle;

  /* its scheduler thread may be in a callback of this session, under its lock */
  if (s_impl->type == MT_HANDLE_RX_VIDEO && mt_sch_on_own_thread(s_impl->sch)) {
    warn("%s, not from a callback of its scheduler\n", __func__);
    return -EBUSY;
  }
  return rv_st20_free(handle);
}

st22_rx_handle st22_rx_create(mtl_handle mt, struct st22_rx_ops* ops) {
  struct mtl_main_impl* impl = mt;
  struct mtl_sch_impl* sch;
  struct st22_rx_video_session_handle_impl* s_impl;
  struct st_rx_video_session_impl* s;
  int quota_mbs, ret;
  uint64_t bps;
  struct st20_rx_ops st20_ops;

  if (impl->type != MT_HANDLE_MAIN) {
    err("%s, invalid type %d\n", __func__, impl->type);
    return NULL;
  }

  ret = rv_st22_ops_prune_down_ports(impl, ops);
  if (ret < 0) {
    err("%s, rv_st22_ops_prune_down_ports fail %d\n", __func__, ret);
    return NULL;
  }

  ret = rv_st22_ops_check(ops);
  if (ret < 0) {
    err("%s, st_rv_ops_check fail %d\n", __func__, ret);
    return NULL;
  }

  if (ST22_TYPE_RTP_LEVEL == ops->type) {
    ret = st20_get_bandwidth_bps((int)ops->width, (int)ops->height,
                                 ST20_FMT_YUV_422_10BIT, ops->fps, false, &bps);
    if (ret < 0) {
      err("%s, get_bandwidth_bps fail\n", __func__);
      return NULL;
    }
    bps /= 4; /* default compress ratio 1/4 */
    quota_mbs = (int)(bps / (uint64_t)(1000 * 1000));
    quota_mbs *= ops->num_port;
    quota_mbs *= 2; /* double quota for RTP path */
  } else {
    ret = st22_frame_bandwidth_bps(ops->framebuff_max_size, ops->fps, &bps);
    if (ret < 0) {
      err("%s, frame_bandwidth_bps fail\n", __func__);
      return NULL;
    }
    quota_mbs = (int)(bps / (uint64_t)(1000 * 1000));
    quota_mbs *= ops->num_port;
  }

  enum mtl_port port = mt_port_by_name(impl, ops->port[MTL_SESSION_PORT_P]);
  if (port >= MTL_PORT_MAX) return NULL;
  int socket = mt_socket_id(impl, port);

  if (ops->flags & ST22_RX_FLAG_FORCE_NUMA) {
    socket = ops->socket_id;
    info("%s, ST22_RX_FLAG_FORCE_NUMA to socket %d\n", __func__, socket);
  }

  s_impl = mt_rte_zmalloc_socket(sizeof(*s_impl), socket);
  if (!s_impl) {
    err("%s, s_impl malloc fail on socket %d\n", __func__, socket);
    return NULL;
  }

  rv_st22_to_st20_ops(ops, &st20_ops);
  s = rv_api_create(impl, &st20_ops, ops, MT_SCH_MASK_ALL, socket, quota_mbs, &sch);
  if (!s) {
    mt_rte_free(s_impl);
    return NULL;
  }

  s_impl->parent = impl;
  s_impl->type = MT_ST22_HANDLE_RX_VIDEO;
  s_impl->sch = sch;
  s_impl->impl = s;
  s_impl->quota_mbs = quota_mbs;
  /* the admin takes a session by its handle, under this lock */
  rte_spinlock_lock(&sch->rx_video_mgr.mutex[s->idx]);
  s->st22_handle = s_impl;
  rte_spinlock_unlock(&sch->rx_video_mgr.mutex[s->idx]);

  rte_atomic32_inc(&impl->st22_rx_sessions_cnt);
  info("%s, succ on sch %d session %d\n", __func__, sch->idx, s->idx);
  return s_impl;
}

int st22_rx_update_source(st22_rx_handle handle, struct st_rx_source_info* src) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_RX_VIDEO, -EIO);
  ret = rv_api_update_source(s_impl->sch, s_impl->impl, src);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st22_rx_get_sch_idx(st22_rx_handle handle) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_RX_VIDEO, -EINVAL);

  ret = s_impl->sch->idx;
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

int st22_rx_pcapng_dump(st22_rx_handle handle, uint32_t max_dump_packets, bool sync,
                        struct st_pcap_dump_meta* meta) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;
  struct st_rx_video_session_impl* s = s_impl->impl;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_RX_VIDEO, -EINVAL);

  ret = rv_start_pcap_dump(s, max_dump_packets, sync, meta);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

void* st22_rx_get_mbuf(st22_rx_handle handle, void** usrptr, uint16_t* len) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;
  void* pkt;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_RX_VIDEO, NULL);
  pkt = rv_api_get_mbuf(s_impl->impl, usrptr, len);
  MT_HANDLE_RELEASE(s_impl);
  return pkt;
}

void st22_rx_put_mbuf(st22_rx_handle handle, void* mbuf) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;
  struct rte_mbuf* pkt = (struct rte_mbuf*)mbuf;

  if (pkt) rte_pktmbuf_free(pkt);

  MT_HANDLE_GUARD_VOID(s_impl, MT_ST22_HANDLE_RX_VIDEO);
  MT_HANDLE_RELEASE(s_impl);
}

int st22_rx_put_framebuff(st22_rx_handle handle, void* framebuff) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_RX_VIDEO, -EIO);
  ret = rv_api_put_framebuff(s_impl->impl, framebuff);
  MT_HANDLE_RELEASE(s_impl);
  return ret;
}

void* st22_rx_get_fb_addr(st22_rx_handle handle, uint16_t idx) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;
  struct st_rx_video_session_impl* s;
  void* ret_addr = NULL;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_RX_VIDEO, NULL);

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
out:
  MT_HANDLE_RELEASE(s_impl);
  return ret_addr;
}

int st22_rx_get_queue_meta(st22_rx_handle handle, struct st_queue_meta* meta) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;

  MT_HANDLE_GUARD(s_impl, MT_ST22_HANDLE_RX_VIDEO, -EIO);
  rv_api_get_queue_meta(s_impl->impl, meta);
  MT_HANDLE_RELEASE(s_impl);
  return 0;
}

int rv_st22_free(st22_rx_handle handle) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;

  int _gd = mt_handle_begin_destroy(&s_impl->lc_destroying, &s_impl->type,
                                    MT_ST22_HANDLE_RX_VIDEO);
  if (_gd < 0) {
    if (_gd == -EIO) err("%s, invalid type %d\n", __func__, s_impl->type);
    return _gd;
  }
  mt_handle_drain(&s_impl->lc_refcnt);

  struct mtl_main_impl* impl = s_impl->parent;
  struct mtl_sch_impl* sch = s_impl->sch;
  int sch_idx = sch->idx, idx = s_impl->impl->idx;

  rv_api_free(sch, s_impl->impl, s_impl->quota_mbs);
  mt_rte_free(s_impl);
  rte_atomic32_dec(&impl->st22_rx_sessions_cnt);
  info("%s, succ on sch %d session %d\n", __func__, sch_idx, idx);
  return 0;
}

int st22_rx_free(st22_rx_handle handle) {
  struct st22_rx_video_session_handle_impl* s_impl = handle;

  /* its scheduler thread may be in a callback of this session, under its lock */
  if (s_impl->type == MT_ST22_HANDLE_RX_VIDEO && mt_sch_on_own_thread(s_impl->sch)) {
    warn("%s, not from a callback of its scheduler\n", __func__);
    return -EBUSY;
  }
  return rv_st22_free(handle);
}
