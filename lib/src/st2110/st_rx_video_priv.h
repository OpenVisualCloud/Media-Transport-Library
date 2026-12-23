/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#ifndef _ST_LIB_RX_VIDEO_PRIV_HEAD_H_
#define _ST_LIB_RX_VIDEO_PRIV_HEAD_H_

#include "../datapath/mt_queue.h"
#include "../mt_gpu.h"
#include "../mt_hdr_split.h"
#include "../mt_log.h"
#include "st_rx_video_session.h"

/* a packet step returns the packet's result (0, -errno) when it ends there, or this */
#define RV_PKT_NEXT 1

static inline bool rv_is_st22(const struct st_rx_video_session_impl* s) {
  return s->st22_info != NULL;
}

static inline struct mtl_main_impl* rv_get_impl(struct st_rx_video_session_impl* s) {
  return s->impl;
}

static inline uint16_t rv_queue_id(const struct st_rx_video_session_impl* s,
                                   enum mtl_session_port s_port) {
  return mt_rxq_queue_id(s->rxq[s_port]);
}

/* packets in a row in a wrong slot that show a loss, not a reorder */
#define ST_RX_HDR_SPLIT_SKEW_PKTS (32)

static inline bool rv_is_hdr_split(const struct st_rx_video_session_impl* s) {
  return s->is_hdr_split;
}

static inline bool rv_is_dynamic_ext_frame(const struct st_rx_video_session_impl* s) {
  return s->ops.query_ext_frame != NULL;
}

static inline bool rv_framebuffer_in_gpu_direct_vram(
    const struct st_rx_video_session_impl* s) {
  return s->ops.gpu_direct_framebuffer_in_vram_device_address;
}

static inline void rv_slot_init_frame_size(struct st_rx_video_slot_impl* slot) {
  slot->frame_recv_size = 0;
  slot->pkt_lcore_frame_recv_size = 0;
}

static inline size_t rv_slot_get_frame_size(const struct st_rx_video_slot_impl* slot) {
  return slot->frame_recv_size + slot->pkt_lcore_frame_recv_size;
}

static inline int rv_frames_put(struct st_rx_video_session_impl* s,
                                struct st_frame_trans* frame) {
  const struct st_rx_video_hdr_split_info* hs = &s->hdr_split_info;

  dbg("%s(%d), put frame at %d\n", __func__, s->idx, frame->idx);
  if (hs->gpu_scatter) {
    /* no address before the first packet */
    size_t pos = (uintptr_t)frame->addr - (uintptr_t)hs->slots->frames;
    pos /= hs->slots->frame_stride;
    if (pos < (size_t)s->st20_frames_cnt) mt_gpu_scatter_release(hs->gpu_scatter, pos);
  }
  rte_atomic32_dec(&frame->refcnt);
  if (rv_is_st22(s))
    MT_USDT_ST22_RX_FRAME_PUT(s->parent->idx, s->idx, frame->idx, frame->addr);
  else
    MT_USDT_ST20_RX_FRAME_PUT(s->parent->idx, s->idx, frame->idx, frame->addr);
  return 0;
}

/* st_rx_video_handle.c */
MT_PRIVATE void rv_slots_charge_pending(struct st_rx_video_session_impl* s);
MT_PRIVATE int rv_slice_dma_drop_mbuf(void* priv, struct rte_mbuf* mbuf);
MT_PRIVATE void rv_select_handle_burst(struct st_rx_video_session_impl* s);
MT_PRIVATE int rv_pkt_lcore_func(void* args);
MT_PRIVATE int rvs_tasklet_handler(void* priv);

/* st_rx_video_session.c */
MT_PRIVATE int rv_stop_pcap(struct st_rx_video_session_impl* s,
                            enum mtl_session_port s_port);
MT_PRIVATE int rv_start_pcap(struct st_rx_video_session_impl* s,
                             enum mtl_session_port s_port, uint32_t max_dump_packets,
                             bool sync, struct st_pcap_dump_meta* meta);
MT_PRIVATE int rv_start_pcap_dump(struct st_rx_video_session_impl* s,
                                  uint32_t max_dump_packets, bool sync,
                                  struct st_pcap_dump_meta* meta);
MT_PRIVATE int rv_attach(struct mtl_main_impl* impl, struct st_rx_video_sessions_mgr* mgr,
                         struct st_rx_video_session_impl* s, struct st20_rx_ops* ops,
                         struct st22_rx_ops* st22_ops);
MT_PRIVATE int rv_detach(struct mtl_main_impl* impl, struct st_rx_video_sessions_mgr* mgr,
                         struct st_rx_video_session_impl* s);
MT_PRIVATE int rv_detect_frame(struct st_rx_video_session_impl* s,
                               enum mtl_session_port s_port, uint32_t tmstamp,
                               uint16_t line1_number);
MT_PRIVATE int rv_update_src(struct st_rx_video_sessions_mgr* mgr,
                             struct st_rx_video_session_impl* s,
                             struct st_rx_source_info* src);
MT_PRIVATE int rv_migrate_dma(struct mtl_main_impl* impl,
                              struct st_rx_video_session_impl* s);

/* st_rx_video_hdr_split.c */
MT_PRIVATE bool rv_hdr_split_st2110(struct mtl_main_impl* impl);
MT_PRIVATE bool rv_hdr_split_frame_busy(void* priv, uint32_t frame);
MT_PRIVATE int rv_hdr_split_init(struct mtl_main_impl* impl,
                                 struct st_rx_video_session_impl* s);
/* -EADDRINUSE if an rx queue keeps the slots: the frames are not freed */
MT_PRIVATE int rv_hdr_split_uinit(struct st_rx_video_session_impl* s);
MT_PRIVATE void rv_hdr_split_keep_slots(struct st_rx_video_session_impl* s);
MT_PRIVATE bool rv_hdr_split_bound(struct st_rx_video_session_impl* s,
                                   struct mt_interface* inf);
MT_PRIVATE uint32_t rv_hdr_split_free_slots(struct st_rx_video_session_impl* s);

/* st_rx_video_stats.c */
MT_PRIVATE void rv_stat(struct st_rx_video_sessions_mgr* mgr,
                        struct st_rx_video_session_impl* s);
MT_PRIVATE int rv_sessions_stat(void* priv);

/* st_rx_video_api.c */
MT_PRIVATE int rv_mgr_update(struct st_rx_video_sessions_mgr* mgr);

#endif
