/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st_tx_video_priv.h"

/* the frame's buffer: none for an ext frame, else one that st22 starts with its boxes */
static int tv_frame_alloc_buffer(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s,
                                 struct st_frame_trans* frame_info) {
  struct st22_tx_video_info* st22_info = s->st22_info;
  int idx = s->idx;

  if (s->ops.flags & ST20_TX_FLAG_EXT_FRAME) {
    frame_info->iova = 0;
    frame_info->addr = NULL;
    frame_info->flags = ST_FT_FLAG_EXT;
    info("%s(%d), use external framebuffer, skip allocation\n", __func__, idx);
    return 0;
  }
  void* frame = mt_rte_zmalloc_socket(s->st20_fb_size, s->socket_id);
  if (!frame) {
    err("%s(%d), rte_malloc %" PRIu64 " fail at %d\n", __func__, idx, s->st20_fb_size,
        frame_info->idx);
    return -ENOMEM;
  }
  if (st22_info && s->st22_box_hdr_length) { /* copy boxes */
    /* Validate bounds to prevent buffer overrun */
    size_t max_copy_len = RTE_MIN(s->st22_box_hdr_length, sizeof(st22_info->st22_boxes));
    max_copy_len = RTE_MIN(max_copy_len, s->st20_fb_size);
    if (max_copy_len != s->st22_box_hdr_length) {
      warn("%s(%d), st22_box_hdr_length %u exceeds bounds, clamping to %zu\n", __func__,
           idx, s->st22_box_hdr_length, max_copy_len);
    }
    mt_memcpy(frame, &st22_info->st22_boxes, max_copy_len);
  }
  frame_info->iova = rte_mem_virt2iova(frame);
  frame_info->addr = frame;
  frame_info->flags = ST_FT_FLAG_RTE_MALLOC;
  if (impl->iova_mode == RTE_IOVA_PA && !s->tx_no_chain)
    st_frame_trans_init_page_table(frame_info, s->st20_fb_size, s->socket_id, s->idx);
  return 0;
}

/* the frame's shared infos, buffer and user meta buffer */
static int tv_frame_alloc(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                          struct st_frame_trans* frame_info) {
  int ret;

  for (int j = 0; j < (int)RTE_DIM(frame_info->sh_info); j++) {
    frame_info->sh_info[j].free_cb = tv_frame_free_cb;
    frame_info->sh_info[j].fcb_opaque = frame_info;
    rte_mbuf_ext_refcnt_set(&frame_info->sh_info[j], 0);
  }
  frame_info->sh_cur = &frame_info->sh_info[0];

  ret = tv_frame_alloc_buffer(impl, s, frame_info);
  if (ret < 0) return ret;
  frame_info->priv = s;

  frame_info->user_meta_buffer_size =
      impl->pkt_udp_suggest_max_size - sizeof(struct st20_rfc4175_rtp_hdr);
  frame_info->user_meta =
      mt_rte_zmalloc_socket(frame_info->user_meta_buffer_size, s->socket_id);
  if (!frame_info->user_meta) {
    err("%s(%d), user_meta malloc %" PRIu64 " fail at %d\n", __func__, s->idx,
        frame_info->user_meta_buffer_size, frame_info->idx);
    return -ENOMEM;
  }
  return 0;
}

static int tv_frames_alloc(struct mtl_main_impl* impl,
                           struct st_tx_video_session_impl* s) {
  int idx = s->idx;
  int ret;

  s->st20_frames =
      mt_rte_zmalloc_socket(sizeof(*s->st20_frames) * s->st20_frames_cnt, s->socket_id);
  if (!s->st20_frames) {
    err("%s(%d), st20_frames malloc fail\n", __func__, idx);
    return -ENOMEM;
  }

  for (int i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame_info = &s->st20_frames[i];
    rte_atomic32_set(&frame_info->refcnt, 0);
    frame_info->idx = i;
  }

  for (int i = 0; i < s->st20_frames_cnt; i++) {
    ret = tv_frame_alloc(impl, s, &s->st20_frames[i]);
    if (ret < 0) return ret;
  }

  dbg("%s(%d), succ\n", __func__, idx);
  return 0;
}

static int tv_frames_free(struct st_tx_video_session_impl* s) {
  if (s->st20_frames) {
    struct st_frame_trans* frame;
    bool held = false;
    for (int i = 0; i < s->st20_frames_cnt; i++) {
      frame = &s->st20_frames[i];
      for (int j = 0; j < ST_FT_SH_INFO_MAX; j++) {
        if (!rte_mbuf_ext_refcnt_read(&frame->sh_info[j])) continue;
        frame->sh_info[j].free_cb = tv_frame_retired_free_cb;
        held = true;
      }
      st_frame_trans_uinit(frame, NULL);
    }

    /* a dead TX queue frees its mbufs at the port stop: their sh_info must stay */
    if (held)
      warn("%s(%d), TX queues hold mbufs of the frames, the sh_info stay\n", __func__,
           s->idx);
    else
      mt_rte_free(s->st20_frames);
    s->st20_frames = NULL;
    s->st20_frames_cnt = 0; /* mark frames unavailable after free */
  }

  dbg("%s(%d), succ\n", __func__, s->idx);
  return 0;
}

/* a sh_info slot of frame that no mbuf counts on, other than sh_cur; NULL if none */
static struct rte_mbuf_ext_shared_info* tv_frame_find_free_sh_info(
    struct st_frame_trans* frame) {
  for (int i = 0; i < ST_FT_SH_INFO_MAX; i++) {
    struct rte_mbuf_ext_shared_info* sh = &frame->sh_info[i];
    if (sh != frame->sh_cur && !rte_mbuf_ext_refcnt_read(sh)) return sh;
  }
  return NULL;
}

/* chain mbufs that a ring keeps count on the retired sh_cur: their late free does not
 * count on the next use of the frame */
static void tv_frame_sh_retire(struct st_frame_trans* frame,
                               struct rte_mbuf_ext_shared_info* next) {
  frame->sh_cur->free_cb = tv_frame_retired_free_cb;
  next->free_cb = tv_frame_free_cb;
  frame->link_stale_sh &= ~(1u << (next - frame->sh_info));
  frame->sh_cur = next;
}

/* drops the link pins of mask on sh_info slot, with no free callback */
static void tv_frame_drop_slot_pins(struct st_frame_trans* frame, int slot,
                                    uint8_t mask) {
  uint8_t drop = frame->sh_pins[slot] & mask;
  if (!drop) return;
  frame->sh_pins[slot] &= ~drop;
  rte_mbuf_ext_refcnt_update(&frame->sh_info[slot], (int16_t)(-__builtin_popcount(drop)));
}

/* a frame the builder stops: no callback, the caller hands it back */
static void tv_frames_build_drop(struct st_tx_video_session_impl* s) {
  if (s->st20_frame_stat != ST21_TX_STAT_SENDING_PKTS || s->tx_no_chain ||
      !s->st20_frames)
    return;
  rte_mbuf_ext_refcnt_update(s->st20_frames[s->st20_frame_idx].sh_cur, -1);
}

static int tv_init_st22_boxes(struct st_tx_video_session_impl* s) {
  struct st22_tx_video_info* st22_info = s->st22_info;
  struct st22_jpvs* jpvs = &st22_info->st22_boxes.jpvs;
  uint32_t lbox = sizeof(*jpvs);
  jpvs->lbox = htonl(lbox);
  jpvs->tbox[0] = 'j';
  jpvs->tbox[1] = 'p';
  jpvs->tbox[2] = 'v';
  jpvs->tbox[3] = 's';

  struct st22_jpvi* jpvi = &jpvs->jpvi;
  lbox = sizeof(*jpvi);
  jpvi->lbox = htonl(lbox);
  jpvi->tbox[0] = 'j';
  jpvi->tbox[1] = 'p';
  jpvi->tbox[2] = 'v';
  jpvi->tbox[3] = 'i';
  uint32_t brat_m =
      8 * s->st22_codestream_size * s->fps_tm.mul / s->fps_tm.den / 1024 / 1024;
  jpvi->brat = htonl(brat_m);
  const uint32_t den = s->fps_tm.den == 1001 ? 2 : 1;
  const uint32_t num = s->fps_tm.den == 1001 ? s->fps_tm.mul / 1000 : s->fps_tm.mul;
  uint32_t frat = (s->ops.interlaced << 30) | ((den & 0x3f) << 24) |
                  ((num >> s->ops.interlaced) & 0xffff);
  jpvi->frat = htonl(frat);
  /* hardcode to 10bit ycbcr 422 */
  uint16_t schar = (0x1 << 15) | ((10 - 1) << 4);
  jpvi->schar = htons(schar);
  /* zero now */
  jpvi->tcod = htonl(0x0);

  struct st22_jxpl* jxpl = &jpvs->jxpl;
  lbox = sizeof(*jxpl);
  jxpl->lbox = htonl(lbox);
  jxpl->tbox[0] = 'j';
  jxpl->tbox[1] = 'x';
  jxpl->tbox[2] = 'p';
  jxpl->tbox[3] = 'l';
  /* Main 422.10 */
  jxpl->ppih = htons(0x3540);
  /* 4k-1 full */
  jxpl->plev = htons(0x2080);

  struct st22_colr* colr = &st22_info->st22_boxes.colr;
  lbox = sizeof(*colr);
  colr->lbox = htonl(lbox);
  colr->tbox[0] = 'c';
  colr->tbox[1] = 'o';
  colr->tbox[2] = 'l';
  colr->tbox[3] = 'r';
  colr->meth = 0x05; /* must 5 */
  /*  ITU-R BT.709-6 */
  colr->methdat[1] = 0x01;
  colr->methdat[3] = 0x01;
  colr->methdat[5] = 0x01;
  colr->methdat[6] = 0x80;

  return 0;
}

/* the eth header of a port to dip: the destination MAC the user sets or ARP finds, and
 * the port's own */
static int tv_init_eth_hdr(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                           enum mtl_session_port s_port, uint8_t* dip,
                           struct rte_ether_hdr* eth) {
  int idx = s->idx;
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  struct st20_tx_ops* ops = &s->ops;
  struct rte_ether_addr* d_addr = mt_eth_d_addr(eth);
  int ret;

  if ((s_port == MTL_SESSION_PORT_P) && (ops->flags & ST20_TX_FLAG_USER_P_MAC)) {
    mt_memcpy(d_addr->addr_bytes, &ops->tx_dst_mac[s_port][0], RTE_ETHER_ADDR_LEN);
    info("%s, USER_P_TX_MAC\n", __func__);
  } else if ((s_port == MTL_SESSION_PORT_R) && (ops->flags & ST20_TX_FLAG_USER_R_MAC)) {
    mt_memcpy(d_addr->addr_bytes, &ops->tx_dst_mac[s_port][0], RTE_ETHER_ADDR_LEN);
    info("%s, USER_R_TX_MAC\n", __func__);
  } else {
    ret = mt_dst_ip_mac(impl, dip, d_addr, port, impl->arp_timeout_ms);
    if (ret < 0) {
      err("%s(%d), get mac fail %d for %d.%d.%d.%d\n", __func__, idx, ret, dip[0], dip[1],
          dip[2], dip[3]);
      return ret;
    }
  }

  ret = mt_macaddr_get(impl, port, mt_eth_s_addr(eth));
  if (ret < 0) {
    err("%s(%d), macaddr get fail %d for port %d\n", __func__, idx, ret, s_port);
    return ret;
  }
  eth->ether_type = htons(RTE_ETHER_TYPE_IPV4);
  return 0;
}

static void tv_init_ipv4_udp_hdr(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s,
                                 enum mtl_session_port s_port) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  struct st_rfc4175_video_hdr* hdr = &s->s_hdr[s_port];
  struct rte_ipv4_hdr* ipv4 = &hdr->ipv4;
  struct rte_udp_hdr* udp = &hdr->udp;

  memset(ipv4, 0x0, sizeof(*ipv4));
  ipv4->version_ihl = (4 << 4) | (sizeof(struct rte_ipv4_hdr) / 4);
  ipv4->time_to_live = 64;
  ipv4->type_of_service = 0;
  ipv4->packet_id = 0; /* always 0 when DONT_FRAGMENT set */
  ipv4->fragment_offset = MT_IP_DONT_FRAGMENT_FLAG;
  ipv4->next_proto_id = IPPROTO_UDP;
  mt_memcpy(&ipv4->src_addr, mt_sip_addr(impl, port), MTL_IP_ADDR_LEN);
  mt_memcpy(&ipv4->dst_addr, s->ops.dip_addr[s_port], MTL_IP_ADDR_LEN);

  udp->src_port = htons(s->st20_src_port[s_port]);
  udp->dst_port = htons(s->st20_dst_port[s_port]);
  udp->dgram_cksum = 0;
}

/* the rfc4175 rtp header, and the rfc9134 one an st22 frame session copies its base to;
 * returns the ssrc */
static uint32_t tv_init_rtp_hdr(struct st_tx_video_session_impl* s,
                                enum mtl_session_port s_port) {
  struct st20_rfc4175_rtp_hdr* rtp = &s->s_hdr[s_port].rtp;
  struct st20_tx_ops* ops = &s->ops;

  memset(rtp, 0x0, sizeof(*rtp));
  rtp->base.csrc_count = 0;
  rtp->base.extension = 0;
  rtp->base.padding = 0;
  rtp->base.version = ST_RVRTP_VERSION_2;
  rtp->base.marker = 0;
  rtp->base.payload_type =
      ops->payload_type ? ops->payload_type : ST_RVRTP_PAYLOAD_TYPE_RAW_VIDEO;
  uint32_t ssrc = ops->ssrc ? ops->ssrc : (uint32_t)s->idx + 0x123450;
  rtp->base.ssrc = htonl(ssrc);
  rtp->row_length = htons(s->st20_pkt_len);
  rtp->row_number = 0;
  rtp->row_offset = 0;

  if (tv_is_st22_frame(s)) {
    struct st22_rfc9134_rtp_hdr* st22_hdr = &s->st22_info->rtp_hdr[s_port];
    /* copy base */
    mt_memcpy(&st22_hdr->base, &rtp->base, sizeof(st22_hdr->base));
    st22_hdr->trans_order = 1; /* packets sent sequentially */
    st22_hdr->kmode = 0;       /* codestream packetization mode */
    st22_hdr->f_counter_hi = 0;
    st22_hdr->f_counter_lo = 0;
  }
  return ssrc;
}

/* the port's header template, which each pkt copies, after its eth header */
static void tv_init_hdr_ip(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                           enum mtl_session_port s_port) {
  int idx = s->idx;
  uint8_t* dip = s->ops.dip_addr[s_port];
  struct rte_ether_addr* d_addr = mt_eth_d_addr(&s->s_hdr[s_port].eth);

  tv_init_ipv4_udp_hdr(impl, s, s_port);
  uint32_t ssrc = tv_init_rtp_hdr(s, s_port);

  info("%s(%d,%d), ip %u.%u.%u.%u port %u:%u\n", __func__, idx, s_port, dip[0], dip[1],
       dip[2], dip[3], s->st20_src_port[s_port], s->st20_dst_port[s_port]);
  info("%s(%d), mac: %02hhx:%02hhx:%02hhx:%02hhx:%02hhx:%02hhx, ssrc %u\n", __func__, idx,
       d_addr->addr_bytes[0], d_addr->addr_bytes[1], d_addr->addr_bytes[2],
       d_addr->addr_bytes[3], d_addr->addr_bytes[4], d_addr->addr_bytes[5], ssrc);
}

/* the port's header template, which each pkt copies */
static int tv_init_hdr(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                       enum mtl_session_port s_port) {
  int ret =
      tv_init_eth_hdr(impl, s, s_port, s->ops.dip_addr[s_port], &s->s_hdr[s_port].eth);
  if (ret < 0) return ret;
  tv_init_hdr_ip(impl, s, s_port);
  return 0;
}

static int tv_uinit_rtcp(struct st_tx_video_session_impl* s) {
  for (int i = 0; i < s->ops.num_port; i++) {
    if (s->rtcp_tx[i]) {
      mt_rtcp_tx_free(s->rtcp_tx[i]);
      s->rtcp_tx[i] = NULL;
    }
    if (s->rtcp_q[i]) {
      mt_rxq_put(s->rtcp_q[i]);
      s->rtcp_q[i] = NULL;
    }
  }

  return 0;
}

/* the retransmit ring mt_rtcp_tx_create() keeps: never smaller than the TX queue */
static uint16_t tv_rtcp_buffer_size(struct mtl_main_impl* impl,
                                    struct st_tx_video_session_impl* s,
                                    enum mtl_port port) {
  uint16_t size =
      s->ops.rtcp.buffer_size ? s->ops.rtcp.buffer_size : ST_TX_VIDEO_RTCP_RING_SIZE;
  return RTE_MAX(size, mt_if_nb_tx_desc(impl, port));
}

static int tv_init_rtcp(struct mtl_main_impl* impl, struct st_tx_video_sessions_mgr* mgr,
                        struct st_tx_video_session_impl* s) {
  int idx = s->idx;
  int mgr_idx = mgr->idx;
  struct st20_tx_ops* ops = &s->ops;
  int num_port = ops->num_port;
  struct mt_rxq_flow flow;

  for (int i = 0; i < num_port; i++) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
    struct mt_rtcp_tx_ops rtcp_ops;
    memset(&rtcp_ops, 0, sizeof(rtcp_ops));
    rtcp_ops.port = port;
    char name[MT_RTCP_MAX_NAME_LEN];
    snprintf(name, sizeof(name), ST_TX_VIDEO_PREFIX "M%dS%dP%d", mgr_idx, idx, i);
    rtcp_ops.name = name;
    struct mt_udp_hdr hdr;
    mt_memcpy(&hdr, &s->s_hdr[i], sizeof(hdr));
    hdr.udp.dst_port++;
    rtcp_ops.udp_hdr = &hdr;
    if (!ops->rtcp.buffer_size) ops->rtcp.buffer_size = ST_TX_VIDEO_RTCP_RING_SIZE;
    rtcp_ops.buffer_size = ops->rtcp.buffer_size;
    /* the ring mt_rtcp_tx_create() keeps, which it would raise with a warning */
    if (mt_if_tx_deep(impl, port))
      rtcp_ops.buffer_size = tv_rtcp_buffer_size(impl, s, port);
    if (tv_is_st22_frame(s))
      rtcp_ops.payload_format = MT_RTP_PAYLOAD_FORMAT_RFC9134;
    else
      rtcp_ops.payload_format = MT_RTP_PAYLOAD_FORMAT_RFC4175;
    s->rtcp_tx[i] = mt_rtcp_tx_create(impl, &rtcp_ops);
    if (!s->rtcp_tx[i]) {
      err("%s(%d,%d), mt_rtcp_tx_create fail on port %d\n", __func__, mgr_idx, idx, i);
      return -EIO;
    }
    /* create flow to receive rtcp nack */
    memset(&flow, 0, sizeof(flow));
    flow.flags = MT_RXQ_FLOW_F_NO_IP | MT_RXQ_FLOW_F_FORCE_CNI;
    flow.dst_port = s->st20_dst_port[i] + 1;
    s->rtcp_q[i] = mt_rxq_get(impl, port, &flow);
    if (!s->rtcp_q[i]) {
      err("%s(%d,%d), mt_rxq_get fail on port %d\n", __func__, mgr_idx, idx, i);
      return -EIO;
    }
  }

  return 0;
}

/* Retiring an unflushed TX queue protects against wedged dedicated rings, but
 * must not poison a shared TX queue, permanently burn IGC's sole LaunchTime TSN
 * queue 0, or retire a queue whose private header pools are empty while the link
 * is down. */
static bool tv_uinit_should_mark_fatal(struct st_tx_video_session_impl* s, int i) {
  struct mtl_main_impl* impl = s->impl;
  bool link_down = true;
  if (impl) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
    if (mt_user_shared_txq(impl, port)) return false;
    if (s->pacing_way[i] == ST21_TX_PACING_WAY_TSN &&
        mt_if(impl, port)->drv_info.drv_type == MT_DRV_IGC)
      return false;
    link_down = mt_dev_link_down(impl, port);
  }
  if (link_down && !s->tx_mono_pool && !s->mbuf_mempool_reuse_rx[i] &&
      s->mbuf_mempool_hdr[i] && !rte_mempool_in_use_count(s->mbuf_mempool_hdr[i]) &&
      !(s->tx_link_stale_pool[i] && rte_mempool_in_use_count(s->tx_link_stale_pool[i])))
    return false;
  return true;
}

static int tv_uinit_hw(struct st_tx_video_session_impl* s) {
  int num_port = s->ops.num_port;

  for (int i = 0; i < num_port; i++) {
    if (s->ring[i]) {
      mt_ring_dequeue_clean(s->ring[i]);
      rte_ring_free(s->ring[i]);
      s->ring[i] = NULL;
    }

    if (s->queue[i]) {
      struct rte_mbuf* pad = s->pad[i][ST20_PKT_TYPE_NORMAL];
      /* flush all the pkts in the tx ring desc; mask a ring that did not drain */
      if (pad && mt_txq_flush(s->queue[i], pad) < 0 && tv_uinit_should_mark_fatal(s, i))
        mt_txq_fatal_error(s->queue[i]);
      mt_txq_put(s->queue[i]);
      s->queue[i] = NULL;
    }

    for (int j = 0; j < ST20_PKT_TYPE_MAX; j++) {
      if (s->pad[i][j]) {
        rte_pktmbuf_free(s->pad[i][j]);
        s->pad[i][j] = NULL;
      }
    }
    tv_uinit_trim_pads(s, i);
  }

  return 0;
}

/* the port's TX queue at the frame's rate, with launch time for TSN */
static int tv_init_queue(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                         int i) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
  struct mt_txq_flow flow;

  memset(&flow, 0, sizeof(flow));
  flow.bytes_per_sec = tv_rl_bps(s);
  mt_pacing_train_bps_result_search(impl, port, flow.bytes_per_sec, &flow.bytes_per_sec);
  mt_memcpy(&flow.dip_addr, &s->ops.dip_addr[i], MTL_IP_ADDR_LEN);
  flow.dst_port = s->ops.udp_port[i];
  if (ST21_TX_PACING_WAY_TSN == s->pacing_way[i]) flow.flags |= MT_TXQ_FLOW_F_LAUNCH_TIME;
  flow.gso_sz = s->st20_pkt_size - sizeof(struct mt_udp_hdr);
  s->queue[i] = mt_txq_get(impl, port, &flow);
  return s->queue[i] ? 0 : -EIO;
}

/* the ring the builder hands the port's bulks to its transmitter in */
static int tv_init_ring(struct st_tx_video_sessions_mgr* mgr,
                        struct st_tx_video_session_impl* s, int i) {
  int mgr_idx = mgr->idx, idx = s->idx;
  unsigned int flags = RING_F_SP_ENQ | RING_F_SC_DEQ; /* single-producer and consumer */
  unsigned int count = s->ring_count;
  char ring_name[32];

  snprintf(ring_name, 32, "%sM%dS%dP%d", ST_TX_VIDEO_PREFIX, mgr_idx, idx, i);
  s->ring[i] = rte_ring_create(ring_name, count, s->socket_id, flags);
  if (!s->ring[i]) {
    err("%s(%d,%d), rte_ring_create fail for port %d\n", __func__, mgr_idx, idx, i);
    return -ENOMEM;
  }
  info("%s(%d,%d), port(l:%d,p:%d), queue %d, count %u\n", __func__, mgr_idx, idx, i,
       mt_port_logic2phy(s->port_maps, i), mt_txq_queue_id(s->queue[i]), count);
  return 0;
}

/* AF_XDP zero copy: the port's header pool is its rx queue's */
static void tv_init_reuse_rx(struct mtl_main_impl* impl,
                             struct st_tx_video_sessions_mgr* mgr,
                             struct st_tx_video_session_impl* s, int i) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
  int mgr_idx = mgr->idx, idx = s->idx;

  if (!mt_pmd_is_dpdk_af_xdp(impl, port) || !s->mbuf_mempool_reuse_rx[i]) return;
  if (s->mbuf_mempool_hdr[i]) {
    err("%s(%d,%d), fail to reuse rx, has mempool_hdr for port %d\n", __func__, mgr_idx,
        idx, i);
    return;
  }
  if (mt_user_rx_mono_pool(impl))
    s->mbuf_mempool_hdr[i] = mt_sys_rx_mempool(impl, port);
  else
    s->mbuf_mempool_hdr[i] =
        mt_if(impl, port)->rx_queues[mt_txq_queue_id(s->queue[i])].mbuf_pool;
  info("%s(%d,%d), reuse rx mempool(%p) for port %d\n", __func__, mgr_idx, idx,
       s->mbuf_mempool_hdr[i], i);
}

/* a pad of each pkt type the frame has, which the transmitter and the training send */
static int tv_init_pads(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                        int i, enum mtl_port port, struct rte_mempool* pool) {
  for (int j = 0; j < ST20_PKT_TYPE_MAX; j++) {
    if (!s->st20_pkt_info[j].number) continue;
    info("%s(%d), type %d number %u size %u\n", __func__, s->idx, j,
         s->st20_pkt_info[j].number, s->st20_pkt_info[j].size);
    s->pad[i][j] =
        mt_build_pad(impl, pool, port, RTE_ETHER_TYPE_IPV4, s->st20_pkt_info[j].size);
    if (!s->pad[i][j]) return -ENOMEM;
  }
  return 0;
}

/* the queue, ring, pads and trim pads of port i */
static int tv_init_port_hw(struct mtl_main_impl* impl,
                           struct st_tx_video_sessions_mgr* mgr,
                           struct st_tx_video_session_impl* s, int i) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
  /* the flush pad never comes from an AF_XDP zero copy pool */
  struct rte_mempool* pad_mempool = mt_sys_tx_mempool(impl, port);
  int ret;

  ret = tv_init_queue(impl, s, i);
  if (ret < 0) return ret;
  ret = tv_init_ring(mgr, s, i);
  if (ret < 0) return ret;
  tv_init_reuse_rx(impl, mgr, s, i);
  ret = tv_init_pads(impl, s, i, port, pad_mempool);
  if (ret < 0) return ret;
  return tv_init_trim_pads(impl, s, i, port, pad_mempool);
}

static int tv_init_hw(struct mtl_main_impl* impl, struct st_tx_video_sessions_mgr* mgr,
                      struct st_tx_video_session_impl* s) {
  for (int i = 0; i < s->ops.num_port; i++) {
    int ret = tv_init_port_hw(impl, mgr, s, i);
    if (ret < 0) return ret;
  }
  return 0;
}

static int tv_mempool_free_owned(struct rte_mempool** pool) {
  if (!*pool) return 0;
  if (rte_mempool_in_use_count(*pool)) {
    warn("%s, still has mbuf in mempool %s\n", __func__, (*pool)->name);
    return -EBUSY;
  }

  mt_mempool_free(*pool);
  *pool = NULL;
  return 0;
}

/* takes out into idle the parked pools whose mbufs are all back, parked min_ns ago or
 * more: an app call that read one is done. Returns how many. */
int tv_mempool_unpark(struct st_tx_video_session_impl* s, uint64_t min_ns,
                      struct rte_mempool** idle) {
  uint64_t now = mt_get_tsc(s->impl);
  int n = 0;

  for (int i = 0; i < ST_TX_VIDEO_PARKED_MEMPOOLS; i++) {
    struct rte_mempool* pool = s->mbuf_mempool_parked[i];
    if (!pool || now < s->mbuf_mempool_parked_tsc[i] ||
        now - s->mbuf_mempool_parked_tsc[i] < min_ns || rte_mempool_in_use_count(pool))
      continue;
    idle[n++] = pool;
    s->mbuf_mempool_parked[i] = NULL;
    for (int p = 0; p < MTL_SESSION_PORT_MAX; p++) {
      if (s->tx_link_stale_pool[p] != pool) continue;
      s->tx_link_stale_pool[p] = NULL;
      if (s->tx_link_stale & (1 << p)) s->tx_link_live |= 1 << p;
    }
  }
  return n;
}

/* frees the pools tv_mempool_unpark() takes out; -EBUSY while one stays parked */
static int tv_mempool_reap(struct st_tx_video_session_impl* s, uint64_t min_ns) {
  struct rte_mempool* idle[ST_TX_VIDEO_PARKED_MEMPOOLS];
  int n = tv_mempool_unpark(s, min_ns, idle);

  for (int i = 0; i < n; i++) mt_mempool_free(idle[i]);
  for (int i = 0; i < ST_TX_VIDEO_PARKED_MEMPOOLS; i++)
    if (s->mbuf_mempool_parked[i]) return -EBUSY;
  return 0;
}

static int tv_mempool_free(struct st_tx_video_session_impl* s) {
  int ret = 0;

  if (tv_mempool_reap(s, 0) < 0) {
    warn("%s(%d), a parked mempool still in use\n", __func__, s->idx);
    ret = -EBUSY;
  }

  if (s->mbuf_mempool_chain && !s->tx_mono_pool) {
    if (tv_mempool_free_owned(&s->mbuf_mempool_chain) < 0) ret = -EBUSY;
  } else {
    s->mbuf_mempool_chain = NULL;
  }
  if (s->mbuf_mempool_copy_chain && !s->tx_mono_pool) {
    if (tv_mempool_free_owned(&s->mbuf_mempool_copy_chain) < 0) ret = -EBUSY;
  } else {
    s->mbuf_mempool_copy_chain = NULL;
  }

  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    if (s->mbuf_mempool_hdr[i]) {
      if (!s->mbuf_mempool_reuse_rx[i] && !s->tx_mono_pool) {
        if (tv_mempool_free_owned(&s->mbuf_mempool_hdr[i]) < 0) ret = -EBUSY;
      } else {
        s->mbuf_mempool_hdr[i] = NULL;
      }
    }
  }

  return ret;
}

static bool tv_has_chain_buf(struct st_tx_video_session_impl* s) {
  struct st20_tx_ops* ops = &s->ops;
  int num_ports = ops->num_port;

  for (int port = 0; port < num_ports; port++) {
    if (!s->eth_has_chain[port]) return false;
  }

  /* all ports capable chain */
  return true;
}

/* dedicated queues, no RTCP ring, and frames of rs pkts or more, whose 2 * rs descriptors
 * free the batch the frame before ended in */
static bool tv_tx_reclaims(struct mtl_main_impl* impl,
                           struct st_tx_video_session_impl* s) {
  if (!st20_is_frame_type(s->ops.type) || (s->ops.flags & ST20_TX_FLAG_ENABLE_RTCP))
    return false;
  for (int i = 0; i < s->ops.num_port; i++) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
    uint16_t rs_thresh = mt_if_tx_reclaim_rs_thresh(impl, port);
    if (!rs_thresh || s->st20_total_pkts < rs_thresh || mt_user_shared_txq(impl, port))
      return false;
  }
  return true;
}

/* the queue's sent pkts, 2 descriptors each, or the larger RTCP ring, and the builder
 * ring's unsent ones: at least two swap buffers past them */
static bool tv_deep_port_capable_chain(struct mtl_main_impl* impl,
                                       struct st_tx_video_session_impl* s,
                                       enum mtl_port s_port) {
  int max_buffer_nb = mt_if_nb_tx_desc(impl, s_port) / 2;

  if (s->ops.flags & ST20_TX_FLAG_ENABLE_RTCP)
    max_buffer_nb = RTE_MAX(max_buffer_nb, tv_rtcp_buffer_size(impl, s, s_port));
  max_buffer_nb += (int)s->ring_count;
  if ((s->st20_total_pkts * (s->st20_frames_cnt - 1)) < max_buffer_nb) {
    info("%s(%d), copy mode, %d pkts held on s_port %d, st20_total_pkts %d\n", __func__,
         s->idx, max_buffer_nb, s_port, s->st20_total_pkts);
    return false;
  }
  return true;
}

static bool tv_pkts_capable_chain(struct mtl_main_impl* impl,
                                  struct st_tx_video_session_impl* s) {
  struct st20_tx_ops* ops = &s->ops;
  int num_ports = ops->num_port;

  /* true for rtp type */
  if (!st20_is_frame_type(ops->type)) return true;

  for (int port = 0; port < num_ports; port++) {
    enum mtl_port s_port = mt_port_logic2phy(s->port_maps, port);
    if (mt_if_tx_deep(impl, s_port)) {
      if (!tv_deep_port_capable_chain(impl, s, s_port)) return false;
      continue;
    }
    uint16_t max_buffer_nb = mt_if_nb_tx_desc(impl, s_port);
    // max_buffer_nb += s->ring_count;
    /* at least two swap buffer */
    if ((s->st20_total_pkts * (s->st20_frames_cnt - 1)) < max_buffer_nb) {
      warn("%s(%d), max_buffer_nb %u on s_port %d too large, st20_total_pkts %d\n",
           __func__, s->idx, max_buffer_nb, s_port, s->st20_total_pkts);
      return false;
    }
  }

  /* all ports capable chain */
  return true;
}

/* zero copy unless disabled or any port can't chain; a reclaiming session gets a frame
 * once the earlier ones are back, so any 2 buffers do */
static void tv_init_tx_chain(struct mtl_main_impl* impl,
                             struct st_tx_video_session_impl* s) {
  s->reclaim.enabled = tv_tx_reclaims(impl, s);
  s->tx_no_chain = mt_user_tx_no_chain(impl) || !tv_has_chain_buf(s) ||
                   !(s->reclaim.enabled || tv_pkts_capable_chain(impl, s));
  if (s->tx_no_chain) s->reclaim.enabled = false;
}

/* a recycled direct mbuf may not be written (PA cross-page copy, mono pool headers) or
 * resent (RTCP); ice, iavf, igc free a dedicated queue's mbufs only after DD, in order */
static bool tv_tx_direct_chain(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s) {
  if (s->tx_no_chain || !st20_is_frame_type(s->ops.type) || s->tx_mono_pool) return false;
  if ((s->ops.flags & ST20_TX_FLAG_ENABLE_RTCP) || impl->iova_mode == RTE_IOVA_PA)
    return false;
  for (int i = 0; i < s->ops.num_port; i++) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
    enum mt_driver_type drv = mt_if(impl, port)->drv_info.drv_type;
    if (drv != MT_DRV_ICE && drv != MT_DRV_IAVF && drv != MT_DRV_IGC) return false;
    if (mt_user_shared_txq(impl, port)) return false;
  }
  return true;
}

/* mbufs a pool needs for session port i: a descriptor each and the builder ring; deep,
 * what the session holds and the ring share. The RTCP and RTP rings come on top. */
static unsigned int tv_mempool_n(struct mtl_main_impl* impl,
                                 struct st_tx_video_session_impl* s, int i) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
  bool deep = mt_if_tx_deep(impl, port);
  unsigned int n = mt_if_nb_tx_desc(impl, port) + s->ring_count;

  if (deep) {
    unsigned int trs_bulks = s->pacing_way[i] == ST21_TX_PACING_WAY_RL ? 2 : 1;
    unsigned int held = s->ring_count + trs_bulks * s->bulk +
                        mt_if_tx_pool_ring_share(impl, port, s->tx_no_chain ? 1 : 2, 1);
    /* a migrated session leaves mbufs in the cache of a second lcore */
    n = mt_user_tx_video_migrate(impl) ? RTE_MAX(n, held + MT_MBUF_CACHE_SLACK) : held;
  }
  if (s->ops.flags & ST20_TX_FLAG_ENABLE_RTCP)
    n += deep ? tv_rtcp_buffer_size(impl, s, port) : s->ops.rtcp.buffer_size;
  if (tv_is_rtp(s)) n += s->ops.rtp_ring_size;
  return n;
}

/* a padded frame copies the chain of each pkt across a line end: one a line the held
 * pkts of chain_n span and one more a frame they touch, plus the copy pool's own slack */
static unsigned int tv_copy_mempool_n(struct st_tx_video_session_impl* s,
                                      unsigned int chain_n) {
  uint64_t held = chain_n - MT_MBUF_CACHE_SLACK;

  return held * s->st20_pkt_len / s->st20_bytes_in_line + held / s->st20_total_pkts + 2 +
         MT_MBUF_CACHE_SLACK;
}

struct tv_mempools {
  struct rte_mempool* hdr[MTL_SESSION_PORT_MAX];
  struct rte_mempool* chain;
  struct rte_mempool* copy_chain;
};

/* the data room of a header mbuf and of a payload (chain) mbuf */
static void tv_mempool_rooms(struct mtl_main_impl* impl,
                             struct st_tx_video_session_impl* s, uint16_t* hdr_room,
                             uint16_t* chain_room) {
  *hdr_room = 0;
  *chain_room = 0;
  if (s->tx_no_chain) {
    /* do not use mbuf chain, use same mbuf for hdr+payload */
    *hdr_room = s->st20_pkt_size;
  } else if (tv_is_st22_frame(s)) {
    /* attach extbuf used, only placeholder mbuf */
    *hdr_room = sizeof(struct st22_rfc9134_video_hdr);
  } else if (tv_is_rtp(s)) {
    *hdr_room = sizeof(struct mt_udp_hdr);
    *chain_room = s->rtp_pkt_max_size;
  } else { /* frame level */
    *hdr_room = sizeof(struct st_rfc4175_video_hdr);
    if (s->ops.packing != ST20_PACKING_GPM_SL)
      *hdr_room += sizeof(struct st20_rfc4175_extra_rtp_hdr);
    /* attach extbuf used, only placeholder mbuf; copy for cross page pkts */
    if (impl->iova_mode == RTE_IOVA_PA) *chain_room = s->st20_pkt_len;
  }
}

/* each port's header pool: none when it reuses the rx pool, the mono pool, the previous
 * one unless renew, else a new one */
static int tv_mempool_hdr_init(struct mtl_main_impl* impl,
                               struct st_tx_video_sessions_mgr* mgr,
                               struct st_tx_video_session_impl* s, bool renew,
                               uint16_t hdr_room, struct tv_mempools* p) {
  int idx = s->idx;

  for (int i = 0; i < s->ops.num_port; i++) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
    if (s->mbuf_mempool_reuse_rx[i]) {
      p->hdr[i] = NULL; /* reuse rx mempool for zero copy */
    } else if (s->tx_mono_pool) {
      p->hdr[i] = mt_sys_tx_mempool(impl, port);
      info("%s(%d), use tx mono hdr mempool(%p) for port %d\n", __func__, idx, p->hdr[i],
           i);
    } else {
      unsigned int n = tv_mempool_n(impl, s, i);
      if (s->mbuf_mempool_hdr[i] && !renew) {
        warn("%s(%d), use previous hdr mempool for port %d\n", __func__, idx, i);
        p->hdr[i] = s->mbuf_mempool_hdr[i];
      } else {
        char pool_name[32];
        snprintf(pool_name, 32, "%sM%dS%dP%d_HDR_%d", ST_TX_VIDEO_PREFIX, mgr->idx, idx,
                 i, s->recovery_idx);
        p->hdr[i] = mt_mempool_create_by_socket(impl, pool_name, n, MT_MBUF_CACHE_SIZE,
                                                sizeof(struct mt_muf_priv_data), hdr_room,
                                                s->socket_id);
        if (!p->hdr[i]) return -ENOMEM;
      }
    }
  }
  return 0;
}

/* the payload pool on the P port, which the redundant pkt shares, so with a deep port it
 * is sized for the port that keeps more; and the copy pool of padded lines */
static int tv_mempool_chain_init(struct mtl_main_impl* impl,
                                 struct st_tx_video_sessions_mgr* mgr,
                                 struct st_tx_video_session_impl* s, uint16_t chain_room,
                                 struct tv_mempools* p) {
  int num_port = s->ops.num_port, idx = s->idx;
  bool deep = mt_tx_deep_session(impl, s->port_maps, num_port);
  enum mtl_port port = mt_port_logic2phy(s->port_maps, MTL_SESSION_PORT_P);
  unsigned int n = tv_mempool_n(impl, s, MTL_SESSION_PORT_P);
  char pool_name[32];

  for (int i = 1; deep && i < num_port; i++) n = RTE_MAX(n, tv_mempool_n(impl, s, i));
  if (s->tx_mono_pool) {
    p->chain = mt_sys_tx_mempool(impl, port);
    info("%s(%d), use tx mono chain mempool(%p)\n", __func__, idx, p->chain);
    return 0;
  }
  snprintf(pool_name, 32, "%sM%dS%d_CHAIN_%d", ST_TX_VIDEO_PREFIX, mgr->idx, idx,
           s->recovery_idx);
  p->chain = mt_mempool_create_by_socket(impl, pool_name, n, MT_MBUF_CACHE_SIZE, 0,
                                         chain_room, s->socket_id);
  if (!p->chain) return -ENOMEM;

  /* has copy (not attach extbuf) and chain mbuf, create a special mempool */
  if (s->st20_linesize <= (size_t)s->st20_bytes_in_line ||
      s->ops.packing == ST20_PACKING_GPM_SL)
    return 0;
  if (deep)
    n = tv_copy_mempool_n(s, n);
  else
    n /= s->st20_total_pkts / s->st20_pkt_info[ST20_PKT_TYPE_EXTRA].number;
  snprintf(pool_name, 32, "%sM%dS%d_COPY_%d", ST_TX_VIDEO_PREFIX, mgr->idx, idx,
           s->recovery_idx);
  p->copy_chain = mt_mempool_create_by_socket(impl, pool_name, n, MT_MBUF_CACHE_SIZE, 0,
                                              s->st20_pkt_len, s->socket_id);
  if (!p->copy_chain) return -ENOMEM;
  return 0;
}

/* frees the pools a failed init made, none the session owns */
static void tv_mempool_init_fail(struct st_tx_video_session_impl* s,
                                 struct tv_mempools* p) {
  if (s->tx_mono_pool) return;
  for (int i = 0; i < s->ops.num_port; i++)
    if (p->hdr[i] && p->hdr[i] != s->mbuf_mempool_hdr[i]) mt_mempool_free(p->hdr[i]);
  if (p->chain) mt_mempool_free(p->chain);
  if (p->copy_chain) mt_mempool_free(p->copy_chain);
}

/* renew: new pools in place of the ones the session owns, which stay on a failure */
static int tv_mempool_init(struct mtl_main_impl* impl,
                           struct st_tx_video_sessions_mgr* mgr,
                           struct st_tx_video_session_impl* s, bool renew) {
  uint16_t hdr_room, chain_room;
  struct tv_mempools p = {0};

  tv_mempool_rooms(impl, s, &hdr_room, &chain_room);
  if (tv_mempool_hdr_init(impl, mgr, s, renew, hdr_room, &p) < 0 ||
      (!s->tx_no_chain && tv_mempool_chain_init(impl, mgr, s, chain_room, &p) < 0)) {
    tv_mempool_init_fail(s, &p);
    return -ENOMEM;
  }

  /* the app thread's st20_tx_get_mbuf() reads them */
  for (int i = 0; i < s->ops.num_port; i++)
    __atomic_store_n(&s->mbuf_mempool_hdr[i], p.hdr[i], __ATOMIC_RELEASE);
  if (!s->tx_no_chain) {
    __atomic_store_n(&s->mbuf_mempool_chain, p.chain, __ATOMIC_RELEASE);
    if (p.copy_chain)
      __atomic_store_n(&s->mbuf_mempool_copy_chain, p.copy_chain, __ATOMIC_RELEASE);
  }
  return 0;
}

/* the pools the session owns, NULL for one it only uses */
static int tv_mempools_owned(struct st_tx_video_session_impl* s, struct tv_mempools* p) {
  int n = 0;

  memset(p, 0, sizeof(*p));
  if (s->tx_mono_pool) return 0;
  p->chain = s->mbuf_mempool_chain;
  p->copy_chain = s->mbuf_mempool_copy_chain;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    if (!s->mbuf_mempool_reuse_rx[i]) p->hdr[i] = s->mbuf_mempool_hdr[i];
  n += !!p->chain + !!p->copy_chain;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) n += !!p->hdr[i];
  return n;
}

static void tv_mempool_park(struct st_tx_video_session_impl* s,
                            struct rte_mempool* pool) {
  for (int i = 0; pool && i < ST_TX_VIDEO_PARKED_MEMPOOLS; i++) {
    if (s->mbuf_mempool_parked[i]) continue;
    s->mbuf_mempool_parked[i] = pool;
    s->mbuf_mempool_parked_tsc[i] = mt_get_tsc(s->impl);
    return;
  }
}

/* New pools for a TX queue recovery, allocated before publishing so st20_tx_get_mbuf()
 * of the app thread never reads a NULL or freed pool. Each old pool parks: the dead
 * queue or the app thread may still hold it. With no room to park them all, the old
 * pools stay. */
static int tv_mempool_renew(struct mtl_main_impl* impl,
                            struct st_tx_video_session_impl* s) {
  struct tv_mempools old;
  int n = tv_mempools_owned(s, &old), room = 0;

  tv_mempool_reap(s, ST_TX_VIDEO_PARK_NS);
  for (int i = 0; i < ST_TX_VIDEO_PARKED_MEMPOOLS; i++)
    room += !s->mbuf_mempool_parked[i];
  if (n > room) return -ENOSPC;

  s->recovery_idx++;
  int ret = tv_mempool_init(impl, s->mgr, s, true);
  if (ret < 0) return ret;
  /* Shared mono-pool and rx-reuse legs have old.hdr[i] == NULL and rely on burst-fail
   * detection if the sibling stays dead after recovery. */
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    tv_mempool_park(s, old.hdr[i]);
    if ((s->tx_link_stale & (1 << i)) && !s->tx_link_stale_pool[i])
      s->tx_link_stale_pool[i] = old.hdr[i];
  }
  tv_mempool_park(s, old.chain);
  tv_mempool_park(s, old.copy_chain);
  return 0;
}

static int tv_init_packet_ring(struct st_tx_video_sessions_mgr* mgr,
                               struct st_tx_video_session_impl* s) {
  char ring_name[32];
  struct rte_ring* ring;
  unsigned int flags, count = s->ops.rtp_ring_size;
  int mgr_idx = mgr->idx, idx = s->idx;

  if (s->ops.flags & ST20_TX_FLAG_USER_PACING) {
    static const struct rte_mbuf_dynfield user_tai_desc = {
        .name = "mtl_tx_video_user_tai",
        .size = sizeof(uint64_t),
        .align = __alignof__(uint64_t),
    };
    int offset = rte_mbuf_dynfield_register(&user_tai_desc);
    if (offset < 0) {
      err("%s(%d,%d), user tai dynfield register fail %d\n", __func__, mgr_idx, idx,
          rte_errno);
      return -rte_errno;
    }
    s->user_tai_offset = offset;
  }

  snprintf(ring_name, 32, "%sM%dS%d_PKT", ST_TX_VIDEO_PREFIX, mgr_idx, idx);
  flags = RING_F_SP_ENQ | RING_F_SC_DEQ; /* single-producer and single-consumer */
  ring = rte_ring_create(ring_name, count, s->socket_id, flags);
  if (!ring) {
    err("%s(%d,%d), rte_ring_create fail\n", __func__, mgr_idx, idx);
    return -ENOMEM;
  }
  s->packet_ring = ring;
  info("%s(%d,%d), succ\n", __func__, mgr_idx, idx);
  return 0;
}

static void tv_transmitter_port_state_init(struct st_tx_video_session_impl* s, int i) {
  memset(s->inflight[i], 0, sizeof(s->inflight[i]));
  memset(s->trs_inflight[i], 0, sizeof(s->trs_inflight[i]));
  memset(s->trs_inflight2[i], 0, sizeof(s->trs_inflight2[i]));
  s->inflight_cnt[i] = 0;
  s->trs_target_tsc[i] = 0;
  s->trs_inflight_num[i] = 0;
  s->trs_inflight_idx[i] = 0;
  s->trs_inflight_new_slice[i] = false;
  s->trs_pad_inflight_num[i] = 0;
  s->trs_inflight_cnt[i] = 0;
  s->trs_inflight_num2[i] = 0;
  s->trs_inflight_idx2[i] = 0;
  s->trs_inflight_cnt2[i] = 0;
  s->rl_state[i] = ST_TX_VIDEO_RL_STATE_IDLE;
  s->stat_trs_ret_code[i] = 0;
  s->last_burst_succ_time_tsc[i] = 0;
  s->trs_rl_tail[i] = false;
  s->trs_rl_drained[i] = 0;
  s->trs_wire_tsc[i] = 0;
  s->trs_reclaim_batch_ns[i] = 0;
  memset(&s->trs_rl_queue[i], 0, sizeof(s->trs_rl_queue[i]));
}

static void tv_transmitter_state_init(struct st_tx_video_session_impl* s) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    tv_transmitter_port_state_init(s, i);
    s->tx_queue_recovery_pending[i] = false;
  }
}

/* teardown frees software-held pkts before the queues flush the older ones */
static void tv_frames_hold(struct st_tx_video_session_impl* s) {
  if (!s->tx_direct_chain || !s->st20_frames) return;
  for (uint16_t i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    if (rte_atomic32_read(&frame->refcnt)) rte_mbuf_ext_refcnt_update(frame->sh_cur, 1);
  }
}

/* the counts of tv_frames_hold(), with no callback: the frames stay with the session */
static void tv_frames_unhold(struct st_tx_video_session_impl* s) {
  if (!s->tx_direct_chain || !s->st20_frames) return;
  for (uint16_t i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    if (rte_atomic32_read(&frame->refcnt)) rte_mbuf_ext_refcnt_update(frame->sh_cur, -1);
  }
}

/* with no payload out no queue can still send a held frame: it is done, built or not */
static void tv_frames_release(struct st_tx_video_session_impl* s) {
  if (!s->tx_direct_chain || !s->st20_frames) return;
  if (s->mbuf_mempool_chain && rte_mempool_in_use_count(s->mbuf_mempool_chain)) return;
  uint8_t busy_legs = 0;
  for (int p = 0; p < s->ops.num_port; p++) {
    if (s->tx_link_stale_pool[p] && rte_mempool_in_use_count(s->tx_link_stale_pool[p]))
      busy_legs |= 1u << p;
  }
  for (uint16_t i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    for (int j = 0; j < ST_FT_SH_INFO_MAX; j++)
      tv_frame_drop_slot_pins(frame, j, (uint8_t)~busy_legs);
    if (!rte_atomic32_read(&frame->refcnt)) continue;
    if (!rte_mbuf_ext_refcnt_update(frame->sh_cur, -1)) tv_frames_put(frame, __func__);
  }
}

/* Releases every mbuf reference this port still holds in software. Must run before
 * tv_uinit_hw(), which frees and clears s->pad[] and s->pre_arm_pad[]: the pad references
 * retained by failed bursts can only be given back while those pointers are still live.
 *
 * A chain mbuf may carry an extbuf reference to the frame, so freeing it may run
 * tv_frame_free_cb() while the NIC still owns earlier pkts of the
 * frame: a direct chain's only reference is its last pkt, so tv_frames_hold() must run
 * first. tv_uinit_hw() still has to precede tv_frames_free(). */
static void tv_transmitter_port_state_cleanup(struct st_tx_video_session_impl* s, int i) {
  struct rte_mbuf* pad = s->trs_pad_inflight[i];

  if (s->inflight[i][0]) rte_pktmbuf_free_bulk(s->inflight[i], s->bulk);
  if (s->trs_inflight_num[i])
    rte_pktmbuf_free_bulk(&s->trs_inflight[i][s->trs_inflight_idx[i]],
                          s->trs_inflight_num[i]);
  if (s->trs_inflight_num2[i])
    rte_pktmbuf_free_bulk(&s->trs_inflight2[i][s->trs_inflight_idx2[i]],
                          s->trs_inflight_num2[i]);
  /* every pad that failed to burst holds a reference on the pad it retries as */
  if (pad)
    for (unsigned int j = 0; j < s->trs_pad_inflight_num[i]; j++) rte_pktmbuf_free(pad);

  tv_transmitter_port_state_init(s, i);
}

void st_tx_video_transmitter_state_cleanup(struct st_tx_video_session_impl* s) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) tv_transmitter_port_state_cleanup(s, i);
}

static int tv_uinit_sw(struct st_tx_video_session_impl* s) {
  if (s->rtp_pending_pkt) {
    rte_pktmbuf_free(s->rtp_pending_pkt);
    s->rtp_pending_pkt = NULL;
  }
  if (s->packet_ring) {
    mt_ring_dequeue_clean(s->packet_ring);
    rte_ring_free(s->packet_ring);
    s->packet_ring = NULL;
  }

  /* best effort: on teardown there is no later retry, tv_mempool_free() already
   * warns about any pool it had to leave behind */
  tv_mempool_free(s);

  tv_frames_free(s);

  if (s->st22_info) {
    mt_rte_free(s->st22_info);
    s->st22_info = NULL;
  }

  return 0;
}

static int tv_init_st22_frame(struct st_tx_video_session_impl* s,
                              struct st22_tx_ops* st22_frame_ops) {
  struct st22_tx_video_info* st22_info;

  st22_info = mt_rte_zmalloc_socket(sizeof(*st22_info), s->socket_id);
  if (!st22_info) return -ENOMEM;

  st22_info->get_next_frame = st22_frame_ops->get_next_frame;
  st22_info->notify_frame_done = st22_frame_ops->notify_frame_done;

  s->st22_info = st22_info;

  return 0;
}

static int tv_init_sw(struct mtl_main_impl* impl, struct st_tx_video_sessions_mgr* mgr,
                      struct st_tx_video_session_impl* s,
                      struct st22_tx_ops* st22_frame_ops) {
  int idx = s->idx, ret;

  if (st22_frame_ops) {
    ret = tv_init_st22_frame(s, st22_frame_ops);
    if (ret < 0) {
      err("%s(%d), tv_init_sw fail %d\n", __func__, idx, ret);
      return -EIO;
    }
    tv_init_st22_boxes(s);
  }

  /* free the pool if any in previous session */
  ret = tv_mempool_free(s);
  if (ret < 0) return ret;
  ret = tv_mempool_init(impl, mgr, s, false);
  if (ret < 0) {
    err("%s(%d), fail %d\n", __func__, idx, ret);
    return ret;
  }

  if (tv_is_rtp(s))
    ret = tv_init_packet_ring(mgr, s);
  else
    ret = tv_frames_alloc(impl, s);
  if (ret < 0) {
    err("%s(%d), fail %d\n", __func__, idx, ret);
    return ret;
  }

  return 0;
}

/* st22 frame mode: codestream pkts of a 128 byte multiple, all NORMAL */
static void tv_init_st22_pkt(struct mtl_main_impl* impl,
                             struct st_tx_video_session_impl* s) {
  int max_data_len =
      (int)(impl->pkt_udp_suggest_max_size - sizeof(struct st22_rfc9134_rtp_hdr));
  uint32_t align = 128;

  max_data_len = (int)(max_data_len / align * align);
  s->st20_total_pkts = (int)(s->st20_frame_size / max_data_len);
  if (s->st20_frame_size % max_data_len) s->st20_total_pkts++;
  s->st20_pkt_len = max_data_len;
  s->st20_pkt_size = s->st20_pkt_len + sizeof(struct st22_rfc9134_rtp_hdr);
  /* assume all are normal */
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = s->st20_pkt_size;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].number = s->st20_total_pkts;
}

/* the app's rtp pkts, all NORMAL */
static void tv_init_rtp_pkt(struct st_tx_video_session_impl* s, struct st20_tx_ops* ops) {
  s->st20_total_pkts = (int)ops->rtp_frame_total_pkts;
  s->st20_pkt_size = ops->rtp_pkt_size + sizeof(struct mt_udp_hdr);
  s->st20_pkt_len = ops->rtp_pkt_size; /* not used in rtp, just set a value */
  /* assume all are normal */
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = s->st20_pkt_size;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].number = s->st20_total_pkts;
}

/* GPM_SL: no pkt crosses a line; a line not split evenly ends in a LINE_TAIL pkt */
static void tv_init_gpm_sl_pkt(struct st_tx_video_session_impl* s,
                               struct st20_tx_ops* ops, uint32_t height) {
  /* calculate pkts in line */
  int bytes_in_pkt = ST_PKT_MAX_ETHER_BYTES - sizeof(struct st_rfc4175_video_hdr);
  s->st20_pkts_in_line = (s->st20_bytes_in_line / bytes_in_pkt) + 1;

  int pixel_in_pkt =
      (int)((ops->width + s->st20_pkts_in_line - 1) / s->st20_pkts_in_line);
  s->st20_pkt_len =
      (pixel_in_pkt + s->st20_pg.coverage - 1) / s->st20_pg.coverage * s->st20_pg.size;
  s->st20_pkt_size = s->st20_pkt_len + sizeof(struct st_rfc4175_video_hdr);
  s->st20_total_pkts = (int)(height * s->st20_pkts_in_line);

  int line_last_len = s->st20_bytes_in_line % s->st20_pkt_len;
  if (line_last_len) {
    s->st20_pkt_info[ST20_PKT_TYPE_LINE_TAIL].number = height;
    s->st20_pkt_info[ST20_PKT_TYPE_LINE_TAIL].size =
        line_last_len + sizeof(struct st_rfc4175_video_hdr);
  }
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = s->st20_pkt_size;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].number =
      s->st20_total_pkts - s->st20_pkt_info[ST20_PKT_TYPE_LINE_TAIL].number;
  dbg("%s(%d),  line_last_len: %d\n", __func__, s->idx, line_last_len);
}

/* BPM and GPM: the EXTRA pkts that cross a line end, the FRAME_TAIL pkt of the rest of
 * the frame, and the NORMAL others */
static void tv_init_pkt_types(struct st_tx_video_session_impl* s, uint32_t height,
                              int last_pkt_len) {
  int bytes_per_pkt = s->st20_pkt_len;
  int temp = s->st20_bytes_in_line;
  while (temp % bytes_per_pkt != 0 && (size_t)temp <= s->st20_frame_size) {
    temp += s->st20_bytes_in_line;
  }
  int none_extra_lines = ceil((double)s->st20_frame_size / temp);
  int extra_pkts = (int)(height - none_extra_lines);
  if (extra_pkts) {
    s->st20_pkt_info[ST20_PKT_TYPE_EXTRA].number = extra_pkts;
    s->st20_pkt_info[ST20_PKT_TYPE_EXTRA].size =
        s->st20_pkt_size + sizeof(struct st20_rfc4175_extra_rtp_hdr);
  }
  if (last_pkt_len) {
    s->st20_pkt_info[ST20_PKT_TYPE_FRAME_TAIL].number = 1;
    s->st20_pkt_info[ST20_PKT_TYPE_FRAME_TAIL].size =
        last_pkt_len + sizeof(struct st_rfc4175_video_hdr);
  }
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].size = s->st20_pkt_size;
  s->st20_pkt_info[ST20_PKT_TYPE_NORMAL].number =
      s->st20_total_pkts - s->st20_pkt_info[ST20_PKT_TYPE_FRAME_TAIL].number -
      s->st20_pkt_info[ST20_PKT_TYPE_EXTRA].number;
  dbg("%s(%d),  extra_pkts: %d\n", __func__, s->idx, extra_pkts);
}

/* BPM: 1260 byte pkts; -EIO for a pgroup that does not divide them */
static int tv_init_bpm_pkt(struct st_tx_video_session_impl* s, uint32_t height) {
  if (ST_VIDEO_BPM_SIZE % s->st20_pg.size) {
    err("%s(%d), bpm size 1260 can not be divide by pg size %u\n", __func__, s->idx,
        s->st20_pg.size);
    return -EIO;
  }
  s->st20_pkt_len = ST_VIDEO_BPM_SIZE;
  int last_pkt_len = (int)(s->st20_frame_size % s->st20_pkt_len);
  s->st20_pkt_size = s->st20_pkt_len + sizeof(struct st_rfc4175_video_hdr);
  s->st20_total_pkts = ceil((double)s->st20_frame_size / s->st20_pkt_len);
  tv_init_pkt_types(s, height, last_pkt_len);
  return 0;
}

/* GPM: the most whole pgroup pairs a pkt of the suggested UDP size holds */
static void tv_init_gpm_pkt(struct mtl_main_impl* impl,
                            struct st_tx_video_session_impl* s, struct st20_tx_ops* ops,
                            uint32_t height) {
  int max_data_len =
      (int)(impl->pkt_udp_suggest_max_size - sizeof(struct st20_rfc4175_rtp_hdr) -
            sizeof(struct st20_rfc4175_extra_rtp_hdr));
  uint32_t align = s->st20_pg.size * 2;
  max_data_len = (int)(max_data_len / align * align);
  int pg_per_pkt = (int)(max_data_len / s->st20_pg.size);
  s->st20_total_pkts =
      (ceil)((double)ops->width * height / (s->st20_pg.coverage * pg_per_pkt));
  s->st20_pkt_len = pg_per_pkt * s->st20_pg.size;
  int last_pkt_len = (int)(s->st20_frame_size % s->st20_pkt_len);
  s->st20_pkt_size = s->st20_pkt_len + sizeof(struct st_rfc4175_video_hdr);
  tv_init_pkt_types(s, height, last_pkt_len);
}

/* the pkt sizes, counts and types of a frame, per mode and packing */
static int tv_init_pkt(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                       struct st20_tx_ops* ops, struct st22_tx_ops* st22_frame_ops) {
  int idx = s->idx;
  uint32_t height = ops->interlaced ? (ops->height >> 1) : ops->height;
  int ret = 0;

  /* clear pkt info */
  memset(&s->st20_pkt_info[0], 0,
         sizeof(struct st20_packet_group_info) * ST20_PKT_TYPE_MAX);

  /* 4800 if 1080p yuv422 */
  /* Calculate bytes per line, rounding up if there's a remainder */
  size_t raw_bytes_size = (size_t)ops->width * s->st20_pg.size;
  s->st20_bytes_in_line =
      (int)((raw_bytes_size + s->st20_pg.coverage - 1) / s->st20_pg.coverage);
  /* rtp mode only  */
  s->rtp_pkt_max_size = ops->rtp_pkt_size;

  if (st22_frame_ops) {
    tv_init_st22_pkt(impl, s);
  } else if (ops->type == ST20_TYPE_RTP_LEVEL) {
    tv_init_rtp_pkt(s, ops);
  } else if (ops->packing == ST20_PACKING_GPM_SL) {
    tv_init_gpm_sl_pkt(s, ops, height);
  } else if (ops->packing == ST20_PACKING_BPM) {
    ret = tv_init_bpm_pkt(s, height);
  } else if (ops->packing == ST20_PACKING_GPM) {
    tv_init_gpm_pkt(impl, s, ops, height);
  } else {
    err("%s(%d), invalid packing mode %d\n", __func__, idx, ops->packing);
    ret = -EIO;
  }
  if (ret < 0) return ret;

  if (s->st20_pkt_size > ST_PKT_MAX_ETHER_BYTES) {
    err("%s(%d), invalid st20 pkt size %d\n", __func__, idx, s->st20_pkt_size);
    return -EIO;
  }

  return 0;
}

static int tv_uinit(struct st_tx_video_session_impl* s) {
  tv_uinit_rtcp(s);
  tv_mute_put_frames(s); /* no tasklet may have run since the mute */
  /* software mbufs, then hw, then pools and frames -- ordering rationale is on
   * tv_transmitter_port_state_cleanup() */
  tv_frames_build_drop(s);
  tv_frames_hold(s);
  st_tx_video_transmitter_state_cleanup(s);
  tv_uinit_hw(s);
  tv_frames_release(s);
  tv_uinit_sw(s);
  return 0;
}

/* the pgroup, timing, line and frame sizes of the format */
static int tv_init_format(struct st_tx_video_session_impl* s, struct st20_tx_ops* ops,
                          struct st22_tx_ops* st22_frame_ops) {
  int idx = s->idx;
  int ret;

  ret = st20_get_pgroup(ops->fmt, &s->st20_pg);
  if (ret < 0) {
    err("%s(%d), st20_get_pgroup fail %d\n", __func__, idx, ret);
    return ret;
  }

  ret = st_get_fps_timing(ops->fps, &s->fps_tm);
  if (ret < 0) {
    err("%s(%d), invalid fps %d\n", __func__, idx, ops->fps);
    return ret;
  }

  /* Calculate bytes per line, rounding up if there's a remainder */
  size_t raw_bytes_size = (size_t)ops->width * s->st20_pg.size;
  s->st20_linesize = (raw_bytes_size + s->st20_pg.coverage - 1) / s->st20_pg.coverage;
  if (ops->linesize > s->st20_linesize)
    s->st20_linesize = ops->linesize;
  else if (ops->linesize) {
    err("%s(%d), invalid linesize %u\n", __func__, idx, ops->linesize);
    return -EINVAL;
  }

  uint32_t height = ops->interlaced ? (ops->height >> 1) : ops->height;
  if (st22_frame_ops) {
    if (st22_frame_ops->flags & ST22_TX_FLAG_DISABLE_BOXES)
      s->st22_box_hdr_length = 0;
    else
      s->st22_box_hdr_length = sizeof(struct st22_boxes);
    s->st22_codestream_size = st22_frame_ops->framebuff_max_size;
    s->st20_frame_size = s->st22_codestream_size + s->st22_box_hdr_length;
    s->st20_fb_size = s->st20_frame_size;
    info("%s(%d), st22 max codestream size %" PRId64 ", box len %u\n", __func__, idx,
         s->st22_codestream_size, s->st22_box_hdr_length);
  } else {
    s->st20_frame_size = ops->width * height * s->st20_pg.size / s->st20_pg.coverage;
    s->st20_fb_size = s->st20_linesize * height;
  }
  s->st20_frames_cnt = ops->framebuff_cnt;
  return 0;
}

/* the narrow and wide VRX of the frame's pkts, ST 2110-21 */
static void tv_init_vrx(struct st_tx_video_session_impl* s) {
  double frame_time = (double)s->fps_tm.den / s->fps_tm.mul;

  s->st21_vrx_narrow = RTE_MAX(8, s->st20_total_pkts / (27000 * frame_time));
  s->st21_vrx_wide = RTE_MAX(720, s->st20_total_pkts / (300 * frame_time));
  info("%s(%d), st21_vrx_narrow: %d, st21_vrx_wide: %d\n", __func__, s->idx,
       s->st21_vrx_narrow, s->st21_vrx_wide);
}

/* the builder at its first pkt and the session's name */
static void tv_init_builder(struct st_tx_video_sessions_mgr* mgr,
                            struct st_tx_video_session_impl* s, struct st20_tx_ops* ops) {
  int idx = s->idx;

  s->st20_pkt_idx = 0;
  s->st20_seq_id = 0;
  s->st20_rtp_time = UINT32_MAX;
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  if (ops->flags & ST20_TX_FLAG_DISABLE_BULK)
    info("%s(%d), bulk is disabled\n", __func__, idx);

  if (ops->name) {
    snprintf(s->ops_name, sizeof(s->ops_name), "%s", ops->name);
  } else {
    snprintf(s->ops_name, sizeof(s->ops_name), "TX_VIDEO_M%dS%d", mgr->idx, idx);
  }
}

/* the port map, each port's UDP ports, offloads and pools */
static int tv_init_ports(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s) {
  struct st20_tx_ops* ops = &s->ops;
  int idx = s->idx, num_port = ops->num_port;
  char* ports[MTL_SESSION_PORT_MAX];
  int ret;

  for (int i = 0; i < num_port; i++) ports[i] = ops->port[i];
  ret = mt_build_port_map(impl, ports, s->port_maps, num_port);
  if (ret < 0) return ret;

  for (int i = 0; i < num_port; i++) {
    s->st20_dst_port[i] = (ops->udp_port[i]) ? (ops->udp_port[i]) : (10000 + idx * 2);
    if (mt_user_random_src_port(impl))
      s->st20_src_port[i] = mt_random_port(s->st20_dst_port[i]);
    else
      s->st20_src_port[i] =
          (ops->udp_src_port[i]) ? (ops->udp_src_port[i]) : s->st20_dst_port[i];
    enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
    s->eth_ipv4_cksum_offload[i] = mt_if_has_offload_ipv4_cksum(impl, port);
    s->eth_has_chain[i] = mt_if_has_multi_seg(impl, port);
    /* zero copy for tx */
    s->mbuf_mempool_reuse_rx[i] =
        mt_pmd_is_dpdk_af_xdp(impl, port) && mt_user_af_xdp_zc(impl);
  }
  s->tx_mono_pool = mt_user_tx_mono_pool(impl);
  s->multi_src_port = mt_user_multi_src_port(impl);
  s->ring_count = ST_TX_VIDEO_SESSIONS_RING_SIZE;
  /* make sure the ring is smaller than total pkts */
  while (s->ring_count > (unsigned int)s->st20_total_pkts) {
    s->ring_count /= 2;
  }
  return 0;
}

/* zero copy or not, direct or not; no chain for st22, whose frames may be small */
static void tv_init_chain(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                          bool st22_frame) {
  if (st22_frame)
    s->tx_no_chain = true;
  else
    tv_init_tx_chain(impl, s);
  s->tx_direct_chain = tv_tx_direct_chain(impl, s);
  if (s->tx_no_chain) {
    info("%s(%d), no chain mbuf support\n", __func__, s->idx);
  } else {
    info("%s(%d), chain mbuf, direct %s\n", __func__, s->idx,
         s->tx_direct_chain ? "yes" : "no");
  }
}

/* each port's pacing way, as the system sets it, but TSC for rl st22 frames, whose pkts
 * vary a frame. -EINVAL where that is not the way the user asked for, as rl for st22
 * frames or tsn on a port that requested no tx queue, which paces tsc */
static int tv_init_pacing_ways(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s, bool st22_frame) {
  enum st21_tx_pacing_way user = mt_get_user_params(impl)->pacing;

  for (int i = 0; i < s->ops.num_port; i++) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, i);
    enum st21_tx_pacing_way way = st_tx_pacing_way(impl, port);

    if (st22_frame && way == ST21_TX_PACING_WAY_RL) way = ST21_TX_PACING_WAY_TSC;
    if (!mt_user_auto_pacing(impl) && way != user) {
      err("%s(%d), %s pacing asked, but port %d paces this %s session %s\n", __func__,
          s->idx, st_tx_pacing_way_name(user), port, st22_frame ? "st22 frame" : "video",
          st_tx_pacing_way_name(way));
      return -EINVAL;
    }
    s->pacing_way[i] = way;
  }
  return 0;
}

/* the vsync, the sleep the scheduler may take between visits, and the start of each
 * port's hang detection */
static void tv_init_visit(struct mtl_main_impl* impl,
                          struct st_tx_video_session_impl* s) {
  s->vsync.meta.frame_time = (double)s->pacing.frame_time;
  st_vsync_calculate(impl, &s->vsync);
  s->vsync.init = true;
  /* init advice sleep us */
  double sleep_ns = (double)(s->pacing.trs * 128);
  s->advice_sleep_us = (uint64_t)(sleep_ns / NS_PER_US);
  if (mt_user_tasklet_sleep(impl)) {
    info("%s(%d), advice sleep us %" PRIu64 "\n", __func__, s->idx, s->advice_sleep_us);
  }
  for (int i = 0; i < s->ops.num_port; i++) {
    s->last_burst_succ_time_tsc[i] = mt_get_tsc(impl);
  }
}

static void tv_init_stats(struct st_tx_video_session_impl* s) {
  memset(&s->port_user_stats, 0, sizeof(s->port_user_stats));
  memset(&s->stat_snapshot, 0, sizeof(s->stat_snapshot));
  memset(&s->stat_api_base, 0, sizeof(s->stat_api_base));
  rte_spinlock_init(&s->stat_reset_lock);
  s->stat_user_busy_first = true;
  s->stat_last_time = mt_get_monotonic_time();
  mt_stat_u64_init(&s->stat_time);
}

int tv_attach(struct mtl_main_impl* impl, struct st_tx_video_sessions_mgr* mgr,
              struct st_tx_video_session_impl* s, struct st20_tx_ops* ops,
              enum mt_handle_type s_type, struct st22_tx_ops* st22_frame_ops) {
  bool st22_frame = st22_frame_ops != NULL;
  int idx = s->idx, num_port = ops->num_port;
  int ret;

  s->ops = *ops;
  s->s_type = s_type;
  ret = tv_init_format(s, ops, st22_frame_ops);
  if (ret < 0) return ret;
  s->impl = impl;
  s->mgr = mgr;
  tv_transmitter_state_init(s);
  /* mark the queue to fatal error if burst fail exceed tx_hang_detect_time_thresh */
  if (ops->tx_hang_detect_ms)
    s->tx_hang_detect_time_thresh =
        (uint64_t)ops->tx_hang_detect_ms * (uint64_t)NS_PER_MS;
  else
    s->tx_hang_detect_time_thresh = NS_PER_S;

  ret = tv_init_pkt(impl, s, ops, st22_frame_ops);
  if (ret < 0) {
    err("%s(%d), pkt init fail %d\n", __func__, idx, ret);
    return ret;
  }
  tv_init_vrx(s);
  tv_init_builder(mgr, s, ops);
  ret = tv_init_ports(impl, s);
  if (ret < 0) return ret;
  tv_init_chain(impl, s, st22_frame);
  ret = tv_init_pacing_ways(impl, s, st22_frame);
  if (ret < 0) return ret;
  /* the pools and tv_init_pacing() need it */
  s->bulk = tv_bulk(impl, s);

  ret = tv_init_sw(impl, mgr, s, st22_frame_ops);
  if (ret < 0) {
    err("%s(%d), tv_init_sw fail %d\n", __func__, idx, ret);
    goto fail;
  }
  tv_select_build_burst(s);

  ret = tv_init_hw(impl, mgr, s);
  if (ret < 0) {
    err("%s(%d), tx_session_init_hw fail %d\n", __func__, idx, ret);
    goto fail;
  }

  for (int i = 0; i < num_port; i++) {
    ret = tv_init_hdr(impl, s, i);
    if (ret < 0) {
      err("%s(%d), tx_session_init_hdr fail %d port %d\n", __func__, idx, ret, i);
      goto fail;
    }
  }

  if (ops->flags & ST20_TX_FLAG_ENABLE_RTCP) {
    ret = tv_init_rtcp(impl, mgr, s);
    if (ret < 0) {
      err("%s(%d), tx_session_init_rtcp fail %d\n", __func__, idx, ret);
      goto fail;
    }
  }

  ret = tv_init_pacing(impl, s);
  if (ret < 0) {
    err("%s(%d), tv_init_pacing fail %d\n", __func__, idx, ret);
    goto fail;
  }
  ret = tv_select_pacing_bursts(s);
  if (ret < 0) {
    err("%s(%d), tv_select_pacing_bursts fail %d\n", __func__, idx, ret);
    goto fail;
  }

  tv_init_visit(impl, s);
  tv_init_stats(s);
  tv_reset_pacing_epoch(impl, s);
  s->active = true;

  info("%s(%d), len %d(%d) total %d each line %d type %d flags 0x%x, %s\n", __func__, idx,
       s->st20_pkt_len, s->st20_pkt_size, s->st20_total_pkts, s->st20_pkts_in_line,
       ops->type, ops->flags, ops->interlaced ? "interlace" : "progressive");
  info("%s(%d), w %u h %u fmt %s packing %d pt %d, pacing way: %s, bulk %u\n", __func__,
       idx, ops->width, ops->height, st20_fmt_name(ops->fmt), ops->packing,
       ops->payload_type, st_tx_pacing_way_name(s->pacing_way[MTL_SESSION_PORT_P]),
       s->bulk);
  return 0;

fail:
  tv_uinit(s);
  return ret;
}

int tv_detach(struct st_tx_video_sessions_mgr* mgr, struct st_tx_video_session_impl* s) {
  tv_stat_final(mgr, s);
  atomic_store_explicit(&mgr->trs_refused[s->idx], 0, memory_order_relaxed);
  tv_uinit(s);
  return 0;
}

/* the RTCP reset and the flush of a port free pkts on the thread of the call, so the
 * last one of a frame would hand it back there: a count on each frame in flight defers
 * that to tv_mute_put_frames() */
static void tv_mute_hold_frames(struct st_tx_video_session_impl* s) {
  for (uint16_t i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    if (frame->mute_held || !frame->sh_cur || !rte_mbuf_ext_refcnt_read(frame->sh_cur))
      continue;
    rte_mbuf_ext_refcnt_update(frame->sh_cur, 1);
    frame->mute_held = true;
  }
  s->tx_mute_held = true;
}

void tv_mute_put_frames(struct st_tx_video_session_impl* s) {
  for (uint16_t i = 0; s->st20_frames && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    if (!frame->mute_held) continue;
    frame->mute_held = false;
    struct rte_mbuf_ext_shared_info* sh = frame->sh_cur;
    if (!rte_mbuf_ext_refcnt_update(sh, -1)) sh->free_cb(frame->addr, sh->fcb_opaque);
  }
  s->tx_mute_held = false;
}

uint8_t tv_update_mute(struct st_tx_video_session_impl* s, struct st_tx_dest_info* dst) {
  uint8_t flush = 0;

  for (int i = 0; i < s->ops.num_port; i++) {
    if (!dst->mute[i] || (s->tx_muted & (1 << i))) continue;
    tv_mute_hold_frames(s);
    /* the pkts its NIC ring holds pin their frames until the port sends again */
    if (s->queue[i] && s->pad[i][ST20_PKT_TYPE_NORMAL]) {
      flush |= 1 << i;
      /* direct chain: the drops would free the last pkt of the frame the ring holds */
      if (s->tx_direct_chain) {
        st_tx_video_frame_link_pin(s->trs_frame_started[i], i);
        s->trs_frame_started[i] = NULL;
      }
    }
    /* no retransmit of a pkt the port sent before */
    if (s->rtcp_tx[i]) mt_rtcp_tx_buffer_reset(s->rtcp_tx[i]);
    info("%s(%d,%d), mute\n", __func__, s->idx, i);
    s->tx_muted |= 1 << i;
  }
  s->tx_flushing |= flush;
  return flush;
}

uint8_t tv_mute_flush(struct st_tx_video_session_impl* s, uint8_t flush) {
  uint8_t emptied = 0;

  for (int i = 0; i < s->ops.num_port; i++) {
    if (!(flush & (1 << i))) continue;
    if (mt_txq_flush(s->queue[i], s->pad[i][ST20_PKT_TYPE_NORMAL]) < 0)
      warn("%s(%d,%d), flush fail, its NIC ring keeps its pkts\n", __func__, s->idx, i);
    else
      emptied |= 1 << i;
  }
  return emptied;
}

void tv_mute_flushed(struct st_tx_video_session_impl* s, uint8_t flush, uint8_t emptied) {
  for (int i = 0; i < s->ops.num_port; i++) {
    if (!(flush & (1 << i))) continue;
    if (emptied & (1 << i))
      st_tx_video_frames_link_unpin(s, i);
    else if (!s->tx_link[i].down)
      /* the drain of a link down, which a muted port takes with no resync; a down taken
       * before the mute had its resync, and none is taken in the flush */
      s->tx_link_resync |= 1 << i;
  }
  s->tx_flushing &= ~flush;
}

int tv_dst_eth(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
               struct st_tx_dest_info* dst, struct rte_ether_hdr* eth) {
  int idx = s->idx, num_port = s->ops.num_port;

  for (int i = 0; i < num_port; i++) {
    if (dst->mute[i]) continue;
    int ret = tv_init_eth_hdr(impl, s, i, dst->dip_addr[i], &eth[i]);
    if (ret < 0) {
      err("%s(%d), init hdr fail %d\n", __func__, idx, ret);
      return ret;
    }
  }

  return 0;
}

uint8_t tv_update_dst(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                      struct st_tx_dest_info* dst, const struct rte_ether_hdr* eth) {
  int idx = s->idx, num_port = s->ops.num_port;
  struct st20_tx_ops* ops = &s->ops;
  /* again, as a call between the lookups and this one may have unmuted the port */
  uint8_t flush = tv_update_mute(s, dst);

  /* update ip and port */
  for (int i = 0; i < num_port; i++) {
    if (dst->mute[i]) continue;
    memcpy(ops->dip_addr[i], dst->dip_addr[i], MTL_IP_ADDR_LEN);
    ops->udp_port[i] = dst->udp_port[i];
    s->st20_dst_port[i] = (ops->udp_port[i]) ? (ops->udp_port[i]) : (10000 + idx * 2);
    if (!mt_user_random_src_port(impl))
      s->st20_src_port[i] =
          (ops->udp_src_port[i]) ? (ops->udp_src_port[i]) : s->st20_dst_port[i];

    /* update hdr */
    s->s_hdr[i].eth = eth[i];
    tv_init_hdr_ip(impl, s, i);
    /* from a packet 0 the builder makes after the call, see video_trs_link_down() */
    if (s->tx_muted & (1 << i)) {
      s->trs_link_resume_tsc[i] =
          RTE_MAX(s->trs_link_resume_tsc[i], (uint64_t)s->pacing.tsc_time_cursor);
      /* the muted port tried no burst: its hang time starts now */
      s->last_burst_succ_time_tsc[i] = mt_get_tsc(impl);
    }
    s->tx_muted &= ~(1 << i);
  }
  return flush;
}

static bool tv_link_held(struct st_tx_video_session_impl* s, bool stale) {
  /* Sweep all stale pools before returning so every drained leg marks tx_link_live. */
  bool held = false;
  for (int p = 0; stale && p < s->ops.num_port; p++) {
    if (!(s->tx_link_stale & (1 << p)) || !s->tx_link_stale_pool[p]) continue;
    if (rte_mempool_in_use_count(s->tx_link_stale_pool[p])) {
      held = true;
    } else {
      s->tx_link_stale_pool[p] = NULL;
      s->tx_link_live |= 1 << p;
    }
  }
  if (held) return true;
  for (uint16_t i = 0; s->st20_frames && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    if (frame->link_held && rte_atomic32_read(&frame->refcnt)) return true;
    for (int j = 0; stale && s->tx_link_stale && j < ST_FT_SH_INFO_MAX; j++) {
      if (!(frame->link_stale_sh & (1u << j))) continue;
      if (rte_mbuf_ext_refcnt_read(&frame->sh_info[j])) return true;
      frame->link_stale_sh &= ~(1u << j);
    }
  }
  return false;
}

/* a held frame that a ring counts on, with no sh_info to retire to: no release */
static bool tv_link_held_no_sh_info(struct st_tx_video_session_impl* s) {
  for (uint16_t i = 0; !s->tx_no_chain && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    if (!frame->sh_cur) continue;
    int cur = (int)(frame->sh_cur - frame->sh_info);

    if (frame->link_held && rte_atomic32_read(&frame->refcnt) &&
        rte_mbuf_ext_refcnt_read(frame->sh_cur) >
            __builtin_popcount(frame->sh_pins[cur]) &&
        !tv_frame_find_free_sh_info(frame))
      return true;
  }
  return false;
}

static void tv_link_reset_stale(struct st_tx_video_session_impl* s, uint8_t drop_pins) {
  for (uint16_t i = 0; s->st20_frames && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    frame->link_stale_sh = 0;
    for (int j = 0; s->tx_direct_chain && drop_pins && j < ST_FT_SH_INFO_MAX; j++)
      if (&frame->sh_info[j] != frame->sh_cur)
        tv_frame_drop_slot_pins(frame, j, drop_pins);
  }
  memset(s->tx_link_stale_pool, 0, sizeof(s->tx_link_stale_pool));
  s->tx_link_stale = 0;
  s->tx_link_live = 0;
  s->tx_link_short = 0;
  s->tx_link_release_tsc = 0;
}

/* keep_pins != 0: release library frames while down/stale legs keep their pins on a
 * retired sh_info; keep_pins == 0: release all held frames after all links drain. */
static void tv_link_release_held_frames(struct st_tx_video_session_impl* s,
                                        uint8_t keep_pins) {
  for (uint16_t i = 0; s->st20_frames && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    struct rte_mbuf_ext_shared_info* next = NULL;

    if (!frame->link_held || !rte_atomic32_read(&frame->refcnt)) continue;
    if (keep_pins && !(frame->flags & ST_FT_FLAG_RTE_MALLOC)) continue;
    int cur = frame->sh_cur ? (int)(frame->sh_cur - frame->sh_info) : 0;
    uint8_t drop = frame->sh_pins[cur] & ~keep_pins;
    if (!s->tx_no_chain &&
        rte_mbuf_ext_refcnt_read(frame->sh_cur) > __builtin_popcount(drop)) {
      next = tv_frame_find_free_sh_info(frame);
      if (!next) continue; /* each sh_info in use: the frame waits for its ring */
    }
    tv_frame_drop_slot_pins(frame, cur, drop);
    if (next) {
      if (keep_pins) frame->link_stale_sh |= 1u << cur;
      tv_frame_sh_retire(frame, next);
    }
    frame->link_held = false;
    tv_frames_put(frame, __func__);
  }
}

static void tv_link_release_held(struct st_tx_video_session_impl* s) {
  tv_link_release_held_frames(s, 0);
}

/* DPDK 26.07 ci_tx_done_cleanup() double-frees mbufs already freed by
 * ci_tx_xmit_cleanup() on iavf, ice and i40e: never call it in the link drain. */
static bool tv_link_done_cleanup_unsafe(struct mtl_main_impl* impl, enum mtl_port port) {
#if RTE_VERSION >= RTE_VERSION_NUM(26, 7, 0, 0)
  enum mt_driver_type drv = mt_if(impl, port)->drv_info.drv_type;
  return drv == MT_DRV_IAVF || drv == MT_DRV_ICE || drv == MT_DRV_I40E;
#else
  MTL_MAY_UNUSED(impl);
  MTL_MAY_UNUSED(port);
  return false;
#endif
}

/* the pkts the NIC of leg p freed; a deep port and a path with no count tell 1 */
static int tv_link_free_done(struct mtl_main_impl* impl,
                             struct st_tx_video_session_impl* s, int p) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, p);

  if (!mt_if_tx_deep(impl, port) && !tv_link_done_cleanup_unsafe(impl, port)) {
    int freed = mt_txq_done_cleanup(s->queue[p]);
    if (freed >= 0) return freed;
  }
  mt_txq_reclaim(s->queue[p]);
  return 1;
}

/* no done comes under rs descriptors, two a chain pkt; a shared mono pool is not short */
static bool tv_link_ring_short(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s, int p) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, p);
  uint16_t rs = mt_if(impl, port)->dev_info.default_txconf.tx_rs_thresh;
  unsigned int segs = s->tx_no_chain ? 1 : 2;

  if (!rs) rs = 32; /* fallback when the PMD leaves default_txconf.tx_rs_thresh unset */
  return s->mbuf_mempool_hdr[p] &&
         rte_mempool_in_use_count(s->mbuf_mempool_hdr[p]) * segs < rs;
}

/* Frees the done pkts of each leg while frames are held over a link resync: no later
 * burst may free them. The drain ends with no frame held and each link up. A leg that
 * lost its link with an rs batch in its ring and freed nothing since is dead, as an E610
 * ring: recover it a hang threshold after the up. Else hand back the frames. */
void tv_link_drain(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s) {
  uint64_t now = mt_get_tsc(impl);
  bool held;
  uint8_t down_mask = 0, up_mask = 0, dead, short_legs;

  if (now < s->tx_link_drain_tsc || now - s->tx_link_drain_tsc < ST_TX_VIDEO_RECLAIM_NS)
    return;
  s->tx_link_drain_tsc = now;
  for (int p = 0; p < s->ops.num_port; p++) {
    if (mt_dev_link_down(impl, mt_port_logic2phy(s->port_maps, p)))
      down_mask |= 1 << p;
    else
      up_mask |= 1 << p;
  }
  if (down_mask && up_mask && s->tx_link_release_tsc && now >= s->tx_link_release_tsc) {
    s->tx_link_release_tsc = 0;
    tv_link_release_held_frames(s, down_mask | s->tx_link_stale);
  }
  held = tv_link_held(s, !down_mask);
  for (int p = 0; held && p < s->ops.num_port; p++) {
    if ((up_mask & (1 << p)) && s->queue[p] && tv_link_free_done(impl, s, p) > 0)
      s->tx_link_live |= 1 << p;
  }
  if (down_mask) {
    s->tx_link_up_tsc = now;
    return;
  }
  if (held) held = tv_link_held(s, true);
  if (!held) {
    tv_link_reset_stale(s, s->tx_link_stale);
    s->tx_link_drain = false;
    s->pacing.epoch_resync = true;
    return;
  }
  if (now < s->tx_link_up_tsc || now - s->tx_link_up_tsc <= tv_reclaim_hang_ns(s)) return;

  short_legs = tv_link_held_no_sh_info(s) ? 0 : s->tx_link_short;
  dead = s->tx_link_stale & ~s->tx_link_live & ~short_legs;
  for (int p = 0; p < s->ops.num_port; p++) {
    if (!(dead & (1 << p))) continue;
    err("%s(%d,%d), the NIC freed nothing since the link loss, dead queue\n", __func__,
        s->idx, p);
    s->tx_queue_recovery_pending[p] = true;
  }
  tv_link_reset_stale(s, s->tx_link_stale & ~dead);
  if (!dead) tv_link_release_held(s);
  s->tx_link_up_tsc = now;
}

/* Frees the pkts the session holds in software. The next frame takes a new epoch, after
 * the time it is built: see tv_prev_epoch(). */
static void tv_drop_sw_pkts(struct mtl_main_impl* impl,
                            struct st_tx_video_session_impl* s) {
  tv_frames_build_drop(s);
  if (s->rtp_pending_pkt) {
    s->st20_rtp_time = tv_rtp_pkt_tmstamp(s, s->rtp_pending_pkt);
    rte_pktmbuf_free(s->rtp_pending_pkt);
    s->rtp_pending_pkt = NULL;
  }
  if (s->packet_ring) {
    struct rte_mbuf* pkt;
    bool drained = false;
    while (rte_ring_sc_dequeue(s->packet_ring, (void**)&pkt) == 0) {
      s->st20_rtp_time = tv_rtp_pkt_tmstamp(s, pkt);
      rte_pktmbuf_free(pkt);
      drained = true;
    }
    if (drained && s->ops.notify_rtp_done) s->ops.notify_rtp_done(s->ops.priv);
  }
  for (uint8_t i = 0; i < s->ops.num_port; i++) {
    if (s->ring[i]) mt_ring_dequeue_clean(s->ring[i]);
  }
  /* payload pools are shared by redundant ports: every port gives its mbufs back */
  st_tx_video_transmitter_state_cleanup(s);
  /* the freed pkts had seqs: a ring with a seq gap refuses each later pkt */
  for (uint8_t i = 0; i < s->ops.num_port; i++) {
    if (s->rtcp_tx[i]) mt_rtcp_tx_buffer_reset(s->rtcp_tx[i]);
  }
  uint64_t now = mt_get_tsc(impl);
  for (uint8_t i = 0; i < s->ops.num_port; i++) {
    s->last_burst_succ_time_tsc[i] = now;
    s->trs_frame_started[i] = NULL;
  }
  s->st20_pkt_idx = 0;
  s->st20_frame_stat = ST21_TX_STAT_WAIT_FRAME;
  if (!st20_is_frame_type(s->ops.type) && !tv_is_st22_frame(s) &&
      s->st20_rtp_time != UINT32_MAX)
    s->rtp_drop_frame = true;
  s->pacing.epoch_resync = true;
}

/* Hands back each frame no ring holds. A NIC or RTCP ring that still holds chain mbufs
 * of a frame counts on its sh_cur, and their free hands the frame back. */
static void tv_link_release_frames(struct st_tx_video_session_impl* s) {
  for (uint16_t i = 0; s->st20_frames && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];

    if (!rte_atomic32_read(&frame->refcnt)) continue;
    if (!s->tx_no_chain && rte_mbuf_ext_refcnt_read(frame->sh_cur)) continue;
    tv_frames_put(frame, __func__);
  }
}

/* Direct chain: a frame the NIC of a leg started holds no count for its pkts before the
 * last one, so that ring may hold pkts of it after the frame is done. A leg with its link
 * up drops the pin once its ring took nb_tx_desc pkts more, a leg with no link once it
 * did after the up. */
static void tv_link_pin_frames(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s) {
  for (int p = 0; p < s->ops.num_port; p++) {
    if (!s->tx_link[p].down)
      s->trs_link_fence[p] = mt_if_nb_tx_desc(impl, mt_port_logic2phy(s->port_maps, p));
    st_tx_video_frame_link_pin(s->trs_frame_started[p], p);
    s->trs_frame_started[p] = NULL;
  }
}

static uint64_t tv_link_up_drain_tsc(struct mtl_main_impl* impl,
                                     struct st_tx_video_session_impl* s, uint64_t now,
                                     uint8_t skip_mask) {
  uint64_t release_tsc = 0;

  for (int p = 0; p < s->ops.num_port; p++) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, p);
    if ((skip_mask & (1u << p)) || s->tx_link[p].down || mt_dev_link_down(impl, port))
      continue;
    uint64_t end = now + (uint64_t)(mt_if_nb_tx_desc(impl, port) * s->pacing.trs);
    if (s->pacing_way[p] == ST21_TX_PACING_WAY_RL)
      end += (uint64_t)s->rl_plan[p].refill_ns;
    else if (s->pacing_way[p] == ST21_TX_PACING_WAY_TSN && s->trs_wire_tsc[p])
      end = RTE_MAX(end, s->trs_wire_tsc[p] + (uint64_t)s->pacing.trs);
    if (end > release_tsc) release_tsc = end;
  }
  return release_tsc;
}

static void tv_link_start_drain(struct mtl_main_impl* impl,
                                struct st_tx_video_session_impl* s, uint64_t now,
                                uint8_t stale_mask, uint64_t release_tsc) {
  if (!s->tx_link_drain) tv_link_reset_stale(s, 0);
  for (int p = 0; p < s->ops.num_port; p++) {
    if (!(stale_mask & (1 << p))) continue;
    s->tx_link_stale |= 1 << p;
    s->tx_link_live &= ~(1 << p);
    s->tx_link_short &= ~(1 << p);
    /* what the NIC did before the loss tells nothing after it */
    if (s->queue[p]) tv_link_free_done(impl, s, p);
    if (tv_link_ring_short(impl, s, p)) s->tx_link_short |= 1 << p;
  }
  s->tx_link_up_tsc = now;
  s->tx_link_release_tsc = release_tsc;
  s->tx_link_drain = true;
}

/* a port lost its link: no leg sends the pkts of the stall after their time */
void tv_link_resync(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s) {
  uint8_t mask = s->tx_link_resync;
  s->tx_link_resync = 0;
  if (!mask) {
    for (int p = 0; p < s->ops.num_port; p++)
      if (s->tx_link[p].down) mask |= 1 << p;
  }
  uint64_t now = mt_get_tsc(impl);
  uint64_t release_tsc = tv_link_up_drain_tsc(impl, s, now, mask);
  /* before the drop: the last pkt of a frame the drop frees ends its count */
  if (s->tx_direct_chain) tv_link_pin_frames(impl, s);
  tv_drop_sw_pkts(impl, s);
  tv_link_release_frames(s);
  for (uint16_t i = 0; s->st20_frames && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    if (rte_atomic32_read(&frame->refcnt)) frame->link_held = true;
  }
  tv_link_start_drain(impl, s, now, mask, release_tsc);
  notice("%s(%d), the next frame starts on a new epoch\n", __func__, s->idx);
}

/* true for a frame that the dead queue holds on sh_cur and earlier dead queues on each
 * other sh_info: the recovery has no free sh_info to retire sh_cur to */
static bool tv_frames_no_sh_info(struct st_tx_video_session_impl* s, uint8_t down_mask,
                                 uint8_t keep_pins, bool keep_all) {
  for (uint16_t i = 0; !s->tx_no_chain && s->st20_frames && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    if (!frame->sh_cur || !rte_atomic32_read(&frame->refcnt) ||
        tv_frame_find_free_sh_info(frame))
      continue;
    if (down_mask && !(frame->flags & ST_FT_FLAG_RTE_MALLOC) &&
        (keep_all || frame->link_held))
      continue;
    int cur = (int)(frame->sh_cur - frame->sh_info);
    uint16_t holds =
        s->tx_direct_chain + __builtin_popcount(frame->sh_pins[cur] & ~keep_pins);
    if (rte_mbuf_ext_refcnt_read(frame->sh_cur) > holds) return true;
  }
  return false;
}

/* Hands back each frame still held on a TX queue recovery, with the count of
 * tv_frames_hold(). Chain mbufs that the dead queue keeps count on the retired sh_info,
 * which tv_frames_no_sh_info() found. EXT frames held by a down sibling stay held. */
static void tv_recovery_release_frames(struct st_tx_video_session_impl* s,
                                       enum mtl_session_port s_port, uint8_t down_mask,
                                       uint8_t keep_pins, bool keep_all) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++)
    if (!(down_mask & (1 << i))) s->trs_link_fence[i] = 0;
  for (uint16_t i = 0; s->st20_frames && i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];

    for (int j = 0; j < ST_FT_SH_INFO_MAX; j++) {
      frame->sh_pins[j] &= ~(1u << s_port);
      tv_frame_drop_slot_pins(frame, j, ~keep_pins);
    }
    if (!rte_atomic32_read(&frame->refcnt)) continue;
    if (s->tx_direct_chain) rte_mbuf_ext_refcnt_update(frame->sh_cur, -1);
    if (!s->tx_no_chain && rte_mbuf_ext_refcnt_read(frame->sh_cur)) {
      if (down_mask && !(frame->flags & ST_FT_FLAG_RTE_MALLOC) &&
          (keep_all || frame->link_held)) {
        frame->link_held = true;
        continue;
      }
      tv_frame_sh_retire(frame, tv_frame_find_free_sh_info(frame));
    }
    frame->link_held = false;
    tv_frames_put(frame, __func__);
  }
}

/* a recovery that cannot go on ends the session; held: tv_frames_hold() ran */
static int tv_recovery_fail(struct st_tx_video_session_impl* s, bool held, int ret) {
  if (held) tv_frames_unhold(s);
  s->port_user_stats.common.stat_unrecoverable_error++;
  s->active = false;
  if (s->ops.notify_event) s->ops.notify_event(s->ops.priv, ST_EVENT_FATAL_ERROR, NULL);
  return ret;
}

/* the legs a TX queue recovery leaves alone */
struct tv_recovery_legs {
  uint8_t down;       /* other legs whose link is down */
  uint8_t unresynced; /* of those, the ones no link resync has taken yet */
  uint8_t keep_pins;  /* legs whose ring may still hold pkts: this one, pending, down */
};

static void tv_recovery_find_legs(struct mtl_main_impl* impl,
                                  struct st_tx_video_session_impl* s,
                                  enum mtl_session_port s_port,
                                  struct tv_recovery_legs* legs) {
  legs->down = 0;
  legs->unresynced = 0;
  legs->keep_pins = 1u << s_port;
  for (uint8_t i = 0; i < s->ops.num_port; i++) {
    if (s->tx_queue_recovery_pending[i]) legs->keep_pins |= 1u << i;
    if (i == s_port || !s->queue[i] || s->tx_queue_recovery_pending[i]) continue;
    if (!s->tx_link[i].down &&
        !mt_dev_link_down(impl, mt_port_logic2phy(s->port_maps, i)))
      continue;
    legs->down |= 1 << i;
    if (!s->tx_link[i].down || (s->tx_link_resync & (1 << i))) {
      legs->unresynced |= 1 << i;
      if (s->tx_direct_chain) st_tx_video_frame_link_pin(s->trs_frame_started[i], i);
    }
  }
  legs->keep_pins |= legs->down;
}

/* holds the frames, frees the pkts in software and flushes each leg that can flush */
static int tv_recovery_begin(struct mtl_main_impl* impl,
                             struct st_tx_video_session_impl* s,
                             enum mtl_session_port s_port, uint8_t keep_pins) {
  tv_frames_hold(s); /* tv_recovery_release_frames() drops the holds */
  tv_drop_sw_pkts(impl, s);
  /* clean the queue done mbuf */
  mt_txq_done_cleanup(s->queue[s_port]);

  for (uint8_t i = 0; i < s->ops.num_port; i++) {
    /* a leg whose recovery is pending or whose link is down cannot flush its ring */
    if (!s->queue[i] || (keep_pins & (1u << i))) continue;
    struct rte_mbuf* pad = s->pad[i][ST20_PKT_TYPE_NORMAL];
    int ret = pad ? mt_txq_recovery_flush(s->queue[i], pad) : 0;
    if (ret < 0) {
      /* its queue may still hold the frames and the pool mbufs: hand none back */
      err("%s(%d,%d), flush port %u fail %d\n", __func__, s_port, s->idx, i, ret);
      return ret;
    }
  }
  return 0;
}

/* a new queue in place of the dead one, at the rate pad_interval and the RL plan were
 * trained on, which a later retrain of tv_rl_bps() for another session must not change */
static int tv_recovery_requeue(struct mtl_main_impl* impl,
                               struct st_tx_video_session_impl* s,
                               enum mtl_session_port s_port) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  uint64_t trained_bps = tv_queue_bps(s->queue[s_port]);
  /* a queue an RL port left without a rate, as a training fallback does, stays so */
  bool unshaped =
      !trained_bps && mt_if(impl, port)->tx_pacing_way == ST21_TX_PACING_WAY_RL;
  struct mt_txq_flow flow;
  int ret;

  mt_txq_fatal_error(s->queue[s_port]);
  mt_txq_put(s->queue[s_port]);
  s->queue[s_port] = NULL;

  memset(&flow, 0, sizeof(flow));
  flow.bytes_per_sec = tv_rl_bps(s);
  mt_pacing_train_bps_result_search(impl, port, flow.bytes_per_sec, &flow.bytes_per_sec);
  if (trained_bps) flow.bytes_per_sec = trained_bps;
  if (unshaped) flow.bytes_per_sec = 0;
  mt_memcpy(&flow.dip_addr, &s->ops.dip_addr[s_port], MTL_IP_ADDR_LEN);
  flow.dst_port = s->ops.udp_port[s_port];
  s->queue[s_port] = mt_txq_get(impl, port, &flow);
  if (!s->queue[s_port]) {
    err("%s(%d,%d), get new txq fail\n", __func__, s_port, s->idx);
    return -EIO;
  }
  /* for 0 mt_txq_get() leaves the queue's rate: iavf's default or a last user's */
  if (unshaped) {
    ret = mt_txq_set_tx_bps(s->queue[s_port], 0);
    if (ret < 0)
      warn("%s(%d,%d), new queue keeps its rl rate %d, tsc may be capped\n", __func__,
           s_port, s->idx, ret);
  }
  info("%s(%d,%d), new queue_id %u\n", __func__, s_port, s->idx,
       mt_txq_queue_id(s->queue[s_port]));

  uint8_t port_bit = 1u << s_port;
  s->tx_link_stale &= ~port_bit;
  s->tx_link_live &= ~port_bit;
  s->tx_link_short &= ~port_bit;
  s->tx_link_stale_pool[s_port] = NULL;
  return 0;
}

/* the down legs no resync took start their link drain */
static void tv_recovery_drain_down(struct mtl_main_impl* impl,
                                   struct st_tx_video_session_impl* s,
                                   const struct tv_recovery_legs* legs) {
  uint64_t now = mt_get_tsc(impl);

  for (int i = 0; i < s->ops.num_port; i++) {
    if (!(legs->unresynced & (1 << i))) continue;
    s->tx_link[i].down = true;
    s->tx_link[i].tsc = now;
    s->tx_link_resync &= ~(1 << i);
  }
  tv_link_start_drain(impl, s, now, legs->unresynced,
                      tv_link_up_drain_tsc(impl, s, now, legs->keep_pins));
}

static void tv_recovery_end(struct st_tx_video_session_impl* s) {
  s->port_user_stats.common.stat_recoverable_error++;
  if (s->ops.notify_event)
    s->ops.notify_event(s->ops.priv, ST_EVENT_RECOVERY_ERROR, NULL);
}

int tv_queue_fatal_error(struct mtl_main_impl* impl, struct st_tx_video_session_impl* s,
                         enum mtl_session_port s_port) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  bool frame_type = st20_is_frame_type(s->ops.type);
  struct tv_recovery_legs legs;
  int idx = s->idx;
  int ret;

  if (!mt_pmd_is_dpdk_user(impl, port)) {
    err("%s(%d,%d), not dpdk user pmd, nothing to do\n", __func__, s_port, idx);
    if (s->ops.notify_event) s->ops.notify_event(s->ops.priv, ST_EVENT_FATAL_ERROR, NULL);
    return 0;
  }
  if (!s->queue[s_port]) {
    err("%s(%d,%d), no queue\n", __func__, s_port, idx);
    return -EIO;
  }

  /* the holds of a mute first: the recovery may retire the sh_cur they count on */
  tv_mute_put_frames(s);
  tv_recovery_find_legs(impl, s, s_port, &legs);
  ret = tv_recovery_begin(impl, s, s_port, legs.keep_pins);
  if (ret < 0) return tv_recovery_fail(s, true, ret);
  if (frame_type &&
      tv_frames_no_sh_info(s, legs.down, legs.keep_pins, legs.unresynced != 0)) {
    err("%s(%d,%d), dead queues hold a frame on each of its %d sh_info\n", __func__,
        s_port, idx, ST_FT_SH_INFO_MAX);
    return tv_recovery_fail(s, true, -EBUSY);
  }
  ret = tv_recovery_requeue(impl, s, s_port);
  if (ret < 0) return tv_recovery_fail(s, true, ret);
  if (frame_type)
    tv_recovery_release_frames(s, s_port, legs.down, legs.keep_pins,
                               legs.unresynced != 0);
  if (legs.down) tv_recovery_drain_down(impl, s, &legs);

  ret = tv_mempool_renew(impl, s);
  if (ret < 0) {
    err("%s(%d,%d), new mempool fail %d\n", __func__, s_port, idx, ret);
    return tv_recovery_fail(s, false, ret);
  }
  tv_recovery_end(s);
  return 0;
}
