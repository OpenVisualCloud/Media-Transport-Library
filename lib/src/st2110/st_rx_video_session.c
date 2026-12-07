/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "st_rx_video_session.h"

#include <math.h>
#include <rte_random.h>
/* the streaming frame copy and the fences that order it, see rv_frame_memcpy */
#if defined(__SSE2__) && defined(MTL_HAS_RX_VIDEO_NT_STORE)
#define ST_RX_VIDEO_NT_STORE
#include <emmintrin.h>
#endif

#include "../datapath/mt_queue.h"
#include "../mt_handle_guard.h"
#include "../mt_log.h"
#include "../mt_pcap.h"
#include "../mt_ptp.h"
#include "../mt_rtcp.h"
#include "../mt_stat.h"
#include "st_fmt.h"
#include "st_rx_common.h"
#include "st_rx_timing_parser.h"

#ifdef MTL_GPU_DIRECT_ENABLED
#include <mtl_gpu_direct/gpu.h>
#endif /* MTL_GPU_DIRECT_ENABLED */

static void rv_select_handle_burst(struct st_rx_video_session_impl* s);
static int rv_mgr_update(struct st_rx_video_sessions_mgr* mgr);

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

static int rv_detector_init(struct st_rx_video_session_impl* s) {
  struct st_rx_video_detector* detector = &s->detector;
  struct st20_detect_meta* meta = &detector->meta;

  detector->status = ST20_DETECT_STAT_DETECTING;
  detector->bpm = true;
  detector->frame_num = 0;
  detector->single_line = true;
  detector->pkt_per_frame = 0;

  meta->width = 0;
  meta->height = 0;
  meta->fps = ST_FPS_MAX;
  meta->packing = ST20_PACKING_MAX;
  meta->interlaced = false;
  return 0;
}

static void rv_detector_calc_dimension(struct st_rx_video_session_impl* s,
                                       struct st_rx_video_detector* detector,
                                       int max_line_num) {
  struct st20_detect_meta* meta = &detector->meta;

  dbg("%s(%d), interlaced %d, max_line_num %d\n", __func__, s->idx,
      meta->interlaced ? 1 : 0, max_line_num);
  if (meta->interlaced) {
    switch (max_line_num) {
      case 539:
        meta->height = 1080;
        meta->width = 1920;
        break;
      case 239:
        meta->height = 480;
        meta->width = 640;
        break;
      case 359:
        meta->height = 720;
        meta->width = 1280;
        break;
      case 1079:
        meta->height = 2160;
        meta->width = 3840;
        break;
      case 2159:
        meta->height = 4320;
        meta->width = 7680;
        break;
      default:
        err("%s(%d), max_line_num %d\n", __func__, s->idx, max_line_num);
        break;
    }
  } else {
    switch (max_line_num) {
      case 1079:
        meta->height = 1080;
        meta->width = 1920;
        break;
      case 479:
        meta->height = 480;
        meta->width = 640;
        break;
      case 719:
        meta->height = 720;
        meta->width = 1280;
        break;
      case 2159:
        meta->height = 2160;
        meta->width = 3840;
        break;
      case 4319:
        meta->height = 4320;
        meta->width = 7680;
        break;
      default:
        err("%s(%d), max_line_num %d\n", __func__, s->idx, max_line_num);
        break;
    }
  }
}

static void rv_detector_calc_fps(struct st_rx_video_session_impl* s,
                                 struct st_rx_video_detector* detector) {
  struct st20_detect_meta* meta = &detector->meta;
  int d0 = detector->rtp_tm[1] - detector->rtp_tm[0];
  int d1 = detector->rtp_tm[2] - detector->rtp_tm[1];

  if (abs(d0 - d1) <= 1) {
    dbg("%s(%d), d0 = %d, d1 = %d\n", __func__, s->idx, d0, d1);
    switch (d0) {
      case 750:
        meta->fps = ST_FPS_P120;
        return;
      case 751:
        meta->fps = ST_FPS_P119_88;
        return;
      case 900:
        meta->fps = ST_FPS_P100;
        return;
      case 1500:
        meta->fps = ST_FPS_P60;
        return;
      case 1501:
      case 1502:
        meta->fps = ST_FPS_P59_94;
        return;
      case 1800:
        meta->fps = ST_FPS_P50;
        return;
      case 3000:
        meta->fps = ST_FPS_P30;
        return;
      case 3003:
        meta->fps = ST_FPS_P29_97;
        return;
      case 3600:
        meta->fps = ST_FPS_P25;
        return;
      case 3750:
        meta->fps = ST_FPS_P24;
        return;
      case 3753:
      case 3754:
        meta->fps = ST_FPS_P23_98;
        return;
      default:
        err("%s(%d), err d0 %d d1 %d\n", __func__, s->idx, d0, d1);
        break;
    }
  } else {
    err("%s(%d), err d0 %d d1 %d\n", __func__, s->idx, d0, d1);
  }
}

static void rv_detector_calc_n_packet(struct st_rx_video_session_impl* s,
                                      struct st_rx_video_detector* detector) {
  int total0 = detector->pkt_num[1] - detector->pkt_num[0];
  int total1 = detector->pkt_num[2] - detector->pkt_num[1];

  if (total0 == total1) {
    detector->pkt_per_frame = total0;
  } else {
    err("%s(%d), err total0 %d total1 %d\n", __func__, s->idx, total0, total1);
  }
}

static void rv_detector_calc_packing(struct st_rx_video_detector* detector) {
  struct st20_detect_meta* meta = &detector->meta;

  if (detector->bpm)
    meta->packing = ST20_PACKING_BPM;
  else if (detector->single_line)
    meta->packing = ST20_PACKING_GPM_SL;
  else
    meta->packing = ST20_PACKING_GPM;
}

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

static struct st_frame_trans* rv_frames_get(struct st_rx_video_session_impl* s) {
  struct st_frame_trans* st20_frame;

  for (int i = 0; i < s->st20_frames_cnt; i++) {
    st20_frame = &s->st20_frames[i];

    if (0 == rte_atomic32_read(&st20_frame->refcnt)) {
      dbg("%s(%d), find frame at %d\n", __func__, s->idx, i);
      rte_atomic32_inc(&st20_frame->refcnt);
      return st20_frame;
    }
  }

  dbg("%s(%d), no free frame\n", __func__, s->idx);
  return NULL;
}

static int rv_frames_put(struct st_rx_video_session_impl* s,
                         struct st_frame_trans* frame) {
  MTL_MAY_UNUSED(s);
  dbg("%s(%d), put frame at %d\n", __func__, s->idx, frame->idx);
  rte_atomic32_dec(&frame->refcnt);
  if (rv_is_st22(s))
    MT_USDT_ST22_RX_FRAME_PUT(s->parent->idx, s->idx, frame->idx, frame->addr);
  else
    MT_USDT_ST20_RX_FRAME_PUT(s->parent->idx, s->idx, frame->idx, frame->addr);
  return 0;
}

static int rv_uinit_hdr_split_frame(struct st_rx_video_session_impl* s) {
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    if (s->hdr_split_info[i].frames) {
      if (!s->ops.ext_frames) mt_rte_free(s->hdr_split_info[i].frames);
      s->hdr_split_info[i].frames = NULL;
    }
  }

  return 0;
}

static int rv_init_hdr_split_frame(struct st_rx_video_session_impl* s) {
  int num_port = s->ops.num_port;
  int idx = s->idx;
  size_t frame_size = s->st20_frame_size;
  int soc_id;
  uint32_t mbufs_per_frame;
  uint32_t mbufs_total;

  mbufs_per_frame = frame_size / ST_VIDEO_BPM_SIZE;
  if (frame_size % ST_VIDEO_BPM_SIZE) mbufs_per_frame++;
  mbufs_total = mbufs_per_frame * s->st20_frames_cnt;
  /* extra mbufs since frame may not start from zero pos */
  mbufs_total += (mbufs_per_frame - 1);

  for (int i = 0; i < num_port; i++) {
    soc_id = s->socket_id;
    size_t frames_size = mbufs_total * ST_VIDEO_BPM_SIZE;

    if (s->hdr_split_info[i].frames) {
      err("%s(%d, %d), frames malloc already\n", __func__, idx, i);
      return -EIO;
    }

    /* more extra space since rte_mbuf_data_iova_default has offset */
    size_t malloc_size = frames_size + 4096;
    void* frames;
    rte_iova_t frames_iova;

    if (s->ops.ext_frames) {
      struct st20_ext_frame* ext_frame = &s->ops.ext_frames[i];
      frames = ext_frame->buf_addr;
      if (!frames) {
        err("%s(%d, %d), NULL frame for ext frames\n", __func__, idx, i);
        rv_uinit_hdr_split_frame(s);
        return -EIO;
      }
      frames_iova = ext_frame->buf_iova;
      if (!frames_iova) {
        err("%s(%d, %d), no iova for ext frames\n", __func__, idx, i);
        rv_uinit_hdr_split_frame(s);
        return -EIO;
      }
      if (ext_frame->buf_len < malloc_size) {
        err("%s(%d, %d), ext frames size too small, need %" PRIu64 " but only %" PRIu64
            "\n",
            __func__, idx, i, malloc_size, ext_frame->buf_len);
        rv_uinit_hdr_split_frame(s);
        return -EIO;
      }
    } else {
      frames = mt_rte_zmalloc_socket(malloc_size, soc_id);
      if (!frames) {
        err("%s(%d), frames malloc fail for %d, mbufs_total %u\n", __func__, idx, i,
            mbufs_total);
        rv_uinit_hdr_split_frame(s);
        return -ENOMEM;
      }
      frames_iova = rte_malloc_virt2iova(frames);
    }
    s->hdr_split_info[i].frames = frames;
    s->hdr_split_info[i].frames_iova = frames_iova;
    s->hdr_split_info[i].frames_size = frames_size;
    s->hdr_split_info[i].mbufs_per_frame = mbufs_per_frame;
    s->hdr_split_info[i].mbufs_total = mbufs_total;
    info("%s(%d,%d), frames (%p-%p), mbufs_total %u, iova %" PRIx64 "\n", __func__, idx,
         i, frames, frames + frames_size, mbufs_total, s->hdr_split_info[i].frames_iova);
  }

  return 0;
}

static int rv_frames_free(struct st_rx_video_session_impl* s) {
  if (s->st20_frames) {
    struct st_frame_trans* frame;
    for (int i = 0; i < s->st20_frames_cnt; i++) {
      frame = &s->st20_frames[i];
      st_frame_trans_uinit(frame, s->ops.gpu_context);
    }
    mt_rte_free(s->st20_frames);
    s->st20_frames = NULL;
  }

  rv_uinit_hdr_split_frame(s);

  dbg("%s(%d), succ\n", __func__, s->idx);
  return 0;
}

static rte_iova_t rv_frame_get_offset_iova(struct st_rx_video_session_impl* s,
                                           struct st_frame_trans* frame_info,
                                           size_t offset) {
  if (frame_info->page_table_len == 0) return frame_info->iova + offset;
  void* addr = RTE_PTR_ADD(frame_info->addr, offset);
  struct st_page_info* page;
  for (uint16_t i = 0; i < frame_info->page_table_len; i++) {
    page = &frame_info->page_table[i];
    if (addr >= page->addr && addr < RTE_PTR_ADD(page->addr, page->len))
      return page->iova + RTE_PTR_DIFF(addr, page->addr);
  }

  err("%s(%d,%d), offset %" PRIu64 " get iova fail\n", __func__, s->idx, frame_info->idx,
      offset);
  return MTL_BAD_IOVA;
}

static inline bool rv_frame_payload_cross_page(struct st_rx_video_session_impl* s,
                                               struct st_frame_trans* frame_info,
                                               size_t offset, size_t len) {
  if (frame_info->page_table_len == 0) return false;
  return ((rv_frame_get_offset_iova(s, frame_info, offset + len - 1) -
           rv_frame_get_offset_iova(s, frame_info, offset)) != len - 1);
}

/* the frame's buffer: none for header split and dynamic ext frames, the app's ext frame,
 * or a malloc; and its user meta buffer */
static int rv_frame_alloc(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s,
                          struct st_frame_trans* st20_frame, size_t size) {
  int soc_id = s->socket_id;
  int idx = s->idx;
  int i = st20_frame->idx;
  void* frame;
  int ret;

  if (rv_is_hdr_split(s)) { /* leave to zero for hdr split */
    st20_frame->iova = 0;
    st20_frame->addr = NULL;
    st20_frame->flags = 0;
  } else if (s->ops.ext_frames) {
    frame = s->ops.ext_frames[i].buf_addr;
    if (!frame) {
      err("%s(%d), no external framebuffer\n", __func__, idx);
      return -EIO;
    }
    rte_iova_t frame_iova = s->ops.ext_frames[i].buf_iova;
    if (frame_iova == MTL_BAD_IOVA || frame_iova == 0) {
      err("%s(%d), external framebuffer not mapped to iova\n", __func__, idx);
      return -EIO;
    }
    if (s->ops.ext_frames[i].buf_len < size) {
      err("%s(%d), external framebuffer %d size %" PRIu64 " < %" PRIu64 "\n", __func__,
          idx, i, s->ops.ext_frames[i].buf_len, size);
      return -EIO;
    }
    st20_frame->addr = frame;
    st20_frame->iova = frame_iova;
    st20_frame->flags = ST_FT_FLAG_EXT;
    info("%s(%d), attach external frame %d, addr %p, iova %" PRIu64 "\n", __func__, idx,
         i, frame, frame_iova);
  } else if (rv_is_dynamic_ext_frame(s)) {
    st20_frame->iova = 0; /* detect later */
    st20_frame->addr = NULL;
    st20_frame->flags = 0;
  } else {
#ifdef MTL_GPU_DIRECT_ENABLED
    if (rv_framebuffer_in_gpu_direct_vram(s)) {
      info("%s: using GPU direct feature.\n", __func__);
      GpuContext* gpu = s->ops.gpu_context;
      ret = gpu_allocate_shared_buffer(gpu, &frame, size);
      if (ret < 0) {
        err("%s: failed to allocate GPU memory on vram. ret: %d\n", __func__, ret);
        return -ENOMEM;
      }
    } else
#endif /* MTL_GPU_DIRECT_ENABLED */
      frame = mt_rte_zmalloc_socket(size, soc_id);

    if (!frame) {
      err("%s(%d), frame malloc %" PRIu64 " fail for %d\n", __func__, idx, size, i);
      return -ENOMEM;
    }

    if (rv_framebuffer_in_gpu_direct_vram(s)) {
      st20_frame->flags = ST_FT_FLAG_GPU_MALLOC;
    } else {
      st20_frame->flags = ST_FT_FLAG_RTE_MALLOC;
      st20_frame->iova = rte_malloc_virt2iova(frame);
    }

    st20_frame->addr = frame;

    if (impl->iova_mode == RTE_IOVA_PA && s->dma_dev) {
      ret = st_frame_trans_init_page_table(st20_frame, s->st20_fb_size, s->socket_id,
                                           s->idx);
      if (ret < 0) return ret;
    }
  }

  /* init user meta */
  st20_frame->user_meta_buffer_size =
      impl->pkt_udp_suggest_max_size - sizeof(struct st20_rfc4175_rtp_hdr);
  st20_frame->user_meta =
      mt_rte_zmalloc_socket(st20_frame->user_meta_buffer_size, soc_id);
  if (!st20_frame->user_meta) {
    err("%s(%d), user_meta malloc %" PRIu64 " fail at %d\n", __func__, idx,
        st20_frame->user_meta_buffer_size, i);
    return -ENOMEM;
  }
  return 0;
}

/* every frame back in the pool, without user meta */
static void rv_frames_reset(struct st_rx_video_session_impl* s) {
  if (!s->st20_frames) return;
  for (int i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* frame = &s->st20_frames[i];
    rte_atomic32_set(&frame->refcnt, 0);
    frame->user_meta_data_size = 0;
  }
}

static int rv_frames_alloc(struct mtl_main_impl* impl,
                           struct st_rx_video_session_impl* s) {
  int soc_id = s->socket_id;
  int idx = s->idx;
  size_t size = s->st20_uframe_size ? s->st20_uframe_size : s->st20_fb_size;
  int ret;

  s->st20_frames =
      mt_rte_zmalloc_socket(sizeof(*s->st20_frames) * s->st20_frames_cnt, soc_id);
  if (!s->st20_frames) {
    err("%s(%d), st20_frames alloc fail\n", __func__, idx);
    return -ENOMEM;
  }

  for (int i = 0; i < s->st20_frames_cnt; i++) s->st20_frames[i].idx = i;
  rv_frames_reset(s);

  if (rv_is_hdr_split(s)) {
    ret = rv_init_hdr_split_frame(s);
    if (ret < 0) {
      rv_frames_free(s);
      return ret;
    }
  }

  for (int i = 0; i < s->st20_frames_cnt; i++) {
    ret = rv_frame_alloc(impl, s, &s->st20_frames[i], size);
    if (ret < 0) {
      rv_frames_free(s);
      return ret;
    }
  }

  dbg("%s(%d), succ\n", __func__, idx);
  return 0;
}

static int rv_free_rtps(struct st_rx_video_session_impl* s) {
  if (s->rtps_ring) {
    mt_ring_dequeue_clean(s->rtps_ring);
    rte_ring_free(s->rtps_ring);
    s->rtps_ring = NULL;
  }

  return 0;
}

static int rv_alloc_rtps(struct st_rx_video_sessions_mgr* mgr,
                         struct st_rx_video_session_impl* s) {
  char ring_name[32];
  struct rte_ring* ring;
  unsigned int flags, count;
  int mgr_idx = mgr->idx, idx = s->idx;

  snprintf(ring_name, 32, "%sM%dS%d_RTP", ST_RX_VIDEO_PREFIX, mgr_idx, idx);
  flags = RING_F_SP_ENQ | RING_F_SC_DEQ; /* single-producer and single-consumer */
  count = s->ops.rtp_ring_size;
  if (count <= 0) {
    err("%s(%d,%d), invalid rtp_ring_size %d\n", __func__, mgr_idx, idx, count);
    return -ENOMEM;
  }
  ring = rte_ring_create(ring_name, count, s->socket_id, flags);
  if (!ring) {
    err("%s(%d,%d), rte_ring_create fail\n", __func__, mgr_idx, idx);
    return -ENOMEM;
  }
  s->rtps_ring = ring;
  info("%s(%d,%d), rtp_ring_size %d\n", __func__, mgr_idx, idx, count);
  return 0;
}

#ifdef ST_HAS_DPDK_HDR_SPLIT
/* run within the context of receiver lcore */
static int rv_hdr_split_mbuf_cb(void* priv, struct rte_eth_hdrs_mbuf* mbuf) {
  struct st_rx_video_session_impl* s = priv;
  struct st_rx_video_hdr_split_info* hdr_split = &s->hdr_split_info[MTL_SESSION_PORT_P];
  uint32_t alloc_idx = hdr_split->mbuf_alloc_idx;
  uint32_t cur_frame_mbuf_idx = hdr_split->cur_frame_mbuf_idx;

  if (cur_frame_mbuf_idx) {
    uint32_t next_frame_start_idx = cur_frame_mbuf_idx + hdr_split->mbufs_per_frame;

    if (alloc_idx == next_frame_start_idx) {
      /* start of next frame, reset if remaining frame space is capable one frame */
      if ((alloc_idx + hdr_split->mbufs_per_frame) >= hdr_split->mbufs_total) {
        dbg("%s(%d), idx reset at idx %u, cur_frame_mbuf_idx %u\n", __func__, s->idx,
            alloc_idx, cur_frame_mbuf_idx);
        /* notify for mismatch frame address */
        if (cur_frame_mbuf_idx % hdr_split->mbufs_per_frame) {
          dbg("%s(%d), idx reset for mismatch frame at idx %u, cur_frame_mbuf_idx %u\n",
              __func__, s->idx, alloc_idx, cur_frame_mbuf_idx);
        }
        alloc_idx = 0;
      }
    }
  } else { /* warm up mbuf stage */
    uint32_t remaining_mbufs = hdr_split->mbufs_total - alloc_idx;
    if (remaining_mbufs < hdr_split->mbufs_per_frame) {
      /* all mbuf ready, start from zero */
      info("%s(%d), alloc idx reset at %u as pool ready\n", __func__, s->idx, alloc_idx);
      alloc_idx = 0;
      hdr_split->mbuf_pool_ready = true;
    }
  }

  mbuf->buf_addr = hdr_split->frames + alloc_idx * ST_VIDEO_BPM_SIZE;
  mbuf->buf_iova = hdr_split->frames_iova + alloc_idx * ST_VIDEO_BPM_SIZE;
  dbg("%s(%d), mbuf alloc idx %u, buf %p\n", __func__, s->idx, alloc_idx, mbuf->buf_addr);

  /* point to next alloc_idx */
  alloc_idx++;
  if (alloc_idx >= hdr_split->mbufs_total) {
    /* only happen if cur_frame_mbuf_idx not get updated since imiss */
    err("%s(%d), alloc idx %u(%p) reset as it reach end %u\n", __func__, s->idx,
        alloc_idx, mbuf->buf_addr, hdr_split->mbufs_total);
    alloc_idx = 0;
    hdr_split->mbuf_pool_ready = true;
  }
  hdr_split->mbuf_alloc_idx = alloc_idx;

  return 0;
}
#endif

static inline void rv_slot_init_frame_size(struct st_rx_video_slot_impl* slot) {
  slot->frame_recv_size = 0;
  slot->pkt_lcore_frame_recv_size = 0;
}

static inline size_t rv_slot_get_frame_size(const struct st_rx_video_slot_impl* slot) {
  return slot->frame_recv_size + slot->pkt_lcore_frame_recv_size;
}

static __rte_always_inline void rv_slot_add_frame_size(struct st_rx_video_slot_impl* slot,
                                                       size_t size) {
  slot->frame_recv_size += size;
}

static __rte_always_inline void rv_slot_pkt_lcore_add_frame_size(
    struct st_rx_video_slot_impl* slot, size_t size) {
  slot->pkt_lcore_frame_recv_size += size;
}

static int rv_session_bind(struct st_rx_video_sessions_mgr* mgr,
                           struct st_rx_video_session_impl* s, int idx) {
  s->idx = idx;
  s->parent = mgr;
  return 0;
}

static int rv_slots_uinit(struct st_rx_video_session_impl* s) {
  struct st_rx_video_slot_impl* slot;

  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++) {
    slot = &s->slots[i];
    if (slot->frame_bitmap) {
      mt_rte_free(slot->frame_bitmap);
      slot->frame_bitmap = NULL;
    }
    if (slot->slice_info) {
      mt_rte_free(slot->slice_info);
      slot->slice_info = NULL;
    }
    if (slot->frame) {
      rv_frames_put(s, slot->frame);
      slot->frame = NULL;
    }
  }

  dbg("%s(%d), succ\n", __func__, s->idx);
  return 0;
}

static int rv_slots_init(struct st_rx_video_session_impl* s) {
  int soc_id = s->socket_id;
  int idx = s->idx;
  size_t bitmap_size = s->st20_frame_bitmap_size;
  struct st_rx_video_slot_impl* slot;
  uint8_t* frame_bitmap;
  struct st_rx_video_slot_slice_info* slice_info;
  enum st20_type type = s->ops.type;

  /* init slot */
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++) {
    slot = &s->slots[i];

    slot->idx = i;
    slot->frame = NULL;
    rv_slot_init_frame_size(slot);
    slot->pkts_received = 0;
    slot->tmstamp = -1;
    slot->seq_id_got = false;
    frame_bitmap = mt_rte_zmalloc_socket(bitmap_size, soc_id);
    if (!frame_bitmap) {
      err("%s(%d), bitmap malloc %" PRIu64 " fail\n", __func__, idx, bitmap_size);
      return -ENOMEM;
    }
    slot->frame_bitmap = frame_bitmap;

    if (ST20_TYPE_SLICE_LEVEL == type) {
      slice_info = mt_rte_zmalloc_socket(sizeof(*slice_info), soc_id);
      if (!slice_info) {
        err("%s(%d), slice malloc fail\n", __func__, idx);
        return -ENOMEM;
      }
      slot->slice_info = slice_info;
    }
  }
  s->slot_idx = -1;

  if (s->ops.flags & ST20_RX_FLAG_ENABLE_RTCP)
    s->slot_max = ST_RX_VIDEO_RTCP_SLOT_NUM;
  else if (s->ops.num_port > 1)
    s->slot_max = ST_RX_VIDEO_REDUNDANT_SLOT_NUM;
  else
    s->slot_max = 1;

  if (s->slot_max > ST_VIDEO_RX_REC_NUM_OFO) {
    err("%s(%d), slot_max %d exceed max %d\n", __func__, idx, s->slot_max,
        ST_VIDEO_RX_REC_NUM_OFO);
    return -EINVAL;
  }

  dbg("%s(%d), succ\n", __func__, idx);
  return 0;
}

static inline int rv_st20_notify_frame_ready(struct st_rx_video_session_impl* s,
                                             void* frame,
                                             struct st20_rx_frame_meta* meta) {
  int ret;
  uint64_t tsc_start = 0;
  bool time_measure = mt_sessions_time_measure(s->impl);

  if (time_measure) tsc_start = mt_get_tsc(s->impl);
  ret = s->ops.notify_frame_ready(s->ops.priv, frame, meta);
  if (time_measure) {
    uint32_t delta_us = (mt_get_tsc(s->impl) - tsc_start) / NS_PER_US;
    s->stat_max_notify_frame_us = RTE_MAX(s->stat_max_notify_frame_us, delta_us);
  }

  return ret;
}

static inline int rv_st22_notify_frame_ready(struct st_rx_video_session_impl* s,
                                             void* frame,
                                             struct st22_rx_frame_meta* meta) {
  int ret;
  uint64_t tsc_start = 0;
  struct st22_rx_video_info* st22_info = s->st22_info;
  bool time_measure = mt_sessions_time_measure(s->impl);

  if (time_measure) tsc_start = mt_get_tsc(s->impl);
  ret = st22_info->notify_frame_ready(s->ops.priv, frame, meta);
  if (time_measure) {
    uint32_t delta_us = (mt_get_tsc(s->impl) - tsc_start) / NS_PER_US;
    s->stat_max_notify_frame_us = RTE_MAX(s->stat_max_notify_frame_us, delta_us);
  }

  return ret;
}

static int rv_usdt_dump_frame(struct mtl_main_impl* impl,
                              struct st_rx_video_session_impl* s,
                              struct st_frame_trans* frame) {
  struct st_rx_video_sessions_mgr* mgr = s->parent;
  int idx = s->idx;
  int fd;
  char usdt_dump_path[64];
  struct st20_rx_ops* ops = &s->ops;
  uint64_t tsc_s = mt_get_tsc(impl);

  snprintf(usdt_dump_path, sizeof(usdt_dump_path),
           "imtl_usdt_st20rx_m%ds%d_%d_%d_XXXXXX.yuv", mgr->idx, idx, ops->width,
           ops->height);
  fd = mt_mkstemps(usdt_dump_path, strlen(".yuv"));
  if (fd < 0) {
    err("%s(%d), mkstemps %s fail %d\n", __func__, idx, usdt_dump_path, fd);
    return fd;
  }

  /* write frame to dump file */
  ssize_t n = write(fd, frame->addr, s->st20_frame_size);
  if ((size_t)n != s->st20_frame_size) {
    warn("%s(%d), write fail %" PRIu64 "\n", __func__, idx, n);
  } else {
    MT_USDT_ST20_RX_FRAME_DUMP(mgr->idx, s->idx, usdt_dump_path, frame->addr, n);
  }

  info("%s(%d), write %" PRIu64 " to %s(fd:%d), time %fms\n", __func__, idx, n,
       usdt_dump_path, fd, (float)(mt_get_tsc(impl) - tsc_s) / NS_PER_MS);
  close(fd);
  return 0;
}

static int rv_st22_usdt_dump_frame(struct mtl_main_impl* impl,
                                   struct st_rx_video_session_impl* s,
                                   struct st_frame_trans* frame, size_t size) {
  struct st_rx_video_sessions_mgr* mgr = s->parent;
  int idx = s->idx;
  int fd;
  char usdt_dump_path[64];
  struct st20_rx_ops* ops = &s->ops;
  uint64_t tsc_s = mt_get_tsc(impl);

  snprintf(usdt_dump_path, sizeof(usdt_dump_path),
           "imtl_usdt_st22rx_m%ds%d_%d_%d_XXXXXX.raw", mgr->idx, idx, ops->width,
           ops->height);
  fd = mt_mkstemps(usdt_dump_path, strlen(".raw"));
  if (fd < 0) {
    err("%s(%d), mkstemps %s fail %d\n", __func__, idx, usdt_dump_path, fd);
    return fd;
  }

  /* write frame to dump file */
  ssize_t n = write(fd, frame->addr, size);
  if ((size_t)n != size) {
    warn("%s(%d), write fail %" PRIu64 "\n", __func__, idx, n);
  } else {
    MT_USDT_ST22_RX_FRAME_DUMP(mgr->idx, s->idx, usdt_dump_path, frame->addr, n);
  }

  info("%s(%d), write %" PRIu64 " to %s(fd:%d), time %fms\n", __func__, idx, n,
       usdt_dump_path, fd, (float)(mt_get_tsc(impl) - tsc_s) / NS_PER_MS);
  close(fd);
  return 0;
}

/* Charge each port the frame's reception deficit at finalisation.
 * expected = pkts_received + all-port holes; stat_lost_packets stays the
 * sum of the per-port deficits. A port whose link is down receives nothing
 * and is a dead wire (counted via frames_partial), not charged phantom
 * per-packet loss. A link-up port that fell short missed those packets and
 * is charged the full deficit. */
static void rv_slot_charge_loss(struct st_rx_video_session_impl* s,
                                struct st_rx_video_slot_impl* slot, uint32_t expected) {
  struct mtl_main_impl* impl = s->impl;
  for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
    uint32_t recv = slot->pkts_recv_per_port[s_port];
    enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
    if (mt_if_port_is_down(impl, port)) continue;
    if (expected <= recv) continue;
    uint32_t deficit = expected - recv;
    s->port_user_stats.common.port[s_port].lost_packets += deficit;
    s->port_user_stats.common.stat_lost_packets += deficit;
  }
}

/* charges the loss a complete frame deferred while its late redundant twins could land */
static void rv_slot_charge_pending(struct st_rx_video_session_impl* s,
                                   struct st_rx_video_slot_impl* slot) {
  if (!slot->loss_pending) return;
  rv_slot_charge_loss(s, slot, slot->pkts_received);
  slot->loss_pending = false;
}

/* Charge every slot still holding a deferred deficit at end-of-stream (detach),
 * so frames completed-but-port-short are not dropped by the recycle-triggered
 * accounting model. Clears loss_pending so a re-attach cannot re-charge. */
static void rv_slots_charge_pending(struct st_rx_video_session_impl* s) {
  for (int i = 0; i < s->slot_max; i++) rv_slot_charge_pending(s, &s->slots[i]);
}

static void rv_slot_put_frame(struct st_rx_video_session_impl* s,
                              struct st_rx_video_slot_impl* slot) {
  rv_frames_put(s, slot->frame);
  slot->frame = NULL;
}

static void rv_frame_field_stat(struct st_rx_video_session_impl* s,
                                struct st_rx_video_slot_impl* slot) {
  if (!s->ops.interlaced) return;
  if (slot->second_field)
    s->port_user_stats.stat_interlace_second_field++;
  else
    s->port_user_stats.stat_interlace_first_field++;
}

/* true for one frame in every 5s while the usdt frame dump probe is attached */
static bool rv_frame_dump_due(struct st_rx_video_session_impl* s, bool dump_attached) {
  if (!dump_attached) {
    s->usdt_frame_cnt = 0;
    return false;
  }
  int period = (int)(st_frame_rate(s->ops.fps) * 5);
  bool due = (s->usdt_frame_cnt % period) == (period / 2);
  s->usdt_frame_cnt++;
  return due;
}

/* a complete frame: counts per port whether it alone got every packet; the loss of the
 * port that did not is charged when the slot opens its next frame */
static void rv_frame_ready(struct st_rx_video_session_impl* s,
                           struct st_rx_video_slot_impl* slot, int num_port) {
  slot->loss_pending = true;
  for (int s_port = 0; s_port < num_port; s_port++) {
    if (slot->pkts_recv_per_port[s_port] >= slot->pkts_received)
      s->port_user_stats.common.port[s_port].frames++;
    else
      s->port_user_stats.frames_partial[s_port]++;
  }
}

/* counts an incomplete frame and the packets it misses, and charges each port its loss */
static void rv_frame_incomplete(struct st_rx_video_session_impl* s,
                                struct st_rx_video_slot_impl* slot, int miss_pkts) {
  s->port_user_stats.stat_frames_incomplete++;
  if (miss_pkts > 0) s->port_user_stats.common.stat_pkts_unrecovered += miss_pkts;
  rv_slot_charge_loss(s, slot,
                      slot->pkts_received + (miss_pkts > 0 ? (uint32_t)miss_pkts : 0));
  rte_atomic32_inc(&s->cbs_incomplete_frame_cnt);
}

static void rv_frame_update_trs(struct st_rx_video_session_impl* s, uint32_t pkts_total) {
  double reactive = 1080.0 / 1125.0;
  s->trs = s->frame_time * reactive / pkts_total;
}

/* fills the meta the app gets, with the timing parser's result of each port */
static void rv_st20_frame_meta(struct st_rx_video_session_impl* s,
                               struct st_rx_video_slot_impl* slot) {
  struct st20_rx_ops* ops = &s->ops;
  struct st20_rx_frame_meta* meta = &slot->meta;
  struct st_frame_trans* frame = slot->frame;

  if (s->enable_timing_parser) {
    for (int s_port = 0; s_port < ops->num_port; s_port++) {
      struct st_rv_tp_slot* tp_slot = &s->tp->slots[slot->idx][s_port];
      rv_tp_slot_parse_result(s, s_port, tp_slot, slot->second_field);
      if (s->enable_timing_parser_meta) {
        meta->tp[s_port] = &tp_slot->meta;
      }
    }
  }

  meta->width = ops->width;
  meta->height = ops->height;
  meta->fmt = ops->fmt;
  meta->fps = ops->fps;
  meta->tfmt = ST10_TIMESTAMP_FMT_MEDIA_CLK;
  meta->timestamp = slot->tmstamp;
  meta->timestamp_first_pkt = slot->timestamp_first_pkt;
  /* calculate FPT */
  uint64_t epochs = (uint64_t)((double)meta->timestamp_first_pkt / s->frame_time);
  uint64_t epoch_tmstamp = (uint64_t)((double)epochs * s->frame_time);
  double fpt_delta = (double)meta->timestamp_first_pkt - (double)epoch_tmstamp;
  dbg("%s(%d): fpt_delta %f\n", __func__, s->idx, fpt_delta);
  meta->fpt = (int64_t)fpt_delta;
  meta->timestamp_last_pkt = mtl_ptp_read_time(rv_get_impl(s));
  meta->second_field = slot->second_field;
  meta->frame_total_size = s->st20_frame_size;
  meta->uframe_total_size = s->st20_uframe_size;
  meta->frame_recv_size = rv_slot_get_frame_size(slot);
  meta->pkts_total = slot->pkts_received;
  for (enum mtl_session_port s_port = MTL_SESSION_PORT_P; s_port < MTL_SESSION_PORT_MAX;
       s_port++) {
    meta->pkts_recv[s_port] = slot->pkts_recv_per_port[s_port];
  }
  meta->rtp_timestamp = slot->tmstamp;

  if (frame->user_meta_data_size) {
    meta->user_meta_size = frame->user_meta_data_size;
    meta->user_meta = frame->user_meta;
  } else {
    meta->user_meta_size = 0;
    meta->user_meta = NULL;
  }
}

/* complete, or reconstructed when neither port got every packet */
static enum st_frame_status rv_st20_frame_status(struct st_rx_video_session_impl* s,
                                                 struct st_rx_video_slot_impl* slot) {
  if ((s->ops.num_port > 1) &&
      (slot->pkts_recv_per_port[MTL_SESSION_PORT_P] < slot->pkts_received) &&
      (slot->pkts_recv_per_port[MTL_SESSION_PORT_R] < slot->pkts_received))
    return ST_FRAME_STATUS_RECONSTRUCTED;
  return ST_FRAME_STATUS_COMPLETE;
}

/* counted against the last complete frame, or estimated from the payload per packet
 * until one completes */
static int rv_st20_frame_miss_pkts(struct st_rx_video_session_impl* s,
                                   struct st_rx_video_slot_impl* slot) {
  size_t frame_recv_size = slot->meta.frame_recv_size;

  if (s->st20_frame_pkts > slot->pkts_received)
    return (int)(s->st20_frame_pkts - slot->pkts_received);
  if (!frame_recv_size) return 0;
  float bytes_per_pkt = (float)frame_recv_size / (float)slot->pkts_received;
  return (int)((float)(s->st20_frame_size - frame_recv_size) / bytes_per_pkt);
}

/* ends the slot's frame: the app gets it complete, or incomplete if it asked */
static void rv_st20_frame_deliver(struct st_rx_video_session_impl* s,
                                  struct st_rx_video_slot_impl* slot) {
  struct st20_rx_frame_meta* meta = &slot->meta;
  struct st_frame_trans* frame = slot->frame;

#ifdef ST_RX_VIDEO_NT_STORE
  /* order the streaming stores in rv_frame_memcpy before the app reads them */
  _mm_sfence();
#endif
  rv_st20_frame_meta(s, slot);
  rv_frame_field_stat(s, slot);
  MT_USDT_ST20_RX_FRAME_AVAILABLE(s->parent->idx, s->idx, frame->idx, frame->addr,
                                  slot->tmstamp, meta->frame_recv_size);
  if (rv_frame_dump_due(s, MT_USDT_ST20_RX_FRAME_DUMP_ENABLED()))
    rv_usdt_dump_frame(s->impl, s, frame);

  if (meta->frame_recv_size >= s->st20_frame_size) {
    meta->status = rv_st20_frame_status(s, slot);
    rte_atomic32_inc(&s->stat_frames_received);
    /* both ports whatever num_port is, so a one-port session counts R partial */
    rv_frame_ready(s, slot, MTL_SESSION_PORT_MAX);
    int ret = rv_st20_notify_frame_ready(s, frame->addr, meta);
    if (ret < 0) {
      err("%s(%d), notify_frame_ready fail %d\n", __func__, s->idx, ret);
      rv_slot_put_frame(s, slot);
    }
    rv_frame_update_trs(s, meta->pkts_total);
    s->st20_frame_pkts = meta->pkts_total;
    return;
  }

  dbg("%s(%d): frame_recv_size %" PRIu64 ", frame_total_size %" PRIu64 ", tmstamp %ld\n",
      __func__, s->idx, meta->frame_recv_size, meta->frame_total_size, slot->tmstamp);
  MT_USDT_ST20_RX_FRAME_INCOMPLETE(s->parent->idx, s->idx, frame->idx, slot->tmstamp,
                                   meta->frame_recv_size, s->st20_frame_size);
  meta->status = ST_FRAME_STATUS_CORRUPTED;
  rv_frame_incomplete(s, slot, rv_st20_frame_miss_pkts(s, slot));
  if (s->ops.flags & ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME)
    rv_st20_notify_frame_ready(s, frame->addr, meta);
  else
    rv_slot_put_frame(s, slot);
}

static void rv_st22_frame_meta(struct st_rx_video_slot_impl* slot,
                               enum st_frame_status status) {
  struct st22_rx_frame_meta* meta = &slot->st22_meta;

  meta->second_field = slot->second_field;
  meta->tfmt = ST10_TIMESTAMP_FMT_MEDIA_CLK;
  meta->timestamp = slot->tmstamp;
  meta->rtp_timestamp = slot->tmstamp;
  meta->frame_total_size = rv_slot_get_frame_size(slot);
  meta->status = status;
  meta->pkts_total = slot->pkts_received;
  for (enum mtl_session_port s_port = MTL_SESSION_PORT_P; s_port < MTL_SESSION_PORT_MAX;
       s_port++) {
    meta->pkts_recv[s_port] = slot->pkts_recv_per_port[s_port];
  }
}

/* estimated from the expected codestream size, zero until a marker gave one */
static int rv_st22_frame_miss_pkts(struct st_rx_video_session_impl* s,
                                   struct st_rx_video_slot_impl* slot) {
  size_t frame_total_size = slot->st22_meta.frame_total_size;
  float bytes_per_pkt = (float)s->st22_expect_size_per_frame / (float)slot->pkts_received;
  int miss_pkts = 0;

  /* no expected size yet or a bigger frame: the quotient does not fit an int */
  if (s->st22_expect_size_per_frame > frame_total_size)
    miss_pkts =
        (int)((float)(s->st22_expect_size_per_frame - frame_total_size) / bytes_per_pkt);
  if (miss_pkts < 0) miss_pkts = 0;
  return miss_pkts;
}

/* ends the slot's frame: the app gets it complete, or incomplete if it asked */
static void rv_st22_frame_deliver(struct st_rx_video_session_impl* s,
                                  struct st_rx_video_slot_impl* slot,
                                  enum st_frame_status status) {
  struct st22_rx_frame_meta* meta = &slot->st22_meta;
  struct st_frame_trans* frame = slot->frame;

#ifdef ST_RX_VIDEO_NT_STORE
  /* order the streaming stores in rv_frame_memcpy before the app reads them */
  _mm_sfence();
#endif
  rv_st22_frame_meta(slot, status);
  rv_frame_field_stat(s, slot);
  MT_USDT_ST22_RX_FRAME_AVAILABLE(s->parent->idx, s->idx, frame->idx, frame->addr,
                                  slot->tmstamp, meta->frame_total_size);
  if (rv_frame_dump_due(s, MT_USDT_ST22_RX_FRAME_DUMP_ENABLED()))
    rv_st22_usdt_dump_frame(s->impl, s, frame, meta->frame_total_size);

  if (st_is_frame_complete(status)) {
    rv_frame_ready(s, slot, s->ops.num_port);
    int ret = rv_st22_notify_frame_ready(s, frame->addr, meta);
    if (ret < 0) {
      err("%s(%d), notify_frame_ready return fail %d\n", __func__, s->idx, ret);
      rv_slot_put_frame(s, slot);
    }
    rv_frame_update_trs(s, meta->pkts_total);
  } else {
    rv_frame_incomplete(s, slot, rv_st22_frame_miss_pkts(s, slot));
    if (s->ops.flags & ST20_RX_FLAG_RECEIVE_INCOMPLETE_FRAME)
      rv_st22_notify_frame_ready(s, frame->addr, meta);
    else
      rv_slot_put_frame(s, slot);
  }
  s->st22_expect_frame_size = 0;
}

static void rv_slice_notify(struct st_rx_video_session_impl* s,
                            struct st_rx_video_slot_impl* slot,
                            struct st_rx_video_slot_slice_info* slice_info) {
  struct st20_rx_ops* ops = &s->ops;
  struct st20_rx_slice_meta* meta = &s->slice_meta;

  /* w, h, fps, fmt, etc are fixed info */
  meta->timestamp = slot->tmstamp;
  meta->second_field = slot->second_field;
  meta->frame_recv_size = rv_slot_get_frame_size(slot);
  meta->frame_recv_lines = slice_info->ready_slices * s->slice_lines;
#ifdef ST_RX_VIDEO_NT_STORE
  /* order the streaming stores in rv_frame_memcpy before the app reads them */
  _mm_sfence();
#endif
  ops->notify_slice_ready(ops->priv, slot->frame->addr, meta);
  s->port_user_stats.stat_slices_received++;
}

static __rte_noinline void rv_slot_add_slice(struct st_rx_video_session_impl* s,
                                             struct st_rx_video_slot_impl* slot,
                                             uint32_t offset, uint32_t size) {
  struct st_rx_video_slot_slice_info* slice_info = slot->slice_info;
  struct st_rx_video_slot_slice* main_slice = &slice_info->slices[0];
  uint32_t ready_slices = 0;
  struct st_rx_video_slot_slice* slice;

  /* main slice always start from 0(seq_id_base) */
  if (unlikely(offset != main_slice->size)) {
    /* check all slice and try to append */
    for (int i = 1; i < ST_VIDEO_RX_SLICE_NUM; i++) {
      slice = &slice_info->slices[i];
      if (!slice->size) { /* a null slice */
        slice->offset = offset;
        slice->size = size;
        slice_info->extra_slices++;
        dbg("%s(%d), slice(%u:%u) add to %d\n", __func__, s->idx, offset, size, i);
        return;
      }

      /* append to exist slice */
      if (offset == (slice->size + slice->offset)) {
        slice->size += size;
        return;
      }
    }

    s->port_user_stats.stat_pkts_slice_fail++;
    return;
  }

  main_slice->size += size;
  if (unlikely(slice_info->extra_slices)) {
    /* try to merge the slice */
    bool merged;
  repeat_merge:
    merged = false;
    for (int i = 1; i < ST_VIDEO_RX_SLICE_NUM; i++) {
      slice = &slice_info->slices[i];
      if (slice->size && (slice->offset == main_slice->size)) {
        main_slice->size += slice->size;
        slice->size = 0;
        slice->offset = 0;
        merged = true;
        slice_info->extra_slices--;
        s->port_user_stats.stat_pkts_slice_merged++;
        dbg("%s(%d), slice %d(%u:%u) merge to main\n", __func__, s->idx, i, offset, size);
      }
    }
    if (merged) goto repeat_merge;
  }

  /* check ready slice */
  ready_slices = main_slice->size / s->slice_size;
  if (ready_slices > slice_info->ready_slices) {
    dbg("%s(%d), ready_slices %u\n", __func__, s->idx, ready_slices);
    slice_info->ready_slices = ready_slices;
    rv_slice_notify(s, slot, slice_info);
  }
}

static bool rv_dma_flush(struct st_rx_video_session_impl* s, uint32_t tmstamp);

/* the slot of the frame of tmstamp; its frame went to the app when slot->frame is NULL */
static __rte_always_inline struct st_rx_video_slot_impl* rv_slots_find(
    struct st_rx_video_session_impl* s, uint32_t tmstamp) {
  for (int i = 0; i < s->slot_max; i++) {
    struct st_rx_video_slot_impl* slot = &s->slots[i];

    /* likely: every packet of a frame but its first */
    if (likely(tmstamp == slot->tmstamp)) return slot;
  }
  return NULL;
}

/* true when tmstamp is behind every slot, unless each port hit the redundant error
 * threshold, which says the stream restarted */
static bool rv_slots_in_past(struct st_rx_video_session_impl* s, uint32_t tmstamp) {
  for (int i = 0; i < s->slot_max; i++) {
    struct st_rx_video_slot_impl* slot = &s->slots[i];

    if (slot->tmstamp == -1 || mt_seq32_greater(tmstamp, slot->tmstamp)) return false;
  }

  for (int i = 0; i < s->ops.num_port; i++) {
    if (s->redundant_error_cnt[i] < ST_SESSION_REDUNDANT_ERROR_THRESHOLD) {
      dbg("%s(%d): tmstamp %u is in the past, drop it\n", __func__, s->idx, tmstamp);
      return true;
    }
  }

  /* should never happen */
  warn("%s(%d), redundant error threshold reached, accept packet tmstamp %d\n", __func__,
       s->idx, tmstamp);
  return false;
}

/* true once the dma copies of the previous frame are done */
static bool rv_slots_dma_wait(struct st_rx_video_session_impl* s, uint32_t tmstamp) {
  if (!s->dma_dev || mt_dma_empty(s->dma_dev) || rv_dma_flush(s, tmstamp)) return true;

  rte_atomic32_inc(&s->dma_previous_busy_cnt);
  dbg("%s(%d): still has dma inflight %u\n", __func__, s->idx,
      s->dma_dev->nb_borrowed[s->dma_dev].nb_borrowed);
  return false;
}

/* ends the frame still on the slot, an incomplete one */
static void rv_slot_close(struct st_rx_video_session_impl* s,
                          struct st_rx_video_slot_impl* slot) {
  if (!slot->frame) return;

  if (rv_is_st22(s))
    rv_st22_frame_deliver(s, slot, ST_FRAME_STATUS_CORRUPTED);
  else
    rv_st20_frame_deliver(s, slot);
  slot->frame = NULL;
}

static void rv_slot_reset(struct st_rx_video_session_impl* s,
                          struct st_rx_video_slot_impl* slot, uint32_t tmstamp) {
  rv_slot_init_frame_size(slot);
  slot->tmstamp = tmstamp;
  slot->seq_id_got = false;
  slot->pkts_received = 0;
  slot->pkts_recv_per_port[MTL_SESSION_PORT_P] = 0;
  slot->pkts_recv_per_port[MTL_SESSION_PORT_R] = 0;

  if (s->enable_timing_parser) {
    for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
      struct st_rv_tp_slot* tp_slot = &s->tp->slots[slot->idx][s_port];
      rv_tp_slot_init(tp_slot);
    }
  }
}

/* asks the app for the buffer of the frame (calls the app) */
static int rv_frames_query_ext(struct st_rx_video_session_impl* s,
                               struct st_rx_video_slot_impl* slot,
                               struct st_frame_trans* frame_info) {
  struct st20_ext_frame ext_frame;
  struct st20_rx_ops* ops = &s->ops;
  struct st20_rx_frame_meta* meta = &slot->meta;
  size_t fb_size = s->st20_uframe_size ? s->st20_uframe_size : s->st20_fb_size;

  meta->width = ops->width;
  meta->height = ops->height;
  meta->fmt = ops->fmt;
  meta->fps = ops->fps;
  meta->tfmt = ST10_TIMESTAMP_FMT_MEDIA_CLK;
  meta->timestamp = slot->tmstamp;
  meta->frame_total_size = s->st20_frame_size;
  meta->uframe_total_size = s->st20_uframe_size;
  if (s->ops.query_ext_frame(s->ops.priv, &ext_frame, meta) < 0) {
    s->port_user_stats.stat_slot_query_ext_fail++;
    dbg("%s(%d): query ext frame fail\n", __func__, s->idx);
    return -EIO;
  }
  if (ext_frame.buf_len < fb_size) {
    s->port_user_stats.stat_slot_query_ext_fail++;
    err("%s(%d): ext frame size too small, required %" PRIu64 " but get %" PRIu64 "\n",
        __func__, s->idx, fb_size, ext_frame.buf_len);
    return -EIO;
  }
  if (!ext_frame.buf_addr ||
      (s->dma_dev && (ext_frame.buf_iova == 0 || ext_frame.buf_iova == MTL_BAD_IOVA))) {
    s->port_user_stats.stat_slot_query_ext_fail++;
    err("%s(%d): ext frame addr %p iova 0x%" PRIx64 " not usable\n", __func__, s->idx,
        ext_frame.buf_addr, ext_frame.buf_iova);
    return -EIO;
  }
  frame_info->addr = ext_frame.buf_addr;
  frame_info->iova = ext_frame.buf_iova;
  frame_info->flags |= ST_FT_FLAG_EXT;
  meta->opaque = ext_frame.opaque;
  return 0;
}

/* takes a free frame of the pool for the slot; header split places it at the payload */
static bool rv_slot_take_frame(struct st_rx_video_session_impl* s,
                               struct st_rx_video_slot_impl* slot, uint32_t tmstamp,
                               void* hdr_split_pd) {
  struct st_frame_trans* frame_info = rv_frames_get(s);
  MTL_MAY_UNUSED(tmstamp);

  if (!frame_info) {
    s->port_user_stats.stat_slot_get_frame_fail++;
    s->stat_pkts_pool_empty++;
    if (rv_is_st22(s))
      MT_USDT_ST22_RX_NO_FRAMEBUFFER(s->parent->idx, s->idx, tmstamp);
    else
      MT_USDT_ST20_RX_NO_FRAMEBUFFER(s->parent->idx, s->idx, tmstamp);
    dbg("%s(%d): slot %d get frame fail\n", __func__, s->idx, slot->idx);
    return false;
  }
  if (hdr_split_pd) frame_info->addr = hdr_split_pd;
  if (rv_is_dynamic_ext_frame(s) && rv_frames_query_ext(s, slot, frame_info) < 0) {
    rte_atomic32_dec(&frame_info->refcnt); /* no put probe: the app never had it */
    return false;
  }
  frame_info->user_meta_data_size = 0;
  slot->frame = frame_info;
  return true;
}

/* starts the slot's frame at its first packet */
static void rv_slot_begin_frame(struct st_rx_video_session_impl* s,
                                struct st_rx_video_slot_impl* slot, struct rte_mbuf* mbuf,
                                enum mtl_session_port s_port) {
  slot->timestamp_first_pkt =
      mt_mbuf_time_stamp(rv_get_impl(s), mbuf, mt_port_logic2phy(s->port_maps, s_port));
  s->dma_slot = slot;
  memset(slot->frame_bitmap, 0x0, s->st20_frame_bitmap_size);
  if (slot->slice_info) memset(slot->slice_info, 0x0, sizeof(*slot->slice_info));
}

/* opens the next slot for the frame of tmstamp, ending the frame on it; NULL drops the
 * packet. Once a frame: kept out of the packet loop. */
static __rte_noinline struct st_rx_video_slot_impl* rv_slots_open(
    struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
    enum mtl_session_port s_port, uint32_t tmstamp, void* hdr_split_pd) {
  if (rv_slots_in_past(s, tmstamp)) return NULL;
  if (!rv_slots_dma_wait(s, tmstamp)) return NULL;

  int slot_idx = (s->slot_idx + 1) % s->slot_max;
  struct st_rx_video_slot_impl* slot = &s->slots[slot_idx];

  rv_slot_close(s, slot);
  rv_slot_charge_pending(s, slot);
  rv_slot_reset(s, slot, tmstamp);
  s->slot_idx = slot_idx;
  if (!rv_slot_take_frame(s, slot, tmstamp, hdr_split_pd)) return NULL;
  rv_slot_begin_frame(s, slot, mbuf, s_port);
  dbg("%s(%d): assign slot %d framebuff %p for tmstamp %u\n", __func__, s->idx, slot_idx,
      slot->frame->addr, tmstamp);
  return slot;
}

static struct st_rx_video_slot_impl* rv_rtp_slots_find(struct st_rx_video_session_impl* s,
                                                       uint32_t tmstamp) {
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++) {
    struct st_rx_video_slot_impl* slot = &s->slots[i];

    if (tmstamp == slot->tmstamp) return slot;
  }
  return NULL;
}

/* replaces the oldest slot */
static struct st_rx_video_slot_impl* rv_rtp_slots_open(struct st_rx_video_session_impl* s,
                                                       uint32_t tmstamp) {
  int slot_idx = (s->slot_idx + 1) % ST_VIDEO_RX_REC_NUM_OFO;
  struct st_rx_video_slot_impl* slot = &s->slots[slot_idx];

  slot->tmstamp = tmstamp;
  slot->seq_id_got = false;
  s->slot_idx = slot_idx;
  memset(slot->frame_bitmap, 0x0, s->st20_frame_bitmap_size);
  dbg("%s: assign slot %d for tmstamp %u\n", __func__, slot_idx, tmstamp);
  return slot;
}

/* the slot of tmstamp, else the oldest one reopened for it */
static struct st_rx_video_slot_impl* rv_rtp_slots_get(struct st_rx_video_session_impl* s,
                                                      uint32_t tmstamp) {
  struct st_rx_video_slot_impl* slot = rv_rtp_slots_find(s, tmstamp);

  if (slot) return slot;
  return rv_rtp_slots_open(s, tmstamp);
}

/* delivers the full frame to the app and takes it off the slot; the slot keeps its packet
 * counts for the loss its next frame charges */
static void rv_st20_frame_end(struct st_rx_video_session_impl* s,
                              struct st_rx_video_slot_impl* slot) {
  rv_st20_frame_deliver(s, slot);
  rv_slot_init_frame_size(slot);
  slot->frame = NULL;
}

/* delivers the full frame to the app and takes it off the slot */
static void rv_st22_frame_end(struct st_rx_video_session_impl* s,
                              struct st_rx_video_slot_impl* slot) {
  rv_st22_frame_deliver(s, slot, ST_FRAME_STATUS_COMPLETE);
  rv_slot_init_frame_size(slot);
  slot->frame = NULL;
}

static int rv_free_dma(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  if (s->dma_dev) {
    mt_dma_free_dev(impl, s->dma_dev);
    s->dma_dev = NULL;
  }

  return 0;
}

static int rv_slice_dma_drop_mbuf(void* priv, struct rte_mbuf* mbuf) {
  struct st_rx_video_session_impl* s = priv;
  rv_slot_add_slice(s, s->dma_slot, st_rx_mbuf_get_offset(mbuf),
                    st_rx_mbuf_get_len(mbuf));
  return 0;
}

static int rv_init_dma(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  int idx = s->idx;
  enum st20_type type = s->ops.type;

  struct mt_dma_request_req req;
  req.nb_desc = s->dma_nb_desc;
  req.max_shared = MT_DMA_MAX_SESSIONS;
  req.sch_idx = s->parent->idx;
  req.socket_id = s->socket_id;
  req.priv = s;
  if (type == ST20_TYPE_SLICE_LEVEL)
    req.drop_mbuf_cb = rv_slice_dma_drop_mbuf;
  else
    req.drop_mbuf_cb = NULL;
  struct mtl_dma_lender_dev* dma_dev = mt_dma_request_dev(impl, &req);
  if (!dma_dev) {
    info("%s(%d), fail, can not request dma dev\n", __func__, idx);
    return -EIO;
  }

  s->dma_dev = dma_dev;

  info("%s(%d), succ, dma %d lender id %u\n", __func__, idx, mt_dma_dev_id(dma_dev),
       mt_dma_lender_id(dma_dev));
  return 0;
}

static int rv_stop_pcap(struct st_rx_video_session_impl* s,
                        enum mtl_session_port s_port) {
  struct mt_rx_pcap* pcap = &s->pcap[s_port];

  if (!pcap->pcap) return 0;

  info("%s(%d,%d), dumped %u packets to %s, dropped %u packets\n", __func__, s->idx,
       s_port, pcap->dumped_pkts, pcap->file_name, pcap->dropped_pkts);
  MT_USDT_ST20_RX_PCAP_DUMP(s->parent->idx, s->idx, s_port, pcap->file_name,
                            pcap->dumped_pkts);
  pcap->required_pkts = 0;
  mt_pcap_close(pcap->pcap);
  pcap->pcap = NULL;
  return 0;
}

static int rv_start_pcap(struct st_rx_video_session_impl* s, enum mtl_session_port s_port,
                         uint32_t max_dump_packets, bool sync,
                         struct st_pcap_dump_meta* meta) {
  int idx = s->idx;
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  struct mt_rx_pcap* pcap = &s->pcap[s_port];

  if (pcap->pcap) {
    err("%s(%d,%d), pcap dump already started\n", __func__, idx, s_port);
    return -EIO;
  }
  /* the count is in the log, not the name: six digits overflow MTL_PCAP_FILE_MAX_LEN */
  snprintf(pcap->file_name, sizeof(pcap->file_name), "st22rx_s%dp%d_XXXXXX.pcapng", idx,
           s_port);

  int fd = mt_mkstemps(pcap->file_name, strlen(".pcapng"));
  if (fd < 0) {
    err("%s(%d,%d), failed to create pcap file %s\n", __func__, idx, s_port,
        pcap->file_name);
    return -EIO;
  }
  pcap->pcap = mt_pcap_open(s->impl, port, fd);
  if (!pcap->pcap) {
    err("%s(%d,%d), failed to open pcap file %s\n", __func__, idx, s_port,
        pcap->file_name);
    close(fd);
    return -EIO;
  }

  pcap->dumped_pkts = 0;
  pcap->dropped_pkts = 0;
  pcap->required_pkts = max_dump_packets;
  info("%s(%d,%d), pcap %s started, required dump pkts %u\n", __func__, idx, s_port,
       pcap->file_name, max_dump_packets);

  if (sync) {
    int time_out = 100; /* 100*100ms, 10s */
    int i = 0;
    for (; i < time_out; i++) {
      if (!pcap->pcap) break;
      mt_sleep_ms(100);
    }
    if (i >= time_out) {
      err("%s(%d,%d), timeout for sync, stop any way\n", __func__, idx, s_port);
      rv_stop_pcap(s, s_port);
      return -EIO;
    }
    if (meta) {
      meta->dumped_packets[s_port] = pcap->dumped_pkts;
      snprintf(meta->file_name[s_port], sizeof(meta->file_name[s_port]), "%s",
               pcap->file_name);
    }
  }

  return 0;
}

static int rv_start_pcap_dump(struct st_rx_video_session_impl* s,
                              uint32_t max_dump_packets, bool sync,
                              struct st_pcap_dump_meta* meta) {
  int ret;
  for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
    ret = rv_start_pcap(s, s_port, max_dump_packets, sync, meta);
    if (ret < 0) return ret;
  }
  return 0;
}

static int rv_stop_pcap_dump(struct st_rx_video_session_impl* s) {
  for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
    rv_stop_pcap(s, s_port);
  }
  return 0;
}

static int rv_dump_pcap(struct st_rx_video_session_impl* s, struct rte_mbuf** mbufs,
                        uint16_t nb, enum mtl_session_port s_port) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  struct mt_rx_pcap* pcap = &s->pcap[s_port];
  uint16_t dump = mt_pcap_dump(s->impl, port, pcap->pcap, mbufs, nb);
  pcap->dumped_pkts += dump;
  pcap->dropped_pkts += nb - dump;
  return 0;
}

/* reaps the dma copies done, and ends the frame that waited on them */
static int rv_dma_dequeue(struct st_rx_video_session_impl* s) {
  struct mtl_dma_lender_dev* dma_dev = s->dma_dev;

  uint16_t nb_dq = mt_dma_completed(dma_dev, s->rx_burst_size, NULL, NULL);

  if (nb_dq) {
    dbg("%s(%d), nb_dq %u\n", __func__, s->idx, nb_dq);
    mt_dma_drop_mbuf(dma_dev, nb_dq);
  }

  /* all dma action finished */
  if (mt_dma_empty(dma_dev)) s->dma_flush_failed = false;
  struct st_rx_video_slot_impl* dma_slot = s->dma_slot;
  if (mt_dma_empty(dma_dev) && dma_slot) {
    dbg("%s(%d), nb_dq %u\n", __func__, s->idx, nb_dq);
    int32_t frame_recv_size = (int32_t)rv_slot_get_frame_size(dma_slot);
    /* ends the frame the handler left open for its last dma copies */
    if ((size_t)frame_recv_size >= s->st20_frame_size) {
      dbg("%s(%d): full frame\n", __func__, s->idx);
      rv_st20_frame_end(s, dma_slot);
      s->dma_slot = NULL;
    }
  }

  return 0;
}

/* submits and reaps the previous frame's copies so a newer frame can take its
 * slot, bounded, once per newer frame; the tasklet reaps them with a pkt lcore */
static bool rv_dma_flush(struct st_rx_video_session_impl* s, uint32_t tmstamp) {
  if (s->has_pkt_lcore) return false;
  if (s->dma_flush_failed && !mt_seq32_greater(tmstamp, s->dma_flush_fail_tmstamp))
    return false;

  if (s->dma_copy) {
    mt_dma_submit(s->dma_dev);
    s->dma_copy = false;
  }

  uint64_t start = mt_get_tsc(s->impl);
  do {
    rv_dma_dequeue(s);
    if (mt_dma_empty(s->dma_dev)) return true;
  } while ((mt_get_tsc(s->impl) - start) < (uint64_t)ST_RX_VIDEO_DMA_FLUSH_TIMEOUT_NS);

  s->stat_dma_flush_timeouts++;
  s->dma_flush_failed = true;
  s->dma_flush_fail_tmstamp = tmstamp;
  return false;
}

static __rte_always_inline uint32_t rv_rtp_seq_id(struct st20_rfc4175_rtp_hdr* rtp) {
  uint16_t seq_id_base = __builtin_bswap16(rtp->base.seq_number);
  uint16_t seq_id_ext = __builtin_bswap16(rtp->seq_number_ext);
  uint32_t seq_id = (uint32_t)seq_id_base | (((uint32_t)seq_id_ext) << 16);
  return seq_id;
}

/* writes the packet's arrival time to the timing parser, unless untrusted */
static inline void rv_tp_pkt_handle(struct st_rx_video_session_impl* s,
                                    struct rte_mbuf* mbuf, enum mtl_session_port s_port,
                                    struct st_rx_video_slot_impl* slot, uint32_t tmstamp,
                                    int pkt_idx) {
  struct st_rx_video_tp* tp = s->tp;
  struct mtl_main_impl* impl = rv_get_impl(s);
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  /* SW time is read at processing, so packets of an RX burst are not timed at arrival */
  bool sw_time = !mt_mbuf_has_hw_time_stamp(impl, mbuf, port);

  if (sw_time && s->cur_succ_burst_cnt > (tp->pass.cinst_max_narrow / 2)) {
    /* untrusted result */
    tp->stat_untrusted_pkts++;
    return;
  }
  if (sw_time && s->in_continuous_burst[s_port]) {
    /* untrusted result */
    tp->stat_untrusted_pkts++;
    return;
  }

  uint64_t pkt_ns = mt_mbuf_time_stamp(impl, mbuf, port);
  struct st_rv_tp_slot* tp_slot = &tp->slots[slot->idx][s_port];
  dbg("%s(%d,%d), tmstamp %u pkt_ns %" PRIu64 " pkt_idx %d\n", __func__, s->idx, s_port,
      tmstamp, pkt_ns, pkt_idx);
  rv_tp_on_packet(s, s_port, tp_slot, tmstamp, pkt_ns, pkt_idx);
}

static inline void* rv_frame_memcpy(struct st_rx_video_session_impl* s, void* dst,
                                    const void* src, size_t n) {
#ifdef ST_RX_VIDEO_NT_STORE
  /* The frame is write-only until the app consumes it, so an ordinary store
   * spends a read-for-ownership on every destination line and evicts the rx
   * mbufs that the following packets still have to read. Stream it instead;
   * rv_st20_frame_deliver/rv_slice_notify/rv_st22_frame_deliver fence before the app
   * sees the frame. */
  /* A fence orders only the stores of the core that runs it. With a pkt lcore
   * the tasklet also copies into the frame when the pkt ring is full, and either
   * thread may hand the frame over, so keep ordinary stores there: x86 makes
   * those visible in order, which that handover relies on. A session moving to
   * another scheduler mid-frame needs no fence: the tasklet releases the session
   * spinlock after each poll, and that x86 unlock is a locked xchg, which drains
   * the streaming stores of the old core. */
  /* Stream only whole cache lines: a partial write-combining flush costs a
   * read-modify-write at the memory controller, which is worse than the
   * read-for-ownership it was meant to avoid. Payload offsets are 16B but
   * rarely 64B aligned, so copy the head and tail normally. */
  size_t head = (64 - ((uintptr_t)dst & 63)) & 63;
  if (!s->has_pkt_lcore && n >= head + 256) {
    size_t nt = (n - head) & ~(size_t)63;
    uint8_t* d = (uint8_t*)dst + head;
    const uint8_t* p = (const uint8_t*)src + head;
    if (head) mt_memcpy(dst, src, head);
    for (size_t i = 0; i < nt; i += 64) {
      _mm_stream_si128((__m128i*)(d + i), _mm_loadu_si128((const __m128i*)(p + i)));
      _mm_stream_si128((__m128i*)(d + i + 16),
                       _mm_loadu_si128((const __m128i*)(p + i + 16)));
      _mm_stream_si128((__m128i*)(d + i + 32),
                       _mm_loadu_si128((const __m128i*)(p + i + 32)));
      _mm_stream_si128((__m128i*)(d + i + 48),
                       _mm_loadu_si128((const __m128i*)(p + i + 48)));
    }
    if (head + nt < n) mt_memcpy(d + nt, p + nt, n - head - nt);
    return dst;
  }
#else
  MTL_MAY_UNUSED(s);
#endif
  return mt_memcpy(dst, src, n);
}

/* a packet step returns the packet's result (0, -errno) when it ends there, or this */
#define RV_PKT_NEXT 1

/* one received packet: its headers and what the jobs found for it */
struct rv_pkt {
  struct rte_mbuf* mbuf;
  enum mtl_session_port s_port;
  bool slot_owner;
  struct st_rfc3550_rtp_hdr* rtp; /* each kind's rtp header starts with this one */
  void* payload;
  struct st20_rfc4175_extra_rtp_hdr* extra_rtp;
  uint32_t tmstamp;
  uint32_t seq_id_u32;
  uint16_t seq_id;
  uint16_t line1_number;
  uint16_t line1_offset;
  uint16_t line1_length;
  bool second_field;
  int pkt_counter;
  struct st_rx_video_slot_impl* slot;
  int pkt_idx;
  uint64_t offset;
  size_t payload_length;
  bool dma_copy;
};

/* The jobs of one packet kind, NULL where the kind has none. They byte-swap with the
 * builtins (MTL is little-endian only): gcc inlines a job after its early inline of small
 * functions, so an ntohs in a job would stay a call. */
struct rv_kind_ops {
  int (*parse)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  int (*check_hdr)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  int (*check_mbuf)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  int (*find_slot)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  int (*place_user_meta)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  int (*check_payload)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  int (*find_idx)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  void (*time)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  int (*place)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  bool (*account)(struct st_rx_video_session_impl* s, struct rv_pkt* pkt);
  void (*frame_end)(struct st_rx_video_session_impl* s,
                    struct st_rx_video_slot_impl* slot);
};

/* handles one received packet */
static __rte_always_inline int rv_handle_pkt(struct st_rx_video_session_impl* s,
                                             struct rte_mbuf* mbuf,
                                             enum mtl_session_port s_port,
                                             bool slot_owner,
                                             const struct rv_kind_ops* kind) {
  struct rv_pkt pkt = {.mbuf = mbuf, .s_port = s_port, .slot_owner = slot_owner};
  int ret;

  /* goto, not return: gcc drops the early-return prediction of an inlined return */
  ret = kind->parse(s, &pkt);
  if (ret <= 0) goto out;
  ret = kind->check_hdr(s, &pkt);
  if (ret <= 0) goto out;
  if (kind->check_mbuf) {
    ret = kind->check_mbuf(s, &pkt);
    if (ret <= 0) goto out;
  }
  ret = kind->find_slot(s, &pkt);
  if (ret <= 0) goto out;
  if (kind->place_user_meta && (pkt.line1_length & ST20_LEN_USER_META)) {
    ret = kind->place_user_meta(s, &pkt);
    if (ret <= 0) goto out;
    ret = 0; /* two gotos, not one: gcc predicts the meta branch from them */
    goto out;
  }
  if (kind->check_payload) {
    ret = kind->check_payload(s, &pkt);
    if (ret <= 0) goto out;
  }
  ret = kind->find_idx(s, &pkt);
  if (ret <= 0) goto out;
  if (kind->time) kind->time(s, &pkt);
  ret = kind->place(s, &pkt);
  if (ret <= 0) goto out;
  if (kind->account(s, &pkt) && kind->frame_end) kind->frame_end(s, pkt.slot);
  ret = 0;
out:
  return ret;
}

static __rte_always_inline int rv_pkt_check_rtp(struct st_rx_video_session_impl* s,
                                                enum mtl_session_port s_port,
                                                uint8_t payload_type,
                                                const struct st_rfc3550_rtp_hdr* rtp) {
  struct st20_rx_ops* ops = &s->ops;
  MTL_MAY_UNUSED(s_port);

  if (ops->payload_type && (payload_type != ops->payload_type)) {
    dbg("%s(%d,%d), get payload_type %u but expect %u\n", __func__, s->idx, s_port,
        payload_type, ops->payload_type);
    s->port_user_stats.common.stat_pkts_wrong_pt_dropped++;
    return -EINVAL;
  }
  if (ops->ssrc) {
    /* ntohl, not the builtin: that moves this test inline, a taken branch more per pkt */
    uint32_t ssrc = ntohl(rtp->ssrc);
    if (ssrc != ops->ssrc) {
      dbg("%s(%d,%d), get ssrc %u but expect %u\n", __func__, s->idx, s_port, ssrc,
          ops->ssrc);
      s->port_user_stats.common.stat_pkts_wrong_ssrc_dropped++;
      return -EINVAL;
    }
  }
  return RV_PKT_NEXT;
}

/* finds or opens the frame's slot; opening one ends its old frame (calls the app) */
static __rte_always_inline int rv_pkt_find_slot(struct st_rx_video_session_impl* s,
                                                struct rv_pkt* pkt, void* payload) {
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = rv_slots_find(s, pkt->tmstamp);

  if (slot && !slot->frame) {
    s->port_user_stats.common.stat_pkts_redundant++;
    slot->pkts_recv_per_port[s_port]++;
    s->redundant_error_cnt[s_port]++;
    return 0;
  }
  if (!slot) slot = rv_slots_open(s, pkt->mbuf, s_port, pkt->tmstamp, payload);
  s->redundant_error_cnt[s_port] = 0;
  if (!slot) {
    s->port_user_stats.stat_pkts_no_slot++;
    return -EIO;
  }
  pkt->slot = slot;
  return RV_PKT_NEXT;
}

/* marks pkt_idx in the bitmap; drops it out of the bitmap, or redundant once timed */
static __rte_always_inline int rv_pkt_mark_idx(struct st_rx_video_session_impl* s,
                                               struct rv_pkt* pkt, int pkt_idx,
                                               bool timing_parser) {
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = pkt->slot;

  if ((pkt_idx < 0) || ((size_t)pkt_idx >= (s->st20_frame_bitmap_size * 8))) {
    dbg("%s(%d,%d), drop as invalid pkt_idx %d\n", __func__, s->idx, s_port, pkt_idx);
    s->port_user_stats.stat_pkts_idx_oo_bitmap++;
    return -EIO;
  }

  bool is_set =
      mt_bitmap_test_and_set(slot->frame_bitmap, s->st20_frame_bitmap_size, pkt_idx);
  if (is_set) {
    dbg("%s(%d,%d), drop as pkt %d already received\n", __func__, s->idx, s_port,
        pkt_idx);
    s->port_user_stats.common.stat_pkts_redundant++;
    slot->pkts_recv_per_port[s_port]++;
    /* tp for the redundant packet */
    if (timing_parser && s->enable_timing_parser)
      rv_tp_pkt_handle(s, pkt->mbuf, s_port, slot, pkt->tmstamp, pkt_idx);
    return 0;
  }
  if (pkt_idx < slot->last_pkt_idx[s_port]) {
    /* intra-frame reorder on this port: a not-yet-seen pkt_idx arrived
     * behind the highest accepted index for THIS port in the current frame */
    s->port_user_stats.common.port[s_port].reordered_packets++;
  }
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_st20_pkt_parse(struct st_rx_video_session_impl* s,
                                                 struct rv_pkt* pkt) {
  size_t hdr_offset =
      sizeof(struct st_rfc4175_video_hdr) - sizeof(struct st20_rfc4175_rtp_hdr);
  struct st20_rfc4175_rtp_hdr* rtp =
      rte_pktmbuf_mtod_offset(pkt->mbuf, struct st20_rfc4175_rtp_hdr*, hdr_offset);
  pkt->rtp = &rtp->base;
  pkt->payload = &rtp[1];
  pkt->line1_number = __builtin_bswap16(rtp->row_number); /* 0 to 1079 for 1080p */
  pkt->second_field = (pkt->line1_number & ST20_SECOND_FIELD) ? true : false;
  if (pkt->second_field) pkt->line1_number &= ~ST20_SECOND_FIELD;
  /* [0, 480, 960, 1440] for 1080p */
  pkt->line1_offset = __builtin_bswap16(rtp->row_offset);
  if (pkt->line1_offset & ST20_SRD_OFFSET_CONTINUATION) {
    pkt->line1_offset &= ~ST20_SRD_OFFSET_CONTINUATION;
    pkt->extra_rtp = pkt->payload;
    pkt->payload += sizeof(*pkt->extra_rtp);
  }
  pkt->line1_length = __builtin_bswap16(rtp->row_length); /* 1200 for 1080p */
  if (pkt->line1_length & ST20_RETRANSMIT) {
    pkt->line1_length &= ~ST20_RETRANSMIT;
    s->port_user_stats.stat_pkts_retransmit++;
  }
  pkt->tmstamp = __builtin_bswap32(rtp->base.tmstamp);
  pkt->seq_id_u32 = rv_rtp_seq_id(rtp);

  dbg("%s(%d,%d): line info %u %u %u\n", __func__, s->idx, pkt->s_port, pkt->line1_number,
      pkt->line1_offset, pkt->line1_length);
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_st20_pkt_check_hdr(struct st_rx_video_session_impl* s,
                                                     struct rv_pkt* pkt) {
  int ret = rv_pkt_check_rtp(s, pkt->s_port, pkt->rtp->payload_type, pkt->rtp);
  if (ret <= 0) return ret;
  /* check interlace */
  if (!s->ops.interlaced) {
    if (pkt->second_field) {
      s->port_user_stats.stat_pkts_wrong_interlace_dropped++;
      return -EINVAL;
    }
  }
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_st20_pkt_check_mbuf(struct st_rx_video_session_impl* s,
                                                      struct rv_pkt* pkt) {
  struct rte_mbuf* mbuf_next = pkt->mbuf->next;

  if (mbuf_next && mbuf_next->data_len) {
    /* for some reason mbuf splits into 2 segments (1024 bytes + left bytes) */
    /* todo: payload needs to be copied from 2 places */
    s->port_user_stats.stat_pkts_multi_segments_received++;
    return -EIO;
  }
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_st20_pkt_find_slot(struct st_rx_video_session_impl* s,
                                                     struct rv_pkt* pkt) {
  return rv_pkt_find_slot(s, pkt, NULL);
}

/* copies the user meta, an mtl extension outside st2110, into the frame */
static __rte_always_inline int rv_st20_pkt_place_user_meta(
    struct st_rx_video_session_impl* s, struct rv_pkt* pkt) {
  struct rte_mbuf* mbuf = pkt->mbuf;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  void* payload = pkt->payload;
  uint16_t line1_length = pkt->line1_length & ~ST20_LEN_USER_META;
  dbg("%s(%d,%d): ST20_LEN_USER_META %u\n", __func__, s->idx, pkt->s_port, line1_length);
  /* row_length is wire data, so the copy must also fit the bytes this pkt carries */
  size_t pkt_hdr_len = (uint8_t*)payload - rte_pktmbuf_mtod(mbuf, uint8_t*);
  if ((line1_length <= slot->frame->user_meta_buffer_size) &&
      (pkt_hdr_len + line1_length <= mbuf->data_len)) {
    mt_memcpy(slot->frame->user_meta, payload, line1_length);
    slot->frame->user_meta_data_size = line1_length;
  } else {
    s->port_user_stats.stat_pkts_user_meta_err++;
    return -EIO;
  }
  s->port_user_stats.stat_pkts_user_meta++;
  return RV_PKT_NEXT;
}

/* records the slot's field, works out where the payload goes in the frame and drops it
 * if it does not fit; after user meta, which records no field */
static __rte_always_inline int rv_st20_pkt_check_payload(
    struct st_rx_video_session_impl* s, struct rv_pkt* pkt) {
  struct st20_rx_ops* ops = &s->ops;
  struct st20_rfc4175_extra_rtp_hdr* extra_rtp = pkt->extra_rtp;

  pkt->slot->second_field = pkt->second_field;
  pkt->offset = pkt->line1_number * (uint32_t)s->st20_linesize +
                pkt->line1_offset / s->st20_pg.coverage * s->st20_pg.size;
  pkt->payload_length = pkt->line1_length;
  if (extra_rtp) pkt->payload_length += __builtin_bswap16(extra_rtp->row_length);
  size_t payload_length = pkt->payload_length;

  if ((pkt->offset + payload_length) >
      s->st20_fb_size + s->st20_bytes_in_line - s->st20_linesize) {
    dbg("%s(%d,%d): invalid offset %" PRIu64 " frame buffer size %" PRIu64 "\n", __func__,
        s->idx, pkt->s_port, pkt->offset, s->st20_fb_size);
    dbg("%s, number %u len %u\n", __func__, pkt->line1_number, pkt->line1_length);
    s->port_user_stats.stat_pkts_offset_dropped++;
    return -EIO;
  }
  if (extra_rtp && s->st20_linesize > s->st20_bytes_in_line) {
    size_t continuation_row = (size_t)pkt->line1_number + 1;
    size_t continuation_length = payload_length - pkt->line1_length;
    if ((continuation_row >= ops->height) ||
        (continuation_length > s->st20_fb_size - continuation_row * s->st20_linesize)) {
      s->port_user_stats.stat_pkts_offset_dropped++;
      return -EIO;
    }
  }

  /* check if valid pkt len */
  size_t pkt_payload_len = pkt->mbuf->pkt_len - sizeof(struct st_rfc4175_video_hdr);
  if (extra_rtp) pkt_payload_len -= sizeof(*extra_rtp);
  /* a zero payload_length passes as 0 == 0 and is the divisor of the first pkt_idx */
  if (!payload_length || (pkt_payload_len != payload_length)) {
    dbg("%s, invalid pkt_payload_len %" PRIu64 " payload_length %" PRIu64 "\n", __func__,
        pkt_payload_len, payload_length);
    s->port_user_stats.stat_pkts_wrong_len_dropped++;
    return -EIO;
  }
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_st20_pkt_find_idx(struct st_rx_video_session_impl* s,
                                                    struct rv_pkt* pkt) {
  struct st20_rx_ops* ops = &s->ops;
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  uint8_t* bitmap = slot->frame_bitmap;
  uint32_t seq_id_u32 = pkt->seq_id_u32;
  int pkt_idx = -1;

  /* check if the same pkt got already */
  if (slot->seq_id_got) {
    if (seq_id_u32 >= slot->seq_id_base_u32)
      pkt_idx = (int)(seq_id_u32 - slot->seq_id_base_u32);
    else
      pkt_idx = (int)(seq_id_u32 + (0xFFFFFFFF - slot->seq_id_base_u32) + 1);
    int ret = rv_pkt_mark_idx(s, pkt, pkt_idx, true);
    if (ret <= 0) return ret;
  } else {
    /* only the slot owner sets the seq base, from the frame's first packet */
    if (pkt->slot_owner) {
      if (pkt->offset % pkt->payload_length) { /* GPM_SL packing */
        int bytes_in_pkt = ST_PKT_MAX_ETHER_BYTES - sizeof(struct st_rfc4175_video_hdr);
        int pkts_in_line = (int)((s->st20_bytes_in_line / bytes_in_pkt) + 1);
        int pixel_in_pkt = (int)((ops->width + pkts_in_line - 1) / pkts_in_line);
        pkt_idx = pkt->line1_number * pkts_in_line + pkt->line1_offset / pixel_in_pkt;
        dbg("%s(%d,%d), GPM_SL pkts_in_line %d pixel_in_pkt %d pkt_idx %d\n", __func__,
            s->idx, s_port, pkts_in_line, pixel_in_pkt, pkt_idx);
      } else {
        pkt_idx = (int)(pkt->offset / pkt->payload_length);
      }
      if ((pkt_idx < 0) || ((size_t)pkt_idx >= (s->st20_frame_bitmap_size * 8))) {
        dbg("%s(%d,%d), drop as invalid first pkt_idx %d\n", __func__, s->idx, s_port,
            pkt_idx);
        s->port_user_stats.stat_pkts_idx_oo_bitmap++;
        return -EIO;
      }
      slot->seq_id_base_u32 = seq_id_u32 - pkt_idx;
      slot->seq_id_got = true;
      mt_bitmap_test_and_set(bitmap, s->st20_frame_bitmap_size, pkt_idx);
      dbg("%s(%d,%d), seq_id_base %d tmstamp %u\n", __func__, s->idx, s_port, seq_id_u32,
          pkt->tmstamp);
    } else {
      dbg("%s(%d,%d), drop seq_id %d as base seq id not got, %u %u\n", __func__, s->idx,
          s_port, seq_id_u32, pkt->line1_number, pkt->line1_offset);
      s->port_user_stats.stat_pkts_idx_dropped++;
      return -EIO;
    }
  }
  /* high-water mark per port, used only for intra-frame reorder detection
   * (a later pkt_idx below this mark is a backward arrival). Advance, never
   * regress, so a reorder does not lower the mark. */
  if (pkt_idx > slot->last_pkt_idx[s_port]) slot->last_pkt_idx[s_port] = pkt_idx;
  pkt->pkt_idx = pkt_idx;
  return RV_PKT_NEXT;
}

static __rte_always_inline void rv_st20_pkt_time(struct st_rx_video_session_impl* s,
                                                 struct rv_pkt* pkt) {
  if (s->enable_timing_parser)
    rv_tp_pkt_handle(s, pkt->mbuf, pkt->s_port, pkt->slot, pkt->tmstamp, pkt->pkt_idx);
}

/* copies the payload, or calls the app's uframe callback; dma may take the mbuf */
static __rte_always_inline int rv_st20_pkt_place(struct st_rx_video_session_impl* s,
                                                 struct rv_pkt* pkt) {
  struct st20_rx_ops* ops = &s->ops;
  struct rte_mbuf* mbuf = pkt->mbuf;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  void* payload = pkt->payload;
  struct st20_rfc4175_extra_rtp_hdr* extra_rtp = pkt->extra_rtp;
  uint16_t line1_length = pkt->line1_length;
  uint64_t offset = pkt->offset;
  size_t payload_length = pkt->payload_length;
  bool need_copy = true;
  struct mtl_dma_lender_dev* dma_dev = s->dma_dev;
  int ret;

  if (s->st20_uframe_size) {
    /* user frame mode, pass to app to handle the payload */
    struct st20_rx_uframe_pg_meta* pg_meta = &s->pg_meta;
    pg_meta->payload = payload;
    pg_meta->row_length = line1_length;
    pg_meta->row_number = pkt->line1_number;
    pg_meta->row_offset = pkt->line1_offset;
    pg_meta->pg_cnt = line1_length / s->st20_pg.size;
    pg_meta->timestamp = pkt->tmstamp;
    ops->uframe_pg_callback(ops->priv, slot->frame->addr, pg_meta);
    if (extra_rtp) {
      pg_meta->payload = payload + line1_length;
      pg_meta->row_length = __builtin_bswap16(extra_rtp->row_length);
      pg_meta->row_number = __builtin_bswap16(extra_rtp->row_number);
      pg_meta->row_offset = __builtin_bswap16(extra_rtp->row_offset);
      pg_meta->pg_cnt = pg_meta->row_length / s->st20_pg.size;
      ops->uframe_pg_callback(ops->priv, slot->frame->addr, pg_meta);
    }
  } else if (need_copy) {
    /* copy the payload to target frame by dma or cpu */
    if (extra_rtp && s->st20_linesize > s->st20_bytes_in_line) {
      /* packet crosses line padding, copy two lines data */
      rv_frame_memcpy(s, slot->frame->addr + offset, payload, line1_length);
      rv_frame_memcpy(s, slot->frame->addr + (pkt->line1_number + 1) * s->st20_linesize,
                      payload + line1_length, payload_length - line1_length);
    } else if (dma_dev && (payload_length > ST_RX_VIDEO_DMA_MIN_SIZE) &&
               !mt_dma_full(dma_dev) &&
               !rv_frame_payload_cross_page(s, slot->frame, offset, payload_length)) {
      rte_iova_t payload_iova =
          rte_pktmbuf_iova_offset(mbuf, sizeof(struct st_rfc4175_video_hdr));
      if (extra_rtp) payload_iova += sizeof(*extra_rtp);
      ret = mt_dma_copy(dma_dev, rv_frame_get_offset_iova(s, slot->frame, offset),
                        payload_iova, payload_length);
      if (ret < 0) {
        /* use cpu copy if dma copy fail */
        rv_frame_memcpy(s, slot->frame->addr + offset, payload, payload_length);
      } else {
        /* abstract dma dev takes ownership of this mbuf */
        st_rx_mbuf_set_offset(mbuf, offset);
        st_rx_mbuf_set_len(mbuf, payload_length);
        ret = mt_dma_borrow_mbuf(dma_dev, mbuf);
        if (ret)
          err("%s(%d,%d), mbuf copied but not enqueued \n", __func__, s->idx,
              pkt->s_port);
        pkt->dma_copy = true;
        s->dma_copy = true;
        s->port_user_stats.stat_pkts_dma++;
      }
    } else {
      rv_frame_memcpy(s, slot->frame->addr + offset, payload, payload_length);
    }
  }
  return RV_PKT_NEXT;
}

/* adds the packet to the frame size, stats and slice (calls the app); true when full */
static __rte_always_inline bool rv_st20_pkt_account(struct st_rx_video_session_impl* s,
                                                    struct rv_pkt* pkt) {
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  size_t payload_length = pkt->payload_length;
  struct mtl_dma_lender_dev* dma_dev = s->dma_dev;

  if (pkt->slot_owner) {
    rv_slot_pkt_lcore_add_frame_size(slot, payload_length);
  } else {
    rv_slot_add_frame_size(slot, payload_length);
  }
  s->port_user_stats.common.stat_pkts_received++;
  slot->pkts_received++;
  slot->pkts_recv_per_port[s_port]++;

  /* slice */
  if (slot->slice_info && !pkt->dma_copy) { /* ST20_TYPE_SLICE_LEVEL */
    rv_slot_add_slice(s, slot, pkt->offset, payload_length);
  }

  /* check if frame is full */
  size_t frame_recv_size = rv_slot_get_frame_size(slot);
  bool end_frame = false;
  if (dma_dev) {
    if (frame_recv_size >= s->st20_frame_size && mt_dma_empty(dma_dev)) end_frame = true;
  } else {
    if (frame_recv_size >= s->st20_frame_size) end_frame = true;
  }
  if (end_frame) {
    dbg("%s(%d,%d): full frame on %p(%" PRIu64 ")\n", __func__, s->idx, s_port,
        slot->frame->addr, frame_recv_size);
    dbg("%s(%d,%d): tmstamp %ld slot %d\n", __func__, s->idx, s_port, slot->tmstamp,
        slot->idx);
  }

  return end_frame;
}

static const struct rv_kind_ops rv_st20_ops = {
    .parse = rv_st20_pkt_parse,
    .check_hdr = rv_st20_pkt_check_hdr,
    .check_mbuf = rv_st20_pkt_check_mbuf,
    .find_slot = rv_st20_pkt_find_slot,
    .place_user_meta = rv_st20_pkt_place_user_meta,
    .check_payload = rv_st20_pkt_check_payload,
    .find_idx = rv_st20_pkt_find_idx,
    .time = rv_st20_pkt_time,
    .place = rv_st20_pkt_place,
    .account = rv_st20_pkt_account,
    .frame_end = rv_st20_frame_end,
};

/* the level between the instance and the run function: it folds the constant table, so
 * the instance calls each job directly and inlines it early */
static __rte_always_inline int rv_st20_pkt(struct st_rx_video_session_impl* s,
                                           struct rte_mbuf* mbuf,
                                           enum mtl_session_port s_port,
                                           bool slot_owner) {
  return rv_handle_pkt(s, mbuf, s_port, slot_owner, &rv_st20_ops);
}

static int rv_handle_st20_pkt(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                              enum mtl_session_port s_port, bool slot_owner) {
  return rv_st20_pkt(s, mbuf, s_port, slot_owner);
}

static __rte_always_inline int rv_rtp_pkt_parse(struct st_rx_video_session_impl* s,
                                                struct rv_pkt* pkt) {
  size_t hdr_offset = sizeof(struct st_rfc3550_hdr) - sizeof(struct st_rfc3550_rtp_hdr);
  struct st_rfc3550_rtp_hdr* rtp =
      rte_pktmbuf_mtod_offset(pkt->mbuf, struct st_rfc3550_rtp_hdr*, hdr_offset);
  MTL_MAY_UNUSED(s);

  pkt->rtp = rtp;
  pkt->tmstamp = __builtin_bswap32(rtp->tmstamp);
  pkt->seq_id = __builtin_bswap16(rtp->seq_number);
  pkt->seq_id_u32 = rv_rtp_seq_id((struct st20_rfc4175_rtp_hdr*)rtp);
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_rtp_pkt_check_hdr(struct st_rx_video_session_impl* s,
                                                    struct rv_pkt* pkt) {
  return rv_pkt_check_rtp(s, pkt->s_port, pkt->rtp->payload_type, pkt->rtp);
}

static __rte_always_inline int rv_rtp_pkt_find_slot(struct st_rx_video_session_impl* s,
                                                    struct rv_pkt* pkt) {
  struct st_rx_video_slot_impl* slot = rv_rtp_slots_get(s, pkt->tmstamp);
  if (!slot || !slot->frame_bitmap) {
    s->port_user_stats.stat_pkts_no_slot++;
    return -ENOMEM;
  }
  pkt->slot = slot;
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_rtp_pkt_find_idx(struct st_rx_video_session_impl* s,
                                                   struct rv_pkt* pkt) {
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  uint8_t* bitmap = slot->frame_bitmap;
  uint16_t seq_id = pkt->seq_id;
  uint32_t seq_id_u32 = pkt->seq_id_u32;
  int pkt_idx = -1;

  /* check if the same pks got already */
  if (slot->seq_id_got) {
    if (s->st22_handle) {
      if (seq_id >= slot->seq_id_base)
        pkt_idx = seq_id - slot->seq_id_base;
      else
        pkt_idx = seq_id + (0xFFFF - slot->seq_id_base) + 1;
    } else {
      if (seq_id_u32 >= slot->seq_id_base_u32)
        pkt_idx = (int)(seq_id_u32 - slot->seq_id_base_u32);
      else
        pkt_idx = (int)(seq_id_u32 + (0xFFFFFFFF - slot->seq_id_base_u32) + 1);
    }

    if ((pkt_idx < 0) || ((size_t)pkt_idx >= (s->st20_frame_bitmap_size * 8))) {
      dbg("%s(%d,%d), drop as invalid pkt_idx %d base %u\n", __func__, s->idx, s_port,
          pkt_idx, slot->seq_id_base);
      s->port_user_stats.stat_pkts_idx_oo_bitmap++;
      return -EIO;
    }
    bool is_set = mt_bitmap_test_and_set(bitmap, s->st20_frame_bitmap_size, pkt_idx);
    if (is_set) {
      dbg("%s(%d,%d), drop as pkt %d already received\n", __func__, s->idx, s_port,
          pkt_idx);
      s->port_user_stats.common.stat_pkts_redundant++;
      return 0;
    }
    if (pkt_idx > (slot->last_pkt_idx[s_port] + 1) && slot->last_pkt_idx[s_port] >= 0) {
      int gap = pkt_idx - slot->last_pkt_idx[s_port] - 1;
      s->port_user_stats.common.stat_lost_packets += gap;
      s->port_user_stats.common.port[s_port].lost_packets += gap;
    } else if (pkt_idx < slot->last_pkt_idx[s_port]) {
      /* intra-frame reorder on this port: a not-yet-seen pkt_idx arrived
       * behind the highest accepted index for THIS port in the current frame */
      s->port_user_stats.common.port[s_port].reordered_packets++;
    }
  } else {
    if (!slot->seq_id_got) { /* first packet */
      slot->seq_id_base = seq_id;
      slot->seq_id_base_u32 = seq_id_u32;
      slot->seq_id_got = true;
      rte_atomic32_inc(&s->stat_frames_received);
      s->port_user_stats.common.port[s_port].frames++;
      mt_bitmap_test_and_set(bitmap, s->st20_frame_bitmap_size, 0);
      pkt_idx = 0;
      dbg("%s(%d,%d), seq_id_base %d tmstamp %u\n", __func__, s->idx, s_port, seq_id,
          pkt->tmstamp);
    } else {
      dbg("%s(%d,%d), drop seq_id %d as base seq id %d not got\n", __func__, s->idx,
          s_port, seq_id, slot->seq_id_base);
      s->port_user_stats.stat_pkts_idx_dropped++;
      return -EIO;
    }
  }
  /* only advance high-water mark; see rv_st20_pkt_find_idx */
  if (pkt_idx > slot->last_pkt_idx[s_port]) slot->last_pkt_idx[s_port] = pkt_idx;
  return RV_PKT_NEXT;
}

/* hands the packet to the app on the rtp ring; the app puts it back when done */
static __rte_always_inline int rv_rtp_pkt_place(struct st_rx_video_session_impl* s,
                                                struct rv_pkt* pkt) {
  /* enqueue the packet ring to app */
  int ret = rte_ring_sp_enqueue(s->rtps_ring, (void*)pkt->mbuf);
  if (ret < 0) {
    dbg("%s(%d), drop as rtps ring full\n", __func__, s->idx);
    s->port_user_stats.stat_pkts_rtp_ring_full++;
    return -EIO;
  }
  rte_mbuf_refcnt_update(pkt->mbuf, 1); /* free when app put */
  return RV_PKT_NEXT;
}

/* calls the app's notify_rtp_ready and counts the packet; rtp has no frame to end */
static __rte_always_inline bool rv_rtp_pkt_notify(struct st_rx_video_session_impl* s,
                                                  struct rv_pkt* pkt) {
  struct st20_rx_ops* ops = &s->ops;
  MTL_MAY_UNUSED(pkt);

  ops->notify_rtp_ready(ops->priv);
  s->port_user_stats.common.stat_pkts_received++;
  return false;
}

static const struct rv_kind_ops rv_rtp_ops = {
    .parse = rv_rtp_pkt_parse,
    .check_hdr = rv_rtp_pkt_check_hdr,
    .find_slot = rv_rtp_pkt_find_slot,
    .find_idx = rv_rtp_pkt_find_idx,
    .place = rv_rtp_pkt_place,
    .account = rv_rtp_pkt_notify,
};

static __rte_always_inline int rv_rtp_pkt(struct st_rx_video_session_impl* s,
                                          struct rte_mbuf* mbuf,
                                          enum mtl_session_port s_port, bool slot_owner) {
  return rv_handle_pkt(s, mbuf, s_port, slot_owner, &rv_rtp_ops);
}

static int rv_handle_rtp_pkt(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                             enum mtl_session_port s_port, bool slot_owner) {
  return rv_rtp_pkt(s, mbuf, s_port, slot_owner);
}

/* packed: read in place from the payload, which has no alignment */
struct st22_box {
  uint32_t lbox; /* box lenght */
  char tbox[4];
} __attribute__((__packed__));

/* Video Support Box and Color Specification Box */
static int rv_parse_st22_boxes(struct st_rx_video_session_impl* s, void* boxes,
                               uint16_t payload_length,
                               struct st_rx_video_slot_impl* slot) {
  uint32_t jpvs_len = 0;
  uint32_t colr_len = 0;
  uint32_t left = payload_length; /* payload not consumed by a box yet */
  struct st22_box* box;

  /* lbox is network-supplied: bound every box by what is left of this pkt,
   * else advancing lands outside the mbuf */
  if (left >= sizeof(*box)) {
    box = boxes;
    if (0 == strncmp(box->tbox, "jpvs", 4)) {
      jpvs_len = ntohl(box->lbox);
      if ((jpvs_len < sizeof(*box)) || (jpvs_len > left)) {
        dbg("%s(%d): err jpvs_len %u, left %u\n", __func__, s->idx, jpvs_len, left);
        return -EIO;
      }
      boxes += jpvs_len;
      left -= jpvs_len;
    }
  }

  if (left >= sizeof(*box)) {
    box = boxes;
    if (0 == strncmp(box->tbox, "colr", 4)) {
      colr_len = ntohl(box->lbox);
      if ((colr_len < sizeof(*box)) || (colr_len > left)) {
        dbg("%s(%d): err colr_len %u, left %u\n", __func__, s->idx, colr_len, left);
        return -EIO;
      }
      boxes += colr_len;
    }
  }

  if ((jpvs_len + colr_len) > 512) {
    err("%s(%d): err jpvs_len %u colr_len %u\n", __func__, s->idx, jpvs_len, colr_len);
    return -EIO;
  }

  slot->st22_box_hdr_length = jpvs_len + colr_len;
  dbg("%s(%d): st22_box_hdr_length %u\n", __func__, s->idx, slot->st22_box_hdr_length);

  if (slot->st22_box_hdr_length) {
    s->port_user_stats.stat_st22_boxes++;
  }

#if 0
  uint8_t* buf = boxes - slot->st22_box_hdr_length;
  for (uint16_t i = 0; i < slot->st22_box_hdr_length; i++) {
    info("0x%02x ", buf[i]);
  }
  info("end\n");
#endif
  return 0;
}

/* drops a packet shorter than the header, as the kernel socket path can deliver */
static __rte_always_inline int rv_st22_pkt_parse(struct st_rx_video_session_impl* s,
                                                 struct rv_pkt* pkt) {
  struct rte_mbuf* mbuf = pkt->mbuf;

  if (mbuf->data_len < sizeof(struct st22_rfc9134_video_hdr)) {
    s->port_user_stats.stat_pkts_wrong_len_dropped++;
    return -EIO;
  }

  size_t hdr_offset =
      sizeof(struct st22_rfc9134_video_hdr) - sizeof(struct st22_rfc9134_rtp_hdr);
  struct st22_rfc9134_rtp_hdr* rtp =
      rte_pktmbuf_mtod_offset(mbuf, struct st22_rfc9134_rtp_hdr*, hdr_offset);
  pkt->rtp = &rtp->base;
  pkt->payload = &rtp[1];
  pkt->payload_length =
      (uint16_t)(mbuf->data_len - sizeof(struct st22_rfc9134_video_hdr));
  pkt->tmstamp = __builtin_bswap32(rtp->base.tmstamp);
  pkt->seq_id = __builtin_bswap16(rtp->base.seq_number);
  uint16_t p_counter = (uint16_t)rtp->p_counter_lo + ((uint16_t)rtp->p_counter_hi << 8);
  uint16_t sep_counter =
      (uint16_t)rtp->sep_counter_lo + ((uint16_t)rtp->sep_counter_hi << 5);
  pkt->pkt_counter = p_counter + sep_counter * 2048;
  dbg("%s(%d,%d), seq_id %d kmode %u trans_order %u p_counter %u sep_counter %u\n",
      __func__, s->idx, pkt->s_port, pkt->seq_id, rtp->kmode, rtp->trans_order, p_counter,
      sep_counter);
  return RV_PKT_NEXT;
}

/* drops a packet of another stream, kmode or interlace than the session's */
static __rte_always_inline int rv_st22_pkt_check_hdr(struct st_rx_video_session_impl* s,
                                                     struct rv_pkt* pkt) {
  struct st22_rfc9134_rtp_hdr* rtp = (struct st22_rfc9134_rtp_hdr*)pkt->rtp;
  int ret = rv_pkt_check_rtp(s, pkt->s_port, rtp->base.payload_type, &rtp->base);
  if (ret <= 0) return ret;

  if (rtp->kmode) { /* only pacKetization mode now */
    s->port_user_stats.stat_pkts_wrong_kmod_dropped++;
    return -EINVAL;
  }

  /* check interlace */
  if (s->ops.interlaced) {
    if (!(rtp->interlaced & 0x2)) {
      s->port_user_stats.stat_pkts_wrong_interlace_dropped++;
      return -EINVAL;
    }
  } else {
    if (rtp->interlaced) {
      s->port_user_stats.stat_pkts_wrong_interlace_dropped++;
      dbg("%s(%d,%d), rtp interlaced 0x%x set for progressive\n", __func__, s->idx,
          pkt->s_port, rtp->interlaced);
      return -EINVAL;
    }
  }
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_st22_pkt_find_slot(struct st_rx_video_session_impl* s,
                                                     struct rv_pkt* pkt) {
  struct st22_rfc9134_rtp_hdr* rtp = (struct st22_rfc9134_rtp_hdr*)pkt->rtp;
  int ret = rv_pkt_find_slot(s, pkt, NULL);
  if (ret <= 0) return ret;
  pkt->slot->second_field = (rtp->interlaced == 0x3) ? true : false;
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_st22_pkt_find_idx(struct st_rx_video_session_impl* s,
                                                    struct rv_pkt* pkt) {
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  uint16_t payload_length = pkt->payload_length;
  uint16_t seq_id = pkt->seq_id;
  int pkt_counter = pkt->pkt_counter;
  int pkt_idx = -1;
  int ret;

  if (slot->seq_id_got) {
    if (!pkt->rtp->marker && (payload_length != slot->st22_payload_length)) {
      s->port_user_stats.stat_pkts_wrong_len_dropped++;
      return -EIO;
    }
    /* check if the same pks got already */
    if (seq_id >= slot->seq_id_base)
      pkt_idx = seq_id - slot->seq_id_base;
    else
      pkt_idx = seq_id + (0xFFFF - slot->seq_id_base) + 1;
    ret = rv_pkt_mark_idx(s, pkt, pkt_idx, false);
    if (ret <= 0) return ret;
  } else {
    /* first packet */
    if (!pkt_counter) { /* first packet */
      if (s->st22_ops_flags & ST22_RX_FLAG_DISABLE_BOXES) {
        slot->st22_box_hdr_length = 0;
      } else {
        ret = rv_parse_st22_boxes(s, pkt->payload, payload_length, slot);
        if (ret < 0) {
          s->port_user_stats.stat_pkts_idx_dropped++;
          return -EIO;
        }
      }
    }
    pkt_idx = pkt_counter;
    if ((pkt_idx < 0) || ((size_t)pkt_idx >= (s->st20_frame_bitmap_size * 8))) {
      dbg("%s(%d,%d), drop as invalid first pkt_idx %d\n", __func__, s->idx, s_port,
          pkt_idx);
      s->port_user_stats.stat_pkts_idx_oo_bitmap++;
      return -EIO;
    }
    slot->seq_id_base = seq_id - pkt_idx;
    slot->st22_payload_length = payload_length;
    slot->seq_id_got = true;
    mt_bitmap_test_and_set(slot->frame_bitmap, s->st20_frame_bitmap_size, pkt_idx);
    dbg("%s(%d,%d), get seq_id %d tmstamp %u, pkt_counter %d, payload_length %u\n",
        __func__, s->idx, s_port, seq_id, pkt->tmstamp, pkt_counter, payload_length);
  }
  /* only advance high-water mark; see rv_st20_pkt_find_idx */
  if (pkt_idx > slot->last_pkt_idx[s_port]) slot->last_pkt_idx[s_port] = pkt_idx;
  return RV_PKT_NEXT;
}

/* copies the codestream past the boxes; pkt->payload_length becomes the copied length */
static __rte_always_inline int rv_st22_pkt_place(struct st_rx_video_session_impl* s,
                                                 struct rv_pkt* pkt) {
  struct st_rx_video_slot_impl* slot = pkt->slot;
  void* payload = pkt->payload;
  uint16_t payload_length = pkt->payload_length;
  int pkt_counter = pkt->pkt_counter;
  uint64_t offset;

  if (!pkt_counter) { /* first pkt */
    /* box hdr length was measured against the pkt that declared it; a later
     * pkt with pkt_counter 0 may be shorter and underflow payload_length */
    if (payload_length < slot->st22_box_hdr_length) {
      s->port_user_stats.stat_pkts_wrong_len_dropped++;
      return -EIO;
    }
    offset = 0;
    payload += slot->st22_box_hdr_length;
    payload_length -= slot->st22_box_hdr_length;
  } else {
    /* the slot keeps both lengths across a recycle, so a fresh short payload
     * length can pair with the previous frame's box hdr length and underflow */
    if (slot->st22_payload_length < slot->st22_box_hdr_length) {
      s->port_user_stats.stat_pkts_wrong_len_dropped++;
      return -EIO;
    }
    offset =
        (uint64_t)pkt_counter * slot->st22_payload_length - slot->st22_box_hdr_length;
  }
  if ((offset + payload_length) > s->st20_frame_size) {
    dbg("%s(%d,%d): invalid offset %" PRIu64 " frame size %" PRIu64 "\n", __func__,
        s->idx, pkt->s_port, offset, s->st20_frame_size);
    s->port_user_stats.stat_pkts_offset_dropped++;
    return -EIO;
  }
  rv_frame_memcpy(s, slot->frame->addr + offset, payload, payload_length);
  pkt->offset = offset;
  pkt->payload_length = payload_length;
  return RV_PKT_NEXT;
}

/* adds the packet to the frame size and stats; true when the marker's size arrived */
static __rte_always_inline bool rv_st22_pkt_account(struct st_rx_video_session_impl* s,
                                                    struct rv_pkt* pkt) {
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  uint16_t payload_length = pkt->payload_length;
  bool marker = pkt->rtp->marker;

  rv_slot_add_frame_size(slot, payload_length);
  s->port_user_stats.common.stat_pkts_received++;
  slot->pkts_received++;
  slot->pkts_recv_per_port[s_port]++;

  /* update the expect frame size */
  if (marker) {
    s->st22_expect_frame_size = pkt->offset + payload_length;
    s->st22_expect_size_per_frame = s->st22_expect_frame_size;
  }

  /* check if frame is full */
  if (s->st22_expect_frame_size) {
    size_t rece_frame_size = rv_slot_get_frame_size(slot);

    dbg("%s(%d,%d): marker got, frame size %" PRIu64 " %" PRIu64 ", tmstamp %u\n",
        __func__, s->idx, s_port, rece_frame_size, s->st22_expect_frame_size,
        pkt->tmstamp);
    if (s->st22_expect_frame_size == rece_frame_size) return true;
    dbg("%s(%d,%d): still has %" PRIu64
        " bytes unarrived pkt before marker, tmstamp %u\n",
        __func__, s->idx, s_port, s->st22_expect_frame_size - rece_frame_size,
        pkt->tmstamp);
  }
  return false;
}

static const struct rv_kind_ops rv_st22_ops = {
    .parse = rv_st22_pkt_parse,
    .check_hdr = rv_st22_pkt_check_hdr,
    .find_slot = rv_st22_pkt_find_slot,
    .find_idx = rv_st22_pkt_find_idx,
    .place = rv_st22_pkt_place,
    .account = rv_st22_pkt_account,
    .frame_end = rv_st22_frame_end,
};

static __rte_always_inline int rv_st22_pkt(struct st_rx_video_session_impl* s,
                                           struct rte_mbuf* mbuf,
                                           enum mtl_session_port s_port,
                                           bool slot_owner) {
  return rv_handle_pkt(s, mbuf, s_port, slot_owner, &rv_st22_ops);
}

static int rv_handle_st22_pkt(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                              enum mtl_session_port s_port, bool slot_owner) {
  return rv_st22_pkt(s, mbuf, s_port, slot_owner);
}

static __rte_always_inline int rv_hdr_split_pkt_parse(struct st_rx_video_session_impl* s,
                                                      struct rv_pkt* pkt) {
  size_t hdr_offset =
      sizeof(struct st_rfc4175_video_hdr) - sizeof(struct st20_rfc4175_rtp_hdr);
  struct st20_rfc4175_rtp_hdr* rtp =
      rte_pktmbuf_mtod_offset(pkt->mbuf, struct st20_rfc4175_rtp_hdr*, hdr_offset);
  MTL_MAY_UNUSED(s);

  pkt->rtp = &rtp->base;
  pkt->payload = &rtp[1];
  pkt->line1_number = __builtin_bswap16(rtp->row_number); /* 0 to 1079 for 1080p */
  /* [0, 480, 960, 1440] for 1080p */
  pkt->line1_offset = __builtin_bswap16(rtp->row_offset);
  if (pkt->line1_offset & ST20_SRD_OFFSET_CONTINUATION) {
    pkt->line1_offset &= ~ST20_SRD_OFFSET_CONTINUATION;
    pkt->extra_rtp = pkt->payload;
    pkt->payload += sizeof(*pkt->extra_rtp);
  }
  pkt->line1_length = __builtin_bswap16(rtp->row_length); /* 1200 for 1080p */
  pkt->tmstamp = __builtin_bswap32(rtp->base.tmstamp);
  pkt->seq_id_u32 = rv_rtp_seq_id(rtp);
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_hdr_split_pkt_check_hdr(
    struct st_rx_video_session_impl* s, struct rv_pkt* pkt) {
  int ret = rv_pkt_check_rtp(s, pkt->s_port, pkt->rtp->payload_type, pkt->rtp);
  if (ret <= 0) return ret;
  if (!s->hdr_split_info[pkt->s_port].mbuf_pool_ready) {
    s->port_user_stats.stat_pkts_no_slot++;
    return -EINVAL;
  }
  return RV_PKT_NEXT;
}

/* the nic split the payload to the second segment, which locates the slot */
static __rte_always_inline int rv_hdr_split_pkt_find_slot(
    struct st_rx_video_session_impl* s, struct rv_pkt* pkt) {
  struct rte_mbuf* mbuf_next = pkt->mbuf->next;

  if (mbuf_next && mbuf_next->data_len) pkt->payload = rte_pktmbuf_mtod(mbuf_next, void*);
  int ret = rv_pkt_find_slot(s, pkt, pkt->payload);
  if (ret <= 0) return ret;
  pkt->slot->second_field = (pkt->line1_number & ST20_SECOND_FIELD) ? true : false;
  pkt->line1_number &= ~ST20_SECOND_FIELD;
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_hdr_split_pkt_find_idx(
    struct st_rx_video_session_impl* s, struct rv_pkt* pkt) {
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  uint32_t seq_id_u32 = pkt->seq_id_u32;
  /* locals, not pkt fields: gcc would merge the two tests to one load of pkt */
  uint16_t line1_number = pkt->line1_number;
  uint16_t line1_offset = pkt->line1_offset;
  int pkt_idx = -1;

  /* check if the same pkt got already */
  if (slot->seq_id_got) {
    if (seq_id_u32 >= slot->seq_id_base_u32)
      pkt_idx = (int)(seq_id_u32 - slot->seq_id_base_u32);
    else
      pkt_idx = (int)(seq_id_u32 + (0xFFFFFFFF - slot->seq_id_base_u32) + 1);
    int ret = rv_pkt_mark_idx(s, pkt, pkt_idx, false);
    if (ret <= 0) return ret;
  } else {
    if (!line1_number && !line1_offset) { /* first packet */
      slot->seq_id_base_u32 = seq_id_u32;
      slot->seq_id_got = true;
      mt_bitmap_test_and_set(slot->frame_bitmap, s->st20_frame_bitmap_size, 0);
      pkt_idx = 0;
      dbg("%s(%d,%d), seq_id_base %d tmstamp %u\n", __func__, s->idx, s_port, seq_id_u32,
          pkt->tmstamp);
    } else {
      dbg("%s(%d,%d), drop seq_id %d as base seq id not got, %u %u\n", __func__, s->idx,
          s_port, seq_id_u32, line1_number, line1_offset);
      s->port_user_stats.stat_pkts_idx_dropped++;
      return -EIO;
    }
  }
  /* only advance high-water mark; see rv_st20_pkt_find_idx */
  if (pkt_idx > slot->last_pkt_idx[s_port]) slot->last_pkt_idx[s_port] = pkt_idx;
  pkt->pkt_idx = pkt_idx;
  return RV_PKT_NEXT;
}

static __rte_always_inline int rv_hdr_split_pkt_check_offset(
    struct st_rx_video_session_impl* s, struct rv_pkt* pkt, bool marker) {
  /* calculate offset */
  uint32_t offset = (pkt->line1_number * s->ops.width + pkt->line1_offset) /
                    s->st20_pg.coverage * s->st20_pg.size;
  size_t payload_length = pkt->line1_length;
  if (pkt->extra_rtp) payload_length += __builtin_bswap16(pkt->extra_rtp->row_length);
  if ((offset + payload_length) > s->st20_frame_size) {
    dbg("%s(%d,%d): invalid offset %u frame size %" PRIu64 "\n", __func__, s->idx,
        pkt->s_port, offset, s->st20_frame_size);
    s->port_user_stats.stat_pkts_offset_dropped++;
    return -EIO;
  }
  if ((payload_length != ST_VIDEO_BPM_SIZE) && !marker) {
    s->port_user_stats.stat_pkts_not_bpm++;
    return -EIO;
  }
  pkt->offset = offset;
  pkt->payload_length = payload_length;
  return RV_PKT_NEXT;
}

/* checks where the nic put the payload; copies only a misplaced marker packet */
static __rte_always_inline int rv_hdr_split_pkt_place(struct st_rx_video_session_impl* s,
                                                      struct rv_pkt* pkt) {
  struct st_rx_video_hdr_split_info* hdr_split = &s->hdr_split_info[pkt->s_port];
  void* payload = pkt->payload;
  int pkt_idx = pkt->pkt_idx;
  bool marker = pkt->rtp->marker;
  bool need_copy = false;

  int ret = rv_hdr_split_pkt_check_offset(s, pkt, marker);
  if (ret <= 0) return ret;

  if (!pkt_idx) {
    hdr_split->cur_frame_addr = payload;
    /* Cut RTE_PKTMBUF_HEADROOM since rte_mbuf_data_iova_default has offset */
    hdr_split->cur_frame_mbuf_idx =
        (payload - RTE_PKTMBUF_HEADROOM - hdr_split->frames) / ST_VIDEO_BPM_SIZE;
    dbg("%s(%d,%d), cur_frame_addr %p cur_frame_idx %u\n", __func__, s->idx, pkt->s_port,
        hdr_split->cur_frame_addr, hdr_split->cur_frame_mbuf_idx);
    if (hdr_split->cur_frame_mbuf_idx % hdr_split->mbufs_per_frame) {
      s->port_user_stats.stat_mismatch_hdr_split_frame++;
      dbg("%s(%d,%d), cur_frame_addr %p cur_frame_idx %u mbufs_per_frame %u\n", __func__,
          s->idx, pkt->s_port, hdr_split->cur_frame_addr, hdr_split->cur_frame_mbuf_idx,
          hdr_split->mbufs_per_frame);
    }
  } else {
    void* expect_payload =
        hdr_split->cur_frame_addr + (ptrdiff_t)(pkt_idx * ST_VIDEO_BPM_SIZE);
    if (expect_payload != payload) {
      dbg("%s(%d,%d), payload mismatch %p:%p on pkt %d\n", __func__, s->idx, pkt->s_port,
          payload, expect_payload, pkt_idx);
      /* may caused by ooo, imiss, the last pkt(ddp not split for unknow cause) */
      if (marker && (expect_payload < (hdr_split->frames + hdr_split->frames_size))) {
        need_copy = true;
        s->port_user_stats.stat_pkts_copy_hdr_split++;
      } else { /* no way to recover since nic is in writing dram */
        s->port_user_stats.stat_pkts_wrong_payload_hdr_split++;
        return -EIO;
      }
    }
  }

  if (need_copy) {
    rv_frame_memcpy(s, pkt->slot->frame->addr + pkt->offset, payload,
                    pkt->payload_length);
  }
  return RV_PKT_NEXT;
}

/* adds the packet to the frame size, stats and slice (calls the app); true when full */
static __rte_always_inline bool rv_hdr_split_pkt_account(
    struct st_rx_video_session_impl* s, struct rv_pkt* pkt) {
  enum mtl_session_port s_port = pkt->s_port;
  struct st_rx_video_slot_impl* slot = pkt->slot;
  size_t payload_length = pkt->payload_length;

  rv_slot_add_frame_size(slot, payload_length);
  s->port_user_stats.common.stat_pkts_received++;
  slot->pkts_received++;
  slot->pkts_recv_per_port[s_port]++;

  /* slice */
  if (slot->slice_info) {
    rv_slot_add_slice(s, slot, pkt->offset, payload_length);
  }

  /* check if frame is full */
  size_t frame_recv_size = rv_slot_get_frame_size(slot);
  if (frame_recv_size >= s->st20_frame_size) {
    dbg("%s(%d,%d): full frame on %p(%zu)\n", __func__, s->idx, s_port, slot->frame->addr,
        frame_recv_size);
    dbg("%s(%d,%d): tmstamp %ld slot %d\n", __func__, s->idx, s_port, slot->tmstamp,
        slot->idx);
    return true;
  }
  return false;
}

static const struct rv_kind_ops rv_hdr_split_ops = {
    .parse = rv_hdr_split_pkt_parse,
    .check_hdr = rv_hdr_split_pkt_check_hdr,
    .find_slot = rv_hdr_split_pkt_find_slot,
    .find_idx = rv_hdr_split_pkt_find_idx,
    .place = rv_hdr_split_pkt_place,
    .account = rv_hdr_split_pkt_account,
    .frame_end = rv_st20_frame_end,
};

static __rte_always_inline int rv_hdr_split_pkt(struct st_rx_video_session_impl* s,
                                                struct rte_mbuf* mbuf,
                                                enum mtl_session_port s_port,
                                                bool slot_owner) {
  return rv_handle_pkt(s, mbuf, s_port, slot_owner, &rv_hdr_split_ops);
}

static int rv_handle_hdr_split_pkt(struct st_rx_video_session_impl* s,
                                   struct rte_mbuf* mbuf, enum mtl_session_port s_port,
                                   bool slot_owner) {
  return rv_hdr_split_pkt(s, mbuf, s_port, slot_owner);
}

static int rv_uinit_pkt_lcore(struct mtl_main_impl* impl,
                              struct st_rx_video_session_impl* s) {
  int idx = s->idx;

  if (rte_atomic32_read(&s->pkt_lcore_active)) {
    rte_atomic32_set(&s->pkt_lcore_active, 0);
    info("%s(%d), stop lcore\n", __func__, idx);
    while (rte_atomic32_read(&s->pkt_lcore_stopped) == 0) {
      mt_sleep_ms(10);
    }
  }

  if (s->has_pkt_lcore) {
    rte_eal_wait_lcore(s->pkt_lcore);
    mt_sch_put_lcore(impl, s->pkt_lcore);
    s->has_pkt_lcore = false;
  }

  if (s->pkt_lcore_ring) {
    mt_ring_dequeue_clean(s->pkt_lcore_ring);
    rte_ring_free(s->pkt_lcore_ring);
    s->pkt_lcore_ring = NULL;
  }

  return 0;
}

/* handles the packets the tasklet passes on the pkt ring, as the slot owner */
static int rv_pkt_lcore_func(void* args) {
  struct st_rx_video_session_impl* s = args;
  int idx = s->idx, ret;
  struct rte_mbuf* pkt = NULL;

  info("%s(%d), start\n", __func__, idx);
  while (rte_atomic32_read(&s->pkt_lcore_active)) {
    ret = rte_ring_sc_dequeue(s->pkt_lcore_ring, (void**)&pkt);
    if (ret >= 0) {
      rv_handle_st20_pkt(s, pkt, MTL_SESSION_PORT_P, true);
      rte_pktmbuf_free(pkt);
    }
  }

  rte_atomic32_set(&s->pkt_lcore_stopped, 1);
  info("%s(%d), end\n", __func__, idx);
  return 0;
}

static int rv_start_pkt_lcore(struct mtl_main_impl* impl,
                              struct st_rx_video_sessions_mgr* mgr,
                              struct st_rx_video_session_impl* s) {
  char ring_name[32];
  struct rte_ring* ring;
  unsigned int flags, count, lcore;
  int mgr_idx = mgr->idx, idx = s->idx, ret;

  snprintf(ring_name, 32, "%sM%dS%d_PKT", ST_RX_VIDEO_PREFIX, mgr_idx, idx);
  flags = RING_F_SP_ENQ | RING_F_SC_DEQ; /* single-producer and single-consumer */
  count = s->rx_burst_size;
  ring = rte_ring_create(ring_name, count, s->socket_id, flags);
  if (!ring) {
    err("%s(%d,%d), ring create fail\n", __func__, mgr_idx, idx);
    return -ENOMEM;
  }
  s->pkt_lcore_ring = ring;

  ret = mt_sch_get_lcore(impl, &lcore, MT_LCORE_TYPE_RXV_RING_LCORE, s->socket_id);
  if (ret < 0) {
    err("%s(%d,%d), get lcore fail %d\n", __func__, mgr_idx, idx, ret);
    return ret;
  }
  s->pkt_lcore = lcore;
  s->has_pkt_lcore = true;

  rte_atomic32_set(&s->pkt_lcore_active, 1);
  ret = rte_eal_remote_launch(rv_pkt_lcore_func, s, lcore);
  if (ret < 0) {
    err("%s(%d,%d), launch lcore fail %d\n", __func__, mgr_idx, idx, ret);
    rte_atomic32_set(&s->pkt_lcore_active, 0);
    return ret;
  }

  return 0;
}

static int rv_init_st22(struct st_rx_video_session_impl* s,
                        struct st22_rx_ops* st22_frame_ops) {
  struct st22_rx_video_info* st22_info;

  st22_info = mt_rte_zmalloc_socket(sizeof(*st22_info), s->socket_id);
  if (!st22_info) return -ENOMEM;

  st22_info->notify_frame_ready = st22_frame_ops->notify_frame_ready;

  st22_info->meta.tfmt = ST10_TIMESTAMP_FMT_MEDIA_CLK;

  s->st22_info = st22_info;

  return 0;
}

static int rv_uinit_st22(struct st_rx_video_session_impl* s) {
  if (s->st22_info) {
    mt_rte_free(s->st22_info);
    s->st22_info = NULL;
  }

  return 0;
}

static int rv_uinit_sw(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  rv_tp_uinit(s);
  rv_uinit_pkt_lcore(impl, s);
  rv_free_dma(impl, s);
  rv_slots_uinit(s);
  rv_frames_free(s);
  rv_free_rtps(s);
  rv_uinit_st22(s);
  return 0;
}

static int rv_init_frames(struct mtl_main_impl* impl,
                          struct st_rx_video_sessions_mgr* mgr,
                          struct st_rx_video_session_impl* s) {
  enum st20_type type = s->ops.type;
  int ret;

  if (st20_is_frame_type(type)) {
    ret = rv_frames_alloc(impl, s);
  } else if (type == ST20_TYPE_RTP_LEVEL) {
    ret = rv_alloc_rtps(mgr, s);
  } else {
    err("%s(%d), error type %d\n", __func__, s->idx, type);
    return -EIO;
  }
  if (ret < 0) return ret;

  return rv_slots_init(s);
}

static void rv_init_slices(struct st_rx_video_session_impl* s) {
  struct st20_rx_ops* ops = &s->ops;
  struct st20_rx_slice_meta* slice_meta = &s->slice_meta;

  if (ops->type != ST20_TYPE_SLICE_LEVEL) return;

  slice_meta->width = ops->width;
  slice_meta->height = ops->height;
  slice_meta->fmt = ops->fmt;
  slice_meta->fps = ops->fps;
  slice_meta->tfmt = ST10_TIMESTAMP_FMT_MEDIA_CLK;
  slice_meta->frame_total_size = s->st20_frame_size;
  slice_meta->uframe_total_size = s->st20_uframe_size;
  slice_meta->second_field = false;
  info("%s(%d), slice lines %u\n", __func__, s->idx, s->slice_lines);
}

static void rv_init_uframe(struct st_rx_video_session_impl* s) {
  struct st20_rx_ops* ops = &s->ops;
  struct st20_rx_uframe_pg_meta* pg_meta = &s->pg_meta;

  if (!s->st20_uframe_size) return;

  pg_meta->width = ops->width;
  pg_meta->height = ops->height;
  pg_meta->fmt = ops->fmt;
  pg_meta->fps = ops->fps;
  pg_meta->frame_total_size = s->st20_frame_size;
  pg_meta->uframe_total_size = s->st20_uframe_size;
  info("%s(%d), uframe size %" PRIu64 "\n", __func__, s->idx, s->st20_uframe_size);
}

/* a frame session over ST_RX_VIDEO_PKT_LCORE_MBPS without dma, or one that asks for it;
 * never header split, which has one core only */
static bool rv_pkt_lcore_needed(struct st_rx_video_session_impl* s, uint64_t bps) {
  bool needed = false;

  if (st20_is_frame_type(s->ops.type)) {
    if ((bps / ((uint64_t)1000 * 1000)) > ST_RX_VIDEO_PKT_LCORE_MBPS) {
      if (!s->dma_dev) needed = true;
    }
    if (s->ops.flags & ST20_RX_FLAG_USE_MULTI_THREADS) {
      info("%s(%d), user enable ST20_RX_FLAG_USE_MULTI_THREADS\n", __func__, s->idx);
      needed = true;
    }
  }
  if (rv_is_hdr_split(s)) needed = false;
  return needed;
}

/* starts a second lcore for the session's packets when rv_pkt_lcore_needed() */
static int rv_init_pkt_lcore_if_needed(struct mtl_main_impl* impl,
                                       struct st_rx_video_sessions_mgr* mgr,
                                       struct st_rx_video_session_impl* s) {
  struct st20_rx_ops* ops = &s->ops;
  int idx = s->idx;
  uint64_t bps;
  int ret;

  s->has_pkt_lcore = false;
  rte_atomic32_set(&s->pkt_lcore_stopped, 0);
  rte_atomic32_set(&s->pkt_lcore_active, 0);

  ret = st20_get_bandwidth_bps((int)ops->width, (int)ops->height, ops->fmt, ops->fps,
                               ops->interlaced, &bps);
  if (ret < 0) {
    err("%s(%d), get bps fail %d\n", __func__, idx, ret);
    return ret;
  }
  if (!rv_pkt_lcore_needed(s, bps)) return 0;

  if (ops->type == ST20_TYPE_SLICE_LEVEL) {
    err("%s(%d), additional pkt lcore not support slice type\n", __func__, idx);
    return -EINVAL;
  }
  if (ops->num_port > 1) {
    err("%s(%d), additional pkt lcore not support redundant, num_port %u\n", __func__,
        idx, ops->num_port);
    return -EINVAL;
  }
  ret = rv_start_pkt_lcore(impl, mgr, s);
  if (ret < 0) {
    err("%s(%d), init_pkt_lcore fail %d\n", __func__, idx, ret);
    return ret;
  }
  /* enable multi slot as it has two threads running */
  s->slot_max = ST_VIDEO_RX_REC_NUM_OFO;
  return 0;
}

/* the vsync epochs and the tasklet sleep the session advises */
static int rv_init_visit(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  struct st_fps_timing fps_tm;
  int ret;

  ret = st_get_fps_timing(s->ops.fps, &fps_tm);
  if (ret < 0) {
    err("%s(%d), invalid fps %d\n", __func__, s->idx, s->ops.fps);
    return ret;
  }
  s->vsync.meta.frame_time = (double)1000000000.0 * fps_tm.den / fps_tm.mul;
  st_vsync_calculate(impl, &s->vsync);
  s->vsync.init = true;

  double sleep_ns = s->trs * 128;
  s->advice_sleep_us = (uint64_t)(sleep_ns / NS_PER_US);
  if (mt_user_tasklet_sleep(impl)) {
    info("%s(%d), advice sleep us %" PRIu64 "\n", __func__, s->idx, s->advice_sleep_us);
  }
  return 0;
}

static int rv_init_sw(struct mtl_main_impl* impl, struct st_rx_video_sessions_mgr* mgr,
                      struct st_rx_video_session_impl* s, struct st22_rx_ops* st22_ops) {
  struct st20_rx_ops* ops = &s->ops;
  int idx = s->idx;
  int ret;

  /* try to request dma dev */
  if (st20_is_frame_type(ops->type) && (ops->flags & ST20_RX_FLAG_DMA_OFFLOAD) &&
      !s->st20_uframe_size && !rv_is_hdr_split(s) &&
      !rv_framebuffer_in_gpu_direct_vram(s)) {
    rv_init_dma(impl, s);
  }

  if (st22_ops) {
    ret = rv_init_st22(s, st22_ops);
    if (ret < 0) {
      err("%s(%d), st22 frame init fail %d\n", __func__, idx, ret);
      return ret;
    }
  }

  ret = rv_init_frames(impl, mgr, s);
  if (ret < 0) return ret;
  rv_init_slices(s);
  rv_init_uframe(s);

  ret = rv_init_pkt_lcore_if_needed(impl, mgr, s);
  if (ret < 0) return ret;

  if (s->enable_timing_parser) {
    ret = rv_tp_init(impl, s);
    if (ret < 0) {
      err("%s(%d), ebu init fail %d\n", __func__, idx, ret);
      return ret;
    }
  }

  return rv_init_visit(impl, s);
}

/* logs once that detection failed; the burst counts the packet per port only */
static int rv_handle_detect_err(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                                enum mtl_session_port s_port, bool slot_owner) {
  MTL_MAY_UNUSED(slot_owner);
  MTL_MAY_UNUSED(mbuf);
  err_once("%s(%d,%d), detect fail, please choose the right format\n", __func__, s->idx,
           s_port);
  return 0;
}

/* sets the detect status and selects the burst variant for it */
static int rv_detect_change_status(struct st_rx_video_session_impl* s,
                                   enum st20_detect_status new_status) {
  if (s->detector.status == new_status) return 0;

  s->detector.status = new_status;
  rv_select_handle_burst(s);
  return 0;
}

/* the bytes of a line, rounded up, the line size the app may pad, and the framebuffer */
static int rv_init_fb_layout(struct st_rx_video_session_impl* s,
                             struct st20_rx_ops* ops) {
  size_t raw_bytes_size = (size_t)ops->width * s->st20_pg.size;

  s->st20_bytes_in_line =
      (raw_bytes_size + s->st20_pg.coverage - 1) / s->st20_pg.coverage;
  s->st20_linesize = s->st20_bytes_in_line;
  if (ops->linesize > s->st20_linesize)
    s->st20_linesize = ops->linesize;
  else if (ops->linesize) {
    err("%s(%d), invalid linesize %u\n", __func__, s->idx, ops->linesize);
    return -EINVAL;
  }
  s->st20_fb_size = s->st20_linesize * ops->height;
  if (ops->interlaced) s->st20_fb_size = s->st20_fb_size >> 1;
  return 0;
}

/* makes the detected format the session's (calls the app) and gets its frames */
static int rv_detect_apply(struct st_rx_video_session_impl* s,
                           enum mtl_session_port s_port) {
  struct st20_rx_ops* ops = &s->ops;
  struct st_rx_video_detector* detector = &s->detector;
  struct st20_detect_meta* meta = &detector->meta;
  int ret;

  ops->width = meta->width;
  ops->height = meta->height;
  ops->fps = meta->fps;
  ops->packing = meta->packing;
  ops->interlaced = meta->interlaced;
  if (ops->notify_detected && (ops->flags & ST20_RX_FLAG_AUTO_DETECT)) {
    struct st20_detect_reply reply = {0};
    ret = ops->notify_detected(ops->priv, meta, &reply);
    if (ret < 0) {
      err("%s(%d), notify_detected return fail %d\n", __func__, s->idx, ret);
      rv_detect_change_status(s, ST20_DETECT_STAT_FAIL);
      return ret;
    }
    s->slice_lines = reply.slice_lines;
    s->st20_uframe_size = reply.uframe_size;
    info("%s(%d), detected, slice_lines %u, uframe_size %" PRIu64 "\n", __func__, s->idx,
         s->slice_lines, s->st20_uframe_size);
  }
  if (!s->slice_lines) s->slice_lines = ops->height / 32;
  s->slice_size = ops->width * s->slice_lines * s->st20_pg.size / s->st20_pg.coverage;
  s->st20_frames_cnt = ops->framebuff_cnt;
  s->st20_frame_size = ops->width * ops->height * s->st20_pg.size / s->st20_pg.coverage;
  if (ops->interlaced) s->st20_frame_size = s->st20_frame_size >> 1;
  ret = rv_init_fb_layout(s, ops);
  if (ret < 0) return ret;
  /* at least 1000 byte for each packet */
  s->st20_frame_bitmap_size = s->st20_frame_size / 1000 / 8;
  /* one line at line 2 packets for all the format */
  if (s->st20_frame_bitmap_size < ops->height * 2 / 8)
    s->st20_frame_bitmap_size = ops->height * 2 / 8;
  ret = rv_init_sw(rv_get_impl(s), s->parent, s, NULL);
  if (ret < 0) {
    err("%s(%d), rv_init_sw fail %d\n", __func__, s->idx, ret);
    rv_uinit_sw(rv_get_impl(s), s);
    rv_detect_change_status(s, ST20_DETECT_STAT_FAIL);
    return ret;
  }
  rv_mgr_update(s->parent); /* update mgr since we has new advice sleep us */
  rv_detect_change_status(s, ST20_DETECT_STAT_SUCCESS);
  info("st20 detected(%d,%d): width: %d, height: %d, fps: %f\n", s->idx, s_port,
       meta->width, meta->height, st_frame_rate(meta->fps));
  info("st20 detected(%d,%d): packing: %d, field: %s, pkts per %s: %d\n", s->idx, s_port,
       meta->packing, meta->interlaced ? "interlaced" : "progressive",
       meta->interlaced ? "field" : "frame", detector->pkt_per_frame);
  return RV_PKT_NEXT;
}

static __rte_always_inline void rv_detect_pkt_shape(struct st_rx_video_detector* detector,
                                                    bool continuation,
                                                    uint32_t payload_length) {
  /* detect continuous bit */
  if (continuation) detector->single_line = false;
  /* detect bpm */
  if (payload_length % 180 != 0) detector->bpm = false;
}

/* counts a frame or field marker, works the format out at the fourth; rare: noinline */
static __rte_noinline int rv_detect_frame(struct st_rx_video_session_impl* s,
                                          enum mtl_session_port s_port, uint32_t tmstamp,
                                          uint16_t line1_number) {
  struct st_rx_video_detector* detector = &s->detector;
  struct st20_detect_meta* meta = &detector->meta;

  if (detector->frame_num < 3) {
    detector->rtp_tm[detector->frame_num] = tmstamp;
    detector->pkt_num[detector->frame_num] =
        (int)s->port_user_stats.common.stat_pkts_received;
    detector->frame_num++;
  } else {
    rv_detector_calc_dimension(s, detector, line1_number);
    rv_detector_calc_fps(s, detector);
    rv_detector_calc_n_packet(s, detector);
    rv_detector_calc_packing(detector);
    detector->frame_num = 0;
  }
  if (meta->fps == ST_FPS_MAX || meta->packing == ST20_PACKING_MAX) return RV_PKT_NEXT;
  if (!meta->height) {
    rv_detect_change_status(s, ST20_DETECT_STAT_FAIL);
    err("%s(%d,%d): st20 failed to detect dimension, max_line: %d\n", __func__, s->idx,
        s_port, line1_number);
    return RV_PKT_NEXT;
  }
  return rv_detect_apply(s, s_port);
}

/* handles one packet of the format detection, on the main port only */
static int rv_handle_detect_pkt(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                                enum mtl_session_port s_port, bool slot_owner) {
  int ret;
  struct st20_detect_meta* meta = &s->detector.meta;
  size_t hdr_offset =
      sizeof(struct st_rfc4175_video_hdr) - sizeof(struct st20_rfc4175_rtp_hdr);
  struct st20_rfc4175_rtp_hdr* rtp =
      rte_pktmbuf_mtod_offset(mbuf, struct st20_rfc4175_rtp_hdr*, hdr_offset);
  void* payload = &rtp[1];
  uint16_t line1_number = ntohs(rtp->row_number);
  uint16_t line1_offset = ntohs(rtp->row_offset);
  /* detect field bit */
  if (line1_number & ST20_SECOND_FIELD) meta->interlaced = true;
  line1_number &= ~ST20_SECOND_FIELD;
  struct st20_rfc4175_extra_rtp_hdr* extra_rtp = NULL;
  if (line1_offset & ST20_SRD_OFFSET_CONTINUATION) {
    line1_offset &= ~ST20_SRD_OFFSET_CONTINUATION;
    extra_rtp = payload;
    payload += sizeof(*extra_rtp);
  }
  uint32_t payload_length = ntohs(rtp->row_length);
  if (extra_rtp) payload_length += ntohs(extra_rtp->row_length);
  uint32_t tmstamp = ntohl(rtp->base.tmstamp);
  uint8_t payload_type = rtp->base.payload_type;
  MTL_MAY_UNUSED(slot_owner);

  /* only detect on the main port */
  if (MTL_SESSION_PORT_P != s_port) return 0;

  ret = rv_pkt_check_rtp(s, s_port, payload_type, &rtp->base);
  if (ret <= 0) return ret;
  rv_detect_pkt_shape(&s->detector, extra_rtp != NULL, payload_length);
  /* on frame/field marker bit */
  if (rtp->base.marker) {
    ret = rv_detect_frame(s, s_port, tmstamp, line1_number);
    if (ret <= 0) return ret;
  }

  s->port_user_stats.common.stat_pkts_received++;
  return 0;
}

static bool rv_simulate_pkt_loss(struct st_rx_video_session_impl* s) {
  if (s->burst_loss_cnt == 0) {
    /* create a burst of pkt loss at fixed rate */
    if (rte_drand() < s->sim_loss_rate) {
      /* burst_loss_cnt at least 1 to prevent underflow */
      s->burst_loss_cnt = (uint16_t)(rte_rand_max(s->burst_loss_max) + 1);
    } else {
      return false;
    }
  }
  /* continue drop pkt in current burst */
  s->burst_loss_cnt--;
  dbg("%s(%d,%" PRIu64 "), drop as simulate pkt loss\n", __func__, s->idx,
      s->port_user_stats.stat_pkts_simulate_loss);
  s->port_user_stats.stat_pkts_simulate_loss++;
  return true;
}

enum rv_burst_opt {
  RV_BURST_LOSS_RTCP = 1 << 0, /* test each packet for simulated loss and rtcp */
  RV_BURST_DETECT = 1 << 1,    /* hand the rest of the burst on once detection ends */
};

/* prefetches the next packet's header line, and with warm_payload its payload line */
static __rte_always_inline void rv_burst_prefetch(struct rte_mbuf** mbuf, uint16_t i,
                                                  uint16_t nb, bool warm_payload) {
#ifdef MTL_HAS_RX_VIDEO_PKT_PREFETCH
  /* likely: every packet of a burst but its last */
  if (likely(i + 1 < nb)) {
    const uint8_t* next_pkt = rte_pktmbuf_mtod(mbuf[i + 1], const uint8_t*);
    rte_prefetch0(next_pkt);
    /* likely: true for the frame and st22 bursts without dma; without the hint gcc
     * moves this prefetch out of the loop's straight line */
    if (likely(warm_payload)) rte_prefetch0(next_pkt + RTE_CACHE_LINE_SIZE);
  }
#else
  MTL_MAY_UNUSED(mbuf);
  MTL_MAY_UNUSED(i);
  MTL_MAY_UNUSED(nb);
  MTL_MAY_UNUSED(warm_payload);
#endif
}

/* true when simulated loss drops the packet; else feeds its rtp header to rtcp */
static __rte_always_inline bool rv_burst_loss_rtcp(struct st_rx_video_session_impl* s,
                                                   enum mtl_session_port s_port,
                                                   struct rte_mbuf** mbuf, uint16_t i) {
  /* unlikely: simulated loss is a test feature */
  if (unlikely(s->ops.flags & ST20_RX_FLAG_SIMULATE_PKT_LOSS) && rv_simulate_pkt_loss(s))
    return true;
  if (s->rtcp_rx[s_port]) {
    struct st_rfc3550_rtp_hdr* rtp = rte_pktmbuf_mtod_offset(
        mbuf[i], struct st_rfc3550_rtp_hdr*, sizeof(struct mt_udp_hdr));
    mt_rtcp_rx_parse_rtp_packet(s->rtcp_rx[s_port], rtp);
  }
  return false;
}

static __rte_always_inline void rv_burst_account(struct st_rx_video_session_impl* s,
                                                 enum mtl_session_port s_port,
                                                 struct rte_mbuf** mbuf, uint16_t i,
                                                 int handler_ret) {
  if (handler_ret < 0) {
    s->port_user_stats.common.port[s_port].err_packets++;
  } else {
    s->port_user_stats.stat_bytes_received += mbuf[i]->pkt_len;
    s->port_user_stats.common.port[s_port].packets++;
    s->port_user_stats.common.port[s_port].bytes += mbuf[i]->pkt_len;
  }
}

/* warm_payload only helps a cpu copy out of this mbuf: header split copies from
 * mbuf->next, and dma takes the large payloads */
static __rte_always_inline int rv_handle_burst(
    struct st_rx_video_session_impl* s, struct rte_mbuf** mbuf, uint16_t nb,
    enum mtl_session_port s_port, bool slot_owner,
    int (*handler)(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                   enum mtl_session_port s_port, bool slot_owner),
    unsigned int opts, bool warm_payload) {
  int ret = 0;
  uint16_t i;

  /* now dispatch the pkts to handler */
  for (i = 0; i < nb; i++) {
    rv_burst_prefetch(mbuf, i, nb, warm_payload);
    if ((opts & RV_BURST_LOSS_RTCP) && rv_burst_loss_rtcp(s, s_port, mbuf, i)) continue;
    int handler_ret = handler(s, mbuf[i], s_port, slot_owner);
    rv_burst_account(s, s_port, mbuf, i, handler_ret);
    ret += handler_ret;
    if ((opts & RV_BURST_DETECT) && s->detector.status != ST20_DETECT_STAT_DETECTING)
      break;
  }

  /* detection ended: the rest of the burst goes to the burst function it selected */
  if ((opts & RV_BURST_DETECT) && i < nb)
    ret += s->handle_burst(s, &mbuf[i + 1], nb - i - 1, s_port, slot_owner);
  return ret;
}

static int rv_handle_plain_st20_burst(struct st_rx_video_session_impl* s,
                                      struct rte_mbuf** mbuf, uint16_t nb,
                                      enum mtl_session_port s_port, bool slot_owner) {
  MTL_MAY_UNUSED(slot_owner);
  return rv_handle_burst(s, mbuf, nb, s_port, true, rv_handle_st20_pkt, 0, true);
}

static int rv_handle_st20_burst(struct st_rx_video_session_impl* s,
                                struct rte_mbuf** mbuf, uint16_t nb,
                                enum mtl_session_port s_port, bool slot_owner) {
  return rv_handle_burst(s, mbuf, nb, s_port, slot_owner, rv_handle_st20_pkt,
                         RV_BURST_LOSS_RTCP, !s->dma_dev);
}

static int rv_handle_st22_burst(struct st_rx_video_session_impl* s,
                                struct rte_mbuf** mbuf, uint16_t nb,
                                enum mtl_session_port s_port, bool slot_owner) {
  return rv_handle_burst(s, mbuf, nb, s_port, slot_owner, rv_handle_st22_pkt,
                         RV_BURST_LOSS_RTCP, !s->dma_dev);
}

static int rv_handle_rtp_burst(struct st_rx_video_session_impl* s, struct rte_mbuf** mbuf,
                               uint16_t nb, enum mtl_session_port s_port,
                               bool slot_owner) {
  return rv_handle_burst(s, mbuf, nb, s_port, slot_owner, rv_handle_rtp_pkt,
                         RV_BURST_LOSS_RTCP, false);
}

static int rv_handle_hdr_split_burst(struct st_rx_video_session_impl* s,
                                     struct rte_mbuf** mbuf, uint16_t nb,
                                     enum mtl_session_port s_port, bool slot_owner) {
  return rv_handle_burst(s, mbuf, nb, s_port, slot_owner, rv_handle_hdr_split_pkt,
                         RV_BURST_LOSS_RTCP, false);
}

static int rv_handle_detect_burst(struct st_rx_video_session_impl* s,
                                  struct rte_mbuf** mbuf, uint16_t nb,
                                  enum mtl_session_port s_port, bool slot_owner) {
  return rv_handle_burst(s, mbuf, nb, s_port, slot_owner, rv_handle_detect_pkt,
                         RV_BURST_LOSS_RTCP | RV_BURST_DETECT, false);
}

static int rv_handle_detect_err_burst(struct st_rx_video_session_impl* s,
                                      struct rte_mbuf** mbuf, uint16_t nb,
                                      enum mtl_session_port s_port, bool slot_owner) {
  return rv_handle_burst(s, mbuf, nb, s_port, slot_owner, rv_handle_detect_err,
                         RV_BURST_LOSS_RTCP, false);
}

/* dumps the packets a pcap capture still needs, and stops it once it has them all */
static __rte_always_inline void rv_pcap_burst(struct st_rx_video_session_impl* s,
                                              enum mtl_session_port s_port,
                                              struct rte_mbuf** mbuf, uint16_t nb) {
  struct mt_rx_pcap* pcap = &s->pcap[s_port];

  if (pcap->required_pkts) {
    if (pcap->dumped_pkts < pcap->required_pkts) {
      rv_dump_pcap(s, mbuf, RTE_MIN(nb, pcap->required_pkts - pcap->dumped_pkts), s_port);
    } else { /* got enough packets, stop dumping */
      rv_stop_pcap(s, s_port);
    }
  }
}

static __rte_always_inline uint16_t rv_pkt_ring_burst(struct st_rx_video_session_impl* s,
                                                      struct rte_mbuf** mbuf,
                                                      uint16_t nb) {
  unsigned int n =
      rte_ring_sp_enqueue_bulk(s->pkt_lcore_ring, (void**)&mbuf[0], nb, NULL);
  for (uint16_t i = 0; i < (uint16_t)n; i++) rte_mbuf_refcnt_update(mbuf[i], 1);
  nb -= n; /* n is zero or nb */
  s->port_user_stats.stat_pkts_enqueue_fallback += nb;
  return nb;
}

/* rx records no stop reason: each dropped packet bumps its stat_pkts_*; the summed
 * handler return is only for a dbg */
static int rv_burst(struct st_rx_video_session_impl* s, enum mtl_session_port s_port,
                    struct rte_mbuf** mbuf, uint16_t nb) {
  if (!s->attached) {
    dbg("%s(%d,%d), session not ready\n", __func__, s->idx, s_port);
    return -EIO;
  }

  struct rte_ring* pkt_ring = s->pkt_lcore_ring;
  bool slot_owner = pkt_ring ? false : true;

  rv_pcap_burst(s, s_port, mbuf, nb);
  if (pkt_ring) nb = rv_pkt_ring_burst(s, mbuf, nb);
  if (!nb) return 0;

  return s->handle_burst(s, mbuf, nb, s_port, slot_owner);
}

/* reaps the dma copies done (may end a frame), clears dma_copy; true when none is left */
static __rte_always_inline bool rv_dma_poll(struct st_rx_video_session_impl* s) {
  bool idle = true;

  if (s->dma_dev) {
    rv_dma_dequeue(s);
    /* check if has pending pkts in dma */
    if (!mt_dma_empty(s->dma_dev)) idle = false;
  }
  s->dma_copy = false;
  return idle;
}

/* submits the dma copies the bursts of this visit queued */
static __rte_always_inline void rv_dma_submit(struct st_rx_video_session_impl* s) {
  if (s->dma_copy && s->dma_dev) mt_dma_submit(s->dma_dev);
}

/* starts or stops the pcap dump as the usdt probe gets attached or detached */
static __rte_always_inline void rv_usdt_pcap(struct st_rx_video_session_impl* s,
                                             int s_port) {
  struct mt_rx_pcap* pcap = &s->pcap[s_port];

  if (MT_USDT_ST20_RX_PCAP_DUMP_ENABLED()) {
    if (!pcap->usdt_dump) {
      int estimated_total_pkts = (int)(s->st20_frame_size / ST_VIDEO_BPM_SIZE);
      /* dump 5 frames */
      rv_start_pcap(s, s_port, estimated_total_pkts * 5, false, NULL);
      pcap->usdt_dump = true;
    }
  } else {
    if (pcap->usdt_dump) {
      rv_stop_pcap(s, s_port);
      pcap->usdt_dump = false;
    }
  }
}

/* counts the burst and writes the timing parser inputs (burst count, continuous burst) */
static __rte_always_inline void rv_burst_stats(struct st_rx_video_session_impl* s,
                                               int s_port, uint16_t rv) {
  s->cur_succ_burst_cnt = rv;
  if (!rv) {
    s->in_continuous_burst[s_port] = false;
    return;
  }
  s->port_user_stats.stat_burst_succ_cnt++;
  s->port_user_stats.stat_burst_pkts_sum += rv;
  if ((uint64_t)rv > s->port_user_stats.stat_burst_pkts_max) {
    s->port_user_stats.stat_burst_pkts_max = rv;
  }
  if (rv >= (s->rx_burst_size / 2)) {
    s->in_continuous_burst[s_port] = true;
  }
}

static int rv_uinit_hw(struct st_rx_video_session_impl* s) {
  int num_port = s->ops.num_port;

  for (int i = 0; i < num_port; i++) {
    if (s->rxq[i]) {
      mt_rxq_put(s->rxq[i]);
      s->rxq[i] = NULL;
    }
  }

  return 0;
}

static int rv_init_hw(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  struct st20_rx_ops* ops = &s->ops;
  int idx = s->idx, num_port = ops->num_port;
  struct mt_rxq_flow flow;
  enum mtl_port port;
  uint64_t bps;

  for (int i = 0; i < num_port; i++) {
    port = mt_port_logic2phy(s->port_maps, i);

    memset(&flow, 0, sizeof(flow));
    bps = 0;
    st20_get_bandwidth_bps((int)ops->width, (int)ops->height, ops->fmt, ops->fps,
                           ops->interlaced, &bps);
    flow.bytes_per_sec = bps / 8;
    mt_memcpy(flow.dip_addr, ops->ip_addr[i], MTL_IP_ADDR_LEN);
    if (mt_is_multicast_ip(flow.dip_addr))
      mt_memcpy(flow.sip_addr, ops->mcast_sip_addr[i], MTL_IP_ADDR_LEN);
    else
      mt_memcpy(flow.sip_addr, mt_sip_addr(impl, port), MTL_IP_ADDR_LEN);
    flow.dst_port = s->st20_dst_port[i];
    if (rv_is_hdr_split(s)) {
      flow.flags |= MT_RXQ_FLOW_F_HDR_SPLIT;
#ifdef ST_HAS_DPDK_HDR_SPLIT
      flow.hdr_split_mbuf_cb_priv = s;
      flow.hdr_split_mbuf_cb = rv_hdr_split_mbuf_cb;
#else
      err("%s(%d), no hdr_split support on this build\n", __func__, idx);
      return -ENOTSUP;
#endif
    }
    if (mt_has_cni_rx(impl, port)) flow.flags |= MT_RXQ_FLOW_F_FORCE_CNI;

    /* no flow for data path only */
    if (ops->flags & ST20_RX_FLAG_DATA_PATH_ONLY) {
      info("%s(%d), rxq get without flow for port %d as data path only\n", __func__,
           s->idx, i);
      s->rxq[i] = mt_rxq_get(impl, port, NULL);
    } else {
      s->rxq[i] = mt_rxq_get(impl, port, &flow);
    }
    if (!s->rxq[i]) return -EIO;
    info("%s(%d), port(l:%d,p:%d), queue %d udp %d\n", __func__, idx, i, port,
         rv_queue_id(s, i), flow.dst_port);
  }

  return 0;
}

static int rv_uinit_mcast(struct mtl_main_impl* impl,
                          struct st_rx_video_session_impl* s) {
  struct st20_rx_ops* ops = &s->ops;
  enum mtl_port port;

  for (int i = 0; i < ops->num_port; i++) {
    if (!s->mcast_joined[i]) continue;
    port = mt_port_logic2phy(s->port_maps, i);
    mt_mcast_leave(impl, mt_ip_to_u32(ops->ip_addr[i]),
                   mt_ip_to_u32(ops->mcast_sip_addr[i]), port);
  }

  return 0;
}

static int rv_init_mcast(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  struct st20_rx_ops* ops = &s->ops;
  int ret;
  enum mtl_port port;

  for (int i = 0; i < ops->num_port; i++) {
    if (!mt_is_multicast_ip(ops->ip_addr[i])) continue;
    port = mt_port_logic2phy(s->port_maps, i);
    if (ops->flags & ST20_RX_FLAG_DATA_PATH_ONLY) {
      info("%s(%d), skip mcast join for port %d\n", __func__, s->idx, i);
      return 0;
    }
    ret = mt_mcast_join(impl, mt_ip_to_u32(ops->ip_addr[i]),
                        mt_ip_to_u32(ops->mcast_sip_addr[i]), port);
    if (ret < 0) return ret;
    s->mcast_joined[i] = true;
  }

  return 0;
}

static int rv_init_rtcp_uhdr(struct mtl_main_impl* impl,
                             struct st_rx_video_session_impl* s,
                             enum mtl_session_port s_port, struct mt_udp_hdr* uhdr) {
  int idx = s->idx;
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  int ret;
  struct rte_ether_hdr* eth = &uhdr->eth;
  struct rte_ipv4_hdr* ipv4 = &uhdr->ipv4;
  struct rte_udp_hdr* udp = &uhdr->udp;
  struct st20_rx_ops* ops = &s->ops;
  uint8_t* dip = ops->ip_addr[s_port];
  uint8_t* sip = mt_sip_addr(impl, port);
  struct rte_ether_addr* d_addr = mt_eth_d_addr(eth);

  /* ether hdr */
  ret = mt_dst_ip_mac(impl, dip, d_addr, port, impl->arp_timeout_ms);
  if (ret < 0) {
    err("%s(%d), get mac fail %d for %d.%d.%d.%d\n", __func__, idx, ret, dip[0], dip[1],
        dip[2], dip[3]);
    return ret;
  }

  ret = mt_macaddr_get(impl, port, mt_eth_s_addr(eth));
  if (ret < 0) {
    err("%s(%d), macaddr get fail %d for port %d\n", __func__, idx, ret, s_port);
    return ret;
  }
  eth->ether_type = htons(RTE_ETHER_TYPE_IPV4);

  /* ipv4 hdr */
  memset(ipv4, 0x0, sizeof(*ipv4));
  ipv4->version_ihl = (4 << 4) | (sizeof(struct rte_ipv4_hdr) / 4);
  ipv4->time_to_live = 64;
  ipv4->type_of_service = 0;
  ipv4->fragment_offset = MT_IP_DONT_FRAGMENT_FLAG;
  ipv4->next_proto_id = IPPROTO_UDP;
  mt_memcpy(&ipv4->src_addr, sip, MTL_IP_ADDR_LEN);
  mt_memcpy(&ipv4->dst_addr, dip, MTL_IP_ADDR_LEN);

  /* udp hdr */
  udp->src_port = htons(s->st20_dst_port[s_port] + 1);
  udp->dst_port = htons(s->st20_dst_port[s_port] + 1);
  udp->dgram_cksum = 0;

  return 0;
}

static int rv_init_rtcp(struct mtl_main_impl* impl, struct st_rx_video_sessions_mgr* mgr,
                        struct st_rx_video_session_impl* s) {
  int idx = s->idx;
  int mgr_idx = mgr->idx;
  struct st20_rx_ops* ops = &s->ops;
  enum mtl_port port;

  for (int i = 0; i < ops->num_port; i++) {
    port = mt_port_logic2phy(s->port_maps, i);
    struct mt_udp_hdr uhdr;
    memset(&uhdr, 0x0, sizeof(uhdr));
    int ret = rv_init_rtcp_uhdr(impl, s, i, &uhdr);
    if (ret < 0) return ret;
    char name[MT_RTCP_MAX_NAME_LEN];
    snprintf(name, sizeof(name), ST_RX_VIDEO_PREFIX "M%dS%dP%d", mgr_idx, idx, i);
    if (!ops->rtcp.nack_interval_us)
      ops->rtcp.nack_interval_us = 250; /* default 250 us */
    if (!ops->rtcp.seq_bitmap_size) ops->rtcp.seq_bitmap_size = 64;
    struct mt_rtcp_rx_ops rtcp_ops = {
        .port = port,
        .name = name,
        .udp_hdr = &uhdr,
        .nacks_send_interval = (uint64_t)(ops->rtcp.nack_interval_us * NS_PER_US),
        .seq_bitmap_size = ops->rtcp.seq_bitmap_size,
        .seq_skip_window = ops->rtcp.seq_skip_window, /* this can be 0 */
    };
    s->rtcp_rx[i] = mt_rtcp_rx_create(impl, &rtcp_ops);
    if (!s->rtcp_rx[i]) {
      err("%s(%d,%d), mt_rtcp_rx_create fail on port %d\n", __func__, mgr_idx, idx, i);
      return -EIO;
    }
  }

  return 0;
}

static int rv_uinit_rtcp(struct st_rx_video_session_impl* s) {
  for (int i = 0; i < s->ops.num_port; i++) {
    if (s->rtcp_rx[i]) {
      mt_rtcp_rx_free(s->rtcp_rx[i]);
      s->rtcp_rx[i] = NULL;
    }
  }

  return 0;
}

/* selects the session's burst variant, at attach and on every detect status change */
static void rv_select_handle_burst(struct st_rx_video_session_impl* s) {
  if (st20_is_frame_type(s->ops.type)) {
    enum st20_detect_status detect_status = s->detector.status;
    if (detect_status == ST20_DETECT_STAT_DETECTING) {
      s->handle_burst = rv_handle_detect_burst;
    } else if ((detect_status != ST20_DETECT_STAT_SUCCESS) &&
               (detect_status != ST20_DETECT_STAT_DISABLED)) {
      s->handle_burst = rv_handle_detect_err_burst;
    } else {
      if (rv_is_st22(s))
        s->handle_burst = rv_handle_st22_burst;
      else if (rv_is_hdr_split(s))
        s->handle_burst = rv_handle_hdr_split_burst;
      /* !pkt_lcore_ring: a pkt lcore session's ring-full fallback handles pkts on this
       * path, and the plain burst hard-codes slot_owner true. A new per-packet feature
       * adds a term here (kFeatures in rx_burst_select_test.cpp fails until it does) */
      else if (!s->pkt_lcore_ring && !s->dma_dev &&
               !(s->ops.flags & ST20_RX_FLAG_SIMULATE_PKT_LOSS) &&
               !(s->ops.flags & ST20_RX_FLAG_ENABLE_RTCP) && !s->enable_timing_parser &&
               !s->st20_uframe_size && (s->ops.type != ST20_TYPE_SLICE_LEVEL))
        s->handle_burst = rv_handle_plain_st20_burst;
      else
        s->handle_burst = rv_handle_st20_burst;
    }
  } else {
    s->handle_burst = rv_handle_rtp_burst;
  }
}

static int rv_uinit(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  rv_stop_pcap_dump(s);
  rv_uinit_rtcp(s);
  rv_uinit_mcast(impl, s);
  rv_uinit_sw(impl, s);
  rv_uinit_hw(s);
  return 0;
}

static void rv_slot_clear(struct st_rx_video_session_impl* s,
                          struct st_rx_video_slot_impl* slot) {
  if (!slot) return;

  slot->frame = NULL;

  rv_slot_init_frame_size(slot);
  slot->tmstamp = -1;
  slot->seq_id_base = 0;
  slot->seq_id_base_u32 = 0;
  slot->seq_id_got = false;
  slot->pkts_received = 0;
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) slot->pkts_recv_per_port[i] = 0;
  slot->loss_pending = false;
  slot->timestamp_first_pkt = 0;
  slot->second_field = false;
  slot->st22_payload_length = 0;
  slot->st22_box_hdr_length = 0;
  slot->last_pkt_idx[MTL_SESSION_PORT_P] = -1;
  slot->last_pkt_idx[MTL_SESSION_PORT_R] = -1;
  memset(&slot->meta, 0, sizeof(slot->meta));
  memset(&slot->st22_meta, 0, sizeof(slot->st22_meta));
  if (slot->frame_bitmap && s->st20_frame_bitmap_size)
    memset(slot->frame_bitmap, 0, s->st20_frame_bitmap_size);
  if (slot->slice_info) memset(slot->slice_info, 0, sizeof(*slot->slice_info));
}

static void rv_session_reset(struct st_rx_video_session_impl* s,
                             bool init_stat_time_now) {
  if (!s) return;

  s->slot_idx = -1;
  s->dma_slot = NULL;
  s->dma_copy = false;
  s->dma_flush_failed = false;
  s->dma_flush_fail_tmstamp = 0;
  s->st22_expect_frame_size = 0;
  s->st22_expect_size_per_frame = 0;
  s->st20_frame_pkts = 0;
  s->usdt_frame_cnt = 0;
  s->burst_loss_cnt = 0;
  s->stat_last_time = init_stat_time_now ? mt_get_monotonic_time() : 0;
  s->cpu_busy_score = 0;
  s->dma_busy_score = 0;
  s->stat_consecutive_busy_intervals = 0;
  s->stat_pkts_pool_empty = 0;
  s->stat_pkts_pool_empty_snap = 0;
  s->stat_dma_flush_timeouts = 0;
  s->stat_dma_flush_timeouts_snap = 0;

  memset(&s->port_user_stats, 0, sizeof(s->port_user_stats));
  memset(&s->stat_snapshot, 0, sizeof(s->stat_snapshot));
  for (int i = 0; i < MTL_SESSION_PORT_MAX; i++) {
    s->redundant_error_cnt[i] = 0;
    s->in_continuous_burst[i] = false;
  }

  rte_atomic32_set(&s->stat_frames_received, 0);
  rte_atomic32_set(&s->cbs_incomplete_frame_cnt, 0);
  rte_atomic32_set(&s->dma_previous_busy_cnt, 0);
  if (s->tp) memset(s->tp, 0, sizeof(*s->tp));
  mt_stat_u64_init(&s->stat_time);

  rv_frames_reset(s);
  for (int i = 0; i < ST_VIDEO_RX_REC_NUM_OFO; i++) {
    rv_slot_clear(s, &s->slots[i]);
    s->slots[i].idx = i;
  }
}

/* the time of a session's pkts below which rv_attach() warns about a port's rx ring */
#define ST_RX_VIDEO_RING_MIN_NS (750 * 1000)

static void rv_warn_rx_ring_time(struct mtl_main_impl* impl,
                                 struct st_rx_video_session_impl* s, int pkts_per_frame) {
  double pkts_per_ns = pkts_per_frame / s->frame_time;

  for (int i = 0; i < s->ops.num_port; i++) {
    enum mtl_port port = s->port_maps[i];
    /* a non-DPDK port keeps MT_DEV_RX_DESC whatever nb_rx_desc says */
    if (!mt_drv_dpdk_based(impl, port)) continue;
    uint16_t nb_rx_desc = mt_if_nb_rx_desc(impl, port);
    double ring_ns = nb_rx_desc / pkts_per_ns;

    if (ring_ns >= ST_RX_VIDEO_RING_MIN_NS) continue;
    warn(
        "%s(%d,%d), rx ring of %u desc holds %.2f ms of this session's pkts, a longer "
        "scheduler stall drops pkts; nb_rx_desc %u or more holds %.2f ms\n",
        __func__, s->idx, i, nb_rx_desc, ring_ns / NS_PER_MS,
        (unsigned int)(ST_RX_VIDEO_RING_MIN_NS * pkts_per_ns) + 1,
        (double)ST_RX_VIDEO_RING_MIN_NS / NS_PER_MS);
  }
}

static int rv_init_ports(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s,
                         struct st20_rx_ops* ops) {
  int idx = s->idx, num_port = ops->num_port;
  char* ports[MTL_SESSION_PORT_MAX];
  int ret;

  for (int i = 0; i < num_port; i++) ports[i] = ops->port[i];
  ret = mt_build_port_map(impl, ports, s->port_maps, num_port);
  if (ret < 0) return ret;

  for (int i = 0; i < num_port; i++) {
    s->st20_dst_port[i] = (ops->udp_port[i]) ? (ops->udp_port[i]) : (10000 + idx * 2);
  }
  return 0;
}

/* the pgroup, the frame time, the sizes of line, slice and frame, and an estimated trs */
static int rv_init_format(struct st_rx_video_session_impl* s, struct st20_rx_ops* ops,
                          struct st22_rx_ops* st22_ops) {
  int idx = s->idx;
  struct st_fps_timing fps_tm;
  int ret;

  ret = st20_get_pgroup(ops->fmt, &s->st20_pg);
  if (ret < 0) {
    err("%s(%d), get pgroup fail %d\n", __func__, idx, ret);
    return ret;
  }
  ret = st_get_fps_timing(ops->fps, &fps_tm);
  if (ret < 0) {
    err("%s(%d), invalid fps %d\n", __func__, idx, ops->fps);
    return ret;
  }

  s->frame_time = (double)1000000000.0 * fps_tm.den / fps_tm.mul;
  s->frame_time_sampling = (double)(fps_tm.sampling_clock_rate) * fps_tm.den / fps_tm.mul;
  ret = rv_init_fb_layout(s, ops);
  if (ret < 0) return ret;
  s->slice_lines = ops->slice_lines;
  if (!s->slice_lines) s->slice_lines = ops->height / 32;
  s->slice_size = ops->width * s->slice_lines * s->st20_pg.size / s->st20_pg.coverage;
  s->st20_frames_cnt = ops->framebuff_cnt;
  if (st22_ops) {
    s->st20_frame_size = st22_ops->framebuff_max_size;
    s->st20_fb_size = s->st20_frame_size;
  } else {
    s->st20_frame_size = ops->width * ops->height * s->st20_pg.size / s->st20_pg.coverage;
    if (ops->interlaced) s->st20_frame_size = s->st20_frame_size >> 1;
  }
  s->st20_uframe_size = ops->uframe_size;
  /* at least 800 byte for each packet */
  s->st20_frame_bitmap_size = s->st20_frame_size / 800 / 8;
  /* one line at line 2 packets for all the format */
  if (s->st20_frame_bitmap_size < ops->height * 2 / 8)
    s->st20_frame_bitmap_size = ops->height * 2 / 8;

  int estimated_total_pkts = (int)(s->st20_frame_size / ST_VIDEO_BPM_SIZE);
  s->trs = s->frame_time / estimated_total_pkts;
  return 0;
}

/* the name, the burst size and the optional features */
static void rv_init_options(struct st_rx_video_sessions_mgr* mgr,
                            struct st_rx_video_session_impl* s, struct st20_rx_ops* ops,
                            struct st22_rx_ops* st22_ops) {
  int idx = s->idx;

  if (st20_is_frame_type(ops->type) && (ops->flags & ST20_RX_FLAG_HDR_SPLIT)) {
    s->is_hdr_split = true;
    info("%s(%d), hdr_split enabled in ops\n", __func__, idx);
  }
  if (st22_ops) s->st22_ops_flags = st22_ops->flags;
  if (ops->name) {
    snprintf(s->ops_name, sizeof(s->ops_name), "%s", ops->name);
  } else {
    snprintf(s->ops_name, sizeof(s->ops_name), "RX_VIDEO_M%dS%d", mgr->idx, idx);
  }

  if (ops->rx_burst_size) {
    s->rx_burst_size = ops->rx_burst_size;
    info("%s(%d), user customized rx_burst_size %u\n", __func__, idx, s->rx_burst_size);
  } else {
    s->rx_burst_size = 128;
  }

  /* init simulated packet loss for test usage */
  if (s->ops.flags & ST20_RX_FLAG_SIMULATE_PKT_LOSS) {
    uint16_t burst_loss_max = 1;
    float sim_loss_rate = (float)0.1;
    if (ops->rtcp.burst_loss_max) burst_loss_max = ops->rtcp.burst_loss_max;
    if (ops->rtcp.sim_loss_rate > 0.0 && ops->rtcp.sim_loss_rate < 1.0)
      sim_loss_rate = ops->rtcp.sim_loss_rate;
    s->burst_loss_max = burst_loss_max;
    s->sim_loss_rate = sim_loss_rate;
    info("%s(%d), simulated packet loss max burst %u rate %f\n", __func__, idx,
         burst_loss_max, sim_loss_rate);
  }

  s->dma_nb_desc = 128;
  s->dma_slot = NULL;
  s->dma_dev = NULL;
  if (ops->flags & ST20_RX_FLAG_TIMING_PARSER_STAT) {
    info("%s(%d), enable the timing analyze stat\n", __func__, idx);
    s->enable_timing_parser = true;
    s->enable_timing_parser_stat = true;
  }
  if (ops->flags & ST20_RX_FLAG_TIMING_PARSER_META) {
    info("%s(%d), enable the timing analyze meta\n", __func__, idx);
    s->enable_timing_parser = true;
    s->enable_timing_parser_meta = true;
  }
}

static int rv_attach(struct mtl_main_impl* impl, struct st_rx_video_sessions_mgr* mgr,
                     struct st_rx_video_session_impl* s, struct st20_rx_ops* ops,
                     struct st22_rx_ops* st22_ops) {
  int ret;
  int idx = s->idx;

  s->impl = impl;
  s->ops = *ops;
  ret = rv_init_ports(impl, s, ops);
  if (ret < 0) return ret;
  ret = rv_init_format(s, ops, st22_ops);
  if (ret < 0) return ret;
  rv_init_options(mgr, s, ops, st22_ops);
  rv_session_reset(s, true);

  ret = rv_init_hw(impl, s);
  if (ret < 0) {
    err("%s(%d), rv_init_hw fail %d\n", __func__, idx, ret);
    goto fail;
  }

  if (st20_is_frame_type(ops->type) && (!st22_ops) &&
      ((ops->flags & ST20_RX_FLAG_AUTO_DETECT) || s->enable_timing_parser)) {
    /* init sw after detected */
    ret = rv_detector_init(s);
    if (ret < 0) {
      err("%s(%d), rv_detector_init fail %d\n", __func__, idx, ret);
      goto fail;
    }
  } else {
    ret = rv_init_sw(impl, mgr, s, st22_ops);
    if (ret < 0) {
      err("%s(%d), rv_init_sw fail %d\n", __func__, idx, ret);
      goto fail;
    }
  }

  ret = rv_init_mcast(impl, s);
  if (ret < 0) {
    err("%s(%d), rv_init_mcast fail %d\n", __func__, idx, ret);
    goto fail;
  }

  if (ops->flags & ST20_RX_FLAG_ENABLE_RTCP) {
    ret = rv_init_rtcp(impl, mgr, s);
    if (ret < 0) {
      err("%s(%d), rv_init_rtcp fail %d\n", __func__, idx, ret);
      goto fail;
    }
  }

  rv_select_handle_burst(s);
  s->attached = true;
  info("%s(%d), %d frames with size %" PRIu64 "(%" PRIu64 ",%" PRIu64 "), type %d, %s\n",
       __func__, idx, s->st20_frames_cnt, s->st20_frame_size, s->st20_frame_bitmap_size,
       s->st20_uframe_size, ops->type, ops->interlaced ? "interlace" : "progressive");
  info("%s(%d), w %u h %u fmt %s packing %d pt %d flags 0x%x frame time %fms fps %f\n",
       __func__, idx, ops->width, ops->height, st20_fmt_name(ops->fmt), ops->packing,
       ops->payload_type, ops->flags, s->frame_time / NS_PER_MS,
       st_frame_rate(s->ops.fps));
  if (!st22_ops && !(ops->flags & ST20_RX_FLAG_AUTO_DETECT))
    rv_warn_rx_ring_time(impl, s, (int)(s->st20_frame_size / ST_VIDEO_BPM_SIZE));
  return 0;

fail:
  rv_uinit(impl, s);
  return ret;
}

/* calls the app's vsync event once its epoch passed */
static int rv_poll_vsync(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  struct st_vsync_info* vsync = &s->vsync;
  uint64_t cur_tsc = mt_get_tsc(impl);

  if (!vsync->init) return 0;

  if (cur_tsc > vsync->next_epoch_tsc) {
    uint64_t tsc_delta = cur_tsc - vsync->next_epoch_tsc;
    dbg("%s(%d), vsync with epochs %" PRIu64 "\n", __func__, s->idx, vsync->meta.epoch);
    s->ops.notify_event(s->ops.priv, ST_EVENT_VSYNC, &vsync->meta);
    st_vsync_calculate(impl, vsync); /* set next vsync */
    /* check tsc delta for status */
    if (tsc_delta > (uint64_t)NS_PER_MS) {
      s->port_user_stats.stat_vsync_mismatch++;
    }
  }

  return 0;
}

/* sends the rtcp nack packets of each port */
static int rv_send_nack(struct st_rx_video_session_impl* s) {
  for (int i = 0; i < s->ops.num_port; i++) {
    if (s->rtcp_rx[i]) mt_rtcp_rx_send_nack_packet(s->rtcp_rx[i]);
  }
  return 0;
}

/* runs the optional features once a visit: vsync (calls the app), rtcp nack (sends) */
static __rte_always_inline void rv_visit_features(struct mtl_main_impl* impl,
                                                  struct st_rx_video_session_impl* s) {
  /* check vsync if it has vsync flag enabled */
  if (s->ops.flags & ST20_RX_FLAG_ENABLE_VSYNC) rv_poll_vsync(impl, s);
  if (s->ops.flags & ST20_RX_FLAG_ENABLE_RTCP) rv_send_nack(s);
}

static int rv_session_visit(struct mtl_main_impl* impl,
                            struct st_rx_video_session_impl* s) {
  struct rte_mbuf* mbuf[s->rx_burst_size];
  int num_port = s->ops.num_port;
  bool done = rv_dma_poll(s);

  for (int s_port = 0; s_port < num_port; s_port++) {
    if (!s->rxq[s_port]) continue;

    rv_usdt_pcap(s, s_port);
    uint16_t rv = mt_rxq_burst(s->rxq[s_port], &mbuf[0], s->rx_burst_size);
    rv_burst_stats(s, s_port, rv);
    if (!rv) continue;

    int check_err_status = rv_burst(s, s_port, &mbuf[0], rv);
    if (check_err_status < 0) {
      dbg("%s(%d,%d), burst fail %d\n", __func__, s->idx, s_port, check_err_status);
    }
    rte_pktmbuf_free_bulk(&mbuf[0], rv);
    done = false;
  }

  rv_dma_submit(s);
  rv_visit_features(impl, s);
  return done ? MTL_TASKLET_ALL_DONE : MTL_TASKLET_HAS_PENDING;
}

static int rvs_tasklet_handler(void* priv) {
  struct st_rx_video_sessions_mgr* mgr = priv;
  struct mtl_main_impl* impl = mgr->parent;
  struct st_rx_video_session_impl* s;
  int sidx;
  int pending = MTL_TASKLET_ALL_DONE;
  uint64_t tsc_s = 0;
  bool time_measure = mt_sessions_time_measure(impl);

  for (sidx = 0; sidx < mgr->max_idx; sidx++) {
    s = rx_video_session_try_get(mgr, sidx);
    if (!s) continue;
    if (time_measure) tsc_s = mt_get_tsc(impl);

    pending += rv_session_visit(impl, s);

    if (time_measure) {
      uint64_t delta_ns = mt_get_tsc(impl) - tsc_s;
      mt_stat_u64_update(&s->stat_time, delta_ns);
    }

    rx_video_session_put(mgr, sidx);
  }

  return pending;
}

void rx_video_session_clear_cpu_busy(struct st_rx_video_session_impl* s) {
  rte_atomic32_set(&s->dma_previous_busy_cnt, 0);
  rte_atomic32_set(&s->cbs_incomplete_frame_cnt, 0);
  s->cpu_busy_score = 0;
  s->dma_busy_score = 0;
  s->imiss_busy_score = 0;
}

void rx_video_session_cal_cpu_busy(struct mtl_sch_impl* sch,
                                   struct st_rx_video_session_impl* s) {
  uint64_t avg_ns_per_loop = mt_sch_avg_ns_loop(sch);
  /* assume one taskelt can bulk 3 pkts */
  s->cpu_busy_score = (double)avg_ns_per_loop / 3 / s->trs * 100.0;
  dbg("%s(%d), avg_ns_per_loop %" PRIu64 ", trs %f, busy %f\n", __func__, s->idx,
      avg_ns_per_loop, s->trs, s->cpu_busy_score);
  s->stat_cpu_busy_score = s->cpu_busy_score;

  /* update imiss busy */
  int incomplete_frame_cnt = rte_atomic32_read(&s->cbs_incomplete_frame_cnt);
  rte_atomic32_set(&s->cbs_incomplete_frame_cnt, 0);
  if ((incomplete_frame_cnt > 0) && (s->cpu_busy_score > 8.0)) {
    enum mtl_port port = mt_port_logic2phy(s->port_maps, MTL_SESSION_PORT_P);
    struct mtl_port_status stats;
    memset(&stats, 0, sizeof(stats));
    mt_read_admin_port_stats(s->impl, port, &stats);
    if (stats.rx_hw_dropped_packets) {
      dbg("%s(%d,%d), incomplete %d and hw_dropped_pkts %" PRIu64 "\n", __func__,
          sch->idx, s->idx, incomplete_frame_cnt, stats.rx_hw_dropped_packets);
      s->imiss_busy_score += 40.0;
    }
    if (s->imiss_busy_score > 95.0) {
      notice("%s(%d,%d), imiss busy, incomplete %d and hw_dropped_pkts %" PRIu64 "\n",
             __func__, sch->idx, s->idx, incomplete_frame_cnt,
             stats.rx_hw_dropped_packets);
    }
  } else {
    s->imiss_busy_score = 0;
  }

  /* update dma busy */
  int dma_previous_busy_cnt = rte_atomic32_read(&s->dma_previous_busy_cnt);
  rte_atomic32_set(&s->dma_previous_busy_cnt, 0);
  if (dma_previous_busy_cnt) {
    s->dma_busy_score += 40.0;
    if (s->dma_busy_score > 100.0) {
      notice("%s(%d,%d), dma busy, cnt %d\n", __func__, sch->idx, s->idx,
             dma_previous_busy_cnt);
    }
  } else {
    s->dma_busy_score = 0;
  }
}

static int rv_migrate_dma(struct mtl_main_impl* impl,
                          struct st_rx_video_session_impl* s) {
  rv_free_dma(impl, s);
  rv_init_dma(impl, s);
  return 0;
}

/* fps, packets and throughput over time_sec */
static void rv_stat_log_rate(struct st_rx_video_session_impl* s, int m_idx,
                             double time_sec, int frames_received) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  double framerate = frames_received / time_sec;
  uint64_t pkts_received =
      us->common.stat_pkts_received - snap->common.stat_pkts_received;
  uint64_t bytes_received = us->stat_bytes_received - snap->stat_bytes_received;
  uint64_t slices_received = us->stat_slices_received - snap->stat_slices_received;
  uint64_t pkts_redundant =
      us->common.stat_pkts_redundant - snap->common.stat_pkts_redundant;

  char extra_info[128] = "";
  if (slices_received || pkts_redundant) {
    int offset = 0;
    if (slices_received) {
      offset += snprintf(extra_info + offset, sizeof(extra_info) - offset,
                         " slices %" PRIu64, slices_received);
    }
    if (pkts_redundant) {
      offset +=
          snprintf(extra_info + offset, sizeof(extra_info) - offset,
                   "%sredundant %" PRIu64, slices_received ? " + " : " ", pkts_redundant);
    }
  }
  notice("RX_VIDEO_SESSION(%d,%d:%s): fps %f frames %d pkts %" PRIu64 "%s\n", m_idx, idx,
         s->ops_name, framerate, frames_received, pkts_received, extra_info);

  notice("RX_VIDEO_SESSION(%d,%d): throughput %f Mb/s, cpu busy %f\n", m_idx, idx,
         (double)bytes_received * 8 / time_sec / MTL_STAT_M_UNIT, s->stat_cpu_busy_score);
}

/* incomplete frames and the packets dropped for their index, offset or slot */
static void rv_stat_log_drops(struct st_rx_video_session_impl* s, int m_idx,
                              bool backpressure) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->stat_frames_incomplete - snap->stat_frames_incomplete;
  uint64_t pkts_idx_dropped = us->stat_pkts_idx_dropped - snap->stat_pkts_idx_dropped;
  uint64_t pkts_offset_dropped =
      us->stat_pkts_offset_dropped - snap->stat_pkts_offset_dropped;
  if (d || pkts_idx_dropped || pkts_offset_dropped) {
    uint64_t pkts_idx_oo_bitmap =
        us->stat_pkts_idx_oo_bitmap - snap->stat_pkts_idx_oo_bitmap;
    uint64_t pkts_unrecovered =
        us->common.stat_pkts_unrecovered - snap->common.stat_pkts_unrecovered;
    notice("RX_VIDEO_SESSION(%d,%d): incomplete frames %" PRIu64
           ", pkts (idx error: %" PRIu64
           ", offset "
           "error: %" PRIu64 ", idx out of bitmap: %" PRIu64 ", unrecovered: %" PRIu64
           ")\n",
           m_idx, idx, d, pkts_idx_dropped, pkts_offset_dropped, pkts_idx_oo_bitmap,
           pkts_unrecovered);
  }
  d = us->stat_pkts_rtp_ring_full - snap->stat_pkts_rtp_ring_full;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): rtp dropped pkts %" PRIu64 " as ring full\n", m_idx,
           idx, d);
  }
  uint64_t d_pkts_no_slot = us->stat_pkts_no_slot - snap->stat_pkts_no_slot;
  if (d_pkts_no_slot) {
    if (backpressure) {
      info("RX_VIDEO_SESSION(%d,%d): %" PRIu64
           " pkts dropped: tmstamp outside OFO window (slot ring of %d full)\n",
           m_idx, idx, d_pkts_no_slot, ST_VIDEO_RX_REC_NUM_OFO);
    } else {
      notice("RX_VIDEO_SESSION(%d,%d): %" PRIu64
             " pkts dropped: tmstamp outside OFO window (slot ring of %d full)\n",
             m_idx, idx, d_pkts_no_slot, ST_VIDEO_RX_REC_NUM_OFO);
    }
  }
}

/* per port arrivals and loss, and what redundancy saved */
static void rv_stat_log_ports(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  /* Per-port arrival line: port-balance visible at a glance.
   * port[].frames counts frames the port could have completed alone (got all
   * pkts).  frames_partial[] counts frames that needed the other port
   * to fill the gap.  Both incremented per side regardless of the other.
   */
  if (s->ops.num_port > 1) {
    uint64_t port_pkts_p = us->common.port[MTL_SESSION_PORT_P].packets -
                           snap->common.port[MTL_SESSION_PORT_P].packets;
    uint64_t port_pkts_r = us->common.port[MTL_SESSION_PORT_R].packets -
                           snap->common.port[MTL_SESSION_PORT_R].packets;
    uint64_t port_frames_p = us->common.port[MTL_SESSION_PORT_P].frames -
                             snap->common.port[MTL_SESSION_PORT_P].frames;
    uint64_t port_frames_r = us->common.port[MTL_SESSION_PORT_R].frames -
                             snap->common.port[MTL_SESSION_PORT_R].frames;
    uint64_t port_incomp_p =
        us->frames_partial[MTL_SESSION_PORT_P] - snap->frames_partial[MTL_SESSION_PORT_P];
    uint64_t port_incomp_r =
        us->frames_partial[MTL_SESSION_PORT_R] - snap->frames_partial[MTL_SESSION_PORT_R];
    notice("RX_VIDEO_SESSION(%d,%d): per-port arrivals P=%" PRIu64 " pkts (%" PRIu64
           " frames complete, %" PRIu64 " needed redundancy), R=%" PRIu64
           " pkts (%" PRIu64 " frames complete, %" PRIu64 " needed redundancy)\n",
           m_idx, idx, port_pkts_p, port_frames_p, port_incomp_p, port_pkts_r,
           port_frames_r, port_incomp_r);
  }
  d = us->common.stat_lost_packets - snap->common.stat_lost_packets;
  uint64_t pkts_unrec =
      us->common.stat_pkts_unrecovered - snap->common.stat_pkts_unrecovered;
  if (d) {
    uint64_t port_pkts_p = us->common.port[MTL_SESSION_PORT_P].packets -
                           snap->common.port[MTL_SESSION_PORT_P].packets;
    uint64_t port_pkts_r = us->common.port[MTL_SESSION_PORT_R].packets -
                           snap->common.port[MTL_SESSION_PORT_R].packets;
    uint64_t d_p = us->common.port[MTL_SESSION_PORT_P].lost_packets -
                   snap->common.port[MTL_SESSION_PORT_P].lost_packets;
    uint64_t d_r = us->common.port[MTL_SESSION_PORT_R].lost_packets -
                   snap->common.port[MTL_SESSION_PORT_R].lost_packets;
    if (s->ops.num_port > 1) {
      double pct_p =
          port_pkts_p ? 100.0 * (double)d_p / (double)(port_pkts_p + d_p) : 0.0;
      double pct_r =
          port_pkts_r ? 100.0 * (double)d_r / (double)(port_pkts_r + d_r) : 0.0;
      double save_rate =
          (d + pkts_unrec) ? 100.0 * (double)d / (double)(d + pkts_unrec) : 100.0;
      notice("RX_VIDEO_SESSION(%d,%d): per-port loss %" PRIu64 " of %" PRIu64
             " pkts (P:%" PRIu64 "=%.1f%%, R:%" PRIu64
             "=%.1f%%), unrecovered (lost on both) %" PRIu64 ", save_rate=%.1f%%\n",
             m_idx, idx, d, port_pkts_p + port_pkts_r + d, d_p, pct_p, d_r, pct_r,
             pkts_unrec, save_rate);
    } else {
      notice("RX_VIDEO_SESSION(%d,%d): per-port lost pkts %" PRIu64 "\n", m_idx, idx, d);
    }
  } else if (pkts_unrec) {
    /* unrecovered without per-port loss is unusual but possible (e.g. single-port */
    /* session): surface it explicitly so the user is not blindsided. */
    err("RX_VIDEO_SESSION(%d,%d): unrecovered pkts %" PRIu64 "\n", m_idx, idx,
        pkts_unrec);
  }
}

/* packets dropped for their header or length, and the pkt lcore ring fallback */
static void rv_stat_log_hdr_drops(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->common.stat_pkts_wrong_pt_dropped - snap->common.stat_pkts_wrong_pt_dropped;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong hdr payload type dropped pkts %" PRIu64 "\n",
           m_idx, idx, d);
  }
  d = us->common.stat_pkts_wrong_ssrc_dropped - snap->common.stat_pkts_wrong_ssrc_dropped;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong hdr ssrc dropped pkts %" PRIu64 "\n", m_idx,
           idx, d);
  }
  d = us->stat_pkts_wrong_interlace_dropped - snap->stat_pkts_wrong_interlace_dropped;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong hdr interlace dropped pkts %" PRIu64 "\n",
           m_idx, idx, d);
  }
  d = us->stat_pkts_wrong_len_dropped - snap->stat_pkts_wrong_len_dropped;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong len dropped pkts %" PRIu64 "\n", m_idx, idx,
           d);
  }
  d = us->stat_pkts_enqueue_fallback - snap->stat_pkts_enqueue_fallback;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): lcore enqueue fallback pkts %" PRIu64 "\n", m_idx,
           idx, d);
  }
}

static void rv_stat_log_dma(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;

  if (!s->dma_dev) return;

  uint64_t d = us->stat_pkts_dma - snap->stat_pkts_dma;
  uint64_t d_flush_timeouts =
      s->stat_dma_flush_timeouts - s->stat_dma_flush_timeouts_snap;
  notice("RX_VIDEO_SESSION(%d,%d): pkts %" PRIu64
         " by dma copy, dma busy %f, flush timeouts %" PRIu64 "\n",
         m_idx, idx, d, s->dma_busy_score, d_flush_timeouts);
  s->stat_dma_flush_timeouts_snap = s->stat_dma_flush_timeouts;
}

/* slices, segments, header split and vsync */
static void rv_stat_log_paths(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->stat_pkts_slice_fail - snap->stat_pkts_slice_fail;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): pkts %" PRIu64 " drop as slice add fail\n", m_idx,
           idx, d);
  }
  d = us->stat_pkts_slice_merged - snap->stat_pkts_slice_merged;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): pkts %" PRIu64 " merged as slice\n", m_idx, idx, d);
  }
  d = us->stat_pkts_multi_segments_received - snap->stat_pkts_multi_segments_received;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): multi segments pkts %" PRIu64 "\n", m_idx, idx, d);
  }
  d = us->stat_pkts_not_bpm - snap->stat_pkts_not_bpm;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): not bpm hdr split pkts %" PRIu64 "\n", m_idx, idx,
           d);
  }
  d = us->stat_pkts_wrong_payload_hdr_split - snap->stat_pkts_wrong_payload_hdr_split;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): wrong payload hdr split pkts %" PRIu64 "\n", m_idx,
           idx, d);
  }
  d = us->stat_mismatch_hdr_split_frame - snap->stat_mismatch_hdr_split_frame;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): hdr split mismatch frames %" PRIu64 "\n", m_idx, idx,
           d);
  }
  d = us->stat_pkts_copy_hdr_split - snap->stat_pkts_copy_hdr_split;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): hdr split copied pkts %" PRIu64 "\n", m_idx, idx, d);
  }
  d = us->stat_vsync_mismatch - snap->stat_vsync_mismatch;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): vsync mismatch cnt %" PRIu64 "\n", m_idx, idx, d);
  }
}

/* frames the pool or the app could not give, and the back-pressure behind them */
static void rv_stat_log_frames(struct st_rx_video_session_impl* s, int m_idx,
                               bool backpressure, uint64_t d_slot_get_frame_fail,
                               uint64_t d_pool_empty) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->stat_slot_get_frame_fail - snap->stat_slot_get_frame_fail;
  if (d) {
    if (backpressure) {
      info("RX_VIDEO_SESSION(%d,%d): %" PRIu64
           " frames skipped: framebuff pool empty (raise framebuff_cnt)\n",
           m_idx, idx, d);
    } else {
      notice("RX_VIDEO_SESSION(%d,%d): %" PRIu64
             " frames skipped: framebuff pool empty (raise framebuff_cnt)\n",
             m_idx, idx, d);
    }
  }
  if (backpressure) {
    uint32_t framebuff_used = 0;
    for (int i = 0; i < s->st20_frames_cnt; i++) {
      if (rte_atomic32_read(&s->st20_frames[i].refcnt) > 0) framebuff_used++;
    }
    uint32_t total = (uint32_t)s->st20_frames_cnt;
    uint32_t free_cnt = (total > framebuff_used) ? (total - framebuff_used) : 0;
    char sustained[32];
    st_rx_backpressure_arm(&s->stat_consecutive_busy_intervals, sustained,
                           sizeof(sustained));
    warn(
        "RX_VIDEO_SESSION(%d,%d): back-pressure: framebuff pool empty (%u/%u free), "
        "dropped %" PRIu64 " frames / %" PRIu64
        " pkts in interval; raise framebuff_cnt or drain via "
        "st20_rx_put_framebuff%s\n",
        m_idx, idx, free_cnt, total, d_slot_get_frame_fail, d_pool_empty, sustained);
  } else {
    st_rx_backpressure_reset(&s->stat_consecutive_busy_intervals);
  }
  s->stat_pkts_pool_empty_snap = s->stat_pkts_pool_empty;
  d = us->stat_slot_query_ext_fail - snap->stat_slot_query_ext_fail;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): slot query ext fail %" PRIu64 "\n", m_idx, idx, d);
  }
}

/* simulated loss, user meta, retransmits, fields, st22 boxes and bursts */
static void rv_stat_log_features(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;
  uint64_t d;

  d = us->stat_pkts_simulate_loss - snap->stat_pkts_simulate_loss;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): simulate loss drop %" PRIu64 "\n", m_idx, idx, d);
  }
  uint64_t d_user_meta = us->stat_pkts_user_meta - snap->stat_pkts_user_meta;
  uint64_t d_user_meta_err = us->stat_pkts_user_meta_err - snap->stat_pkts_user_meta_err;
  if (d_user_meta) {
    notice("RX_VIDEO_SESSION(%d,%d): user meta pkts %" PRIu64 " invalid %" PRIu64 "\n",
           m_idx, idx, d_user_meta, d_user_meta_err);
  }
  d = us->stat_pkts_retransmit - snap->stat_pkts_retransmit;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): retransmit pkts %" PRIu64 "\n", m_idx, idx, d);
  }
  if (s->ops.interlaced) {
    uint64_t d_first = us->stat_interlace_first_field - snap->stat_interlace_first_field;
    uint64_t d_second =
        us->stat_interlace_second_field - snap->stat_interlace_second_field;
    notice("RX_VIDEO_SESSION(%d,%d): interlace first field %" PRIu64
           " second field %" PRIu64 "\n",
           m_idx, idx, d_first, d_second);
  }
  d = us->stat_st22_boxes - snap->stat_st22_boxes;
  if (d) {
    notice("RX_VIDEO_SESSION(%d,%d): st22 video support boxes received %" PRIu64 " \n",
           m_idx, idx, d);
  }
  uint64_t burst_succ = us->stat_burst_succ_cnt - snap->stat_burst_succ_cnt;
  if (burst_succ) {
    uint64_t burst_max = us->stat_burst_pkts_max - snap->stat_burst_pkts_max;
    uint64_t burst_sum = us->stat_burst_pkts_sum - snap->stat_burst_pkts_sum;
    notice("RX_VIDEO_SESSION(%d,%d): succ burst max %" PRIu64 ", avg %f\n", m_idx, idx,
           burst_max, (float)burst_sum / burst_succ);
  }
}

/* the timing parser, the tasklet time and the app's frame callback time */
static void rv_stat_log_time(struct st_rx_video_session_impl* s, int m_idx) {
  int idx = s->idx;
  struct st_rx_video_tp* tp = s->tp;

  if (tp && tp->stat_untrusted_pkts) {
    info("%s(%d), untrusted %u pkts time for timing parser\n", __func__, idx,
         tp->stat_untrusted_pkts);
    tp->stat_untrusted_pkts = 0;
  }
  if (s->enable_timing_parser_stat) rv_tp_stat(s);

  struct mt_stat_u64* stat_time = &s->stat_time;
  if (stat_time->cnt) {
    uint64_t avg_ns = stat_time->sum / stat_time->cnt;
    notice("RX_VIDEO_SESSION(%d,%d): tasklet time avg %.2fus max %.2fus min %.2fus\n",
           m_idx, idx, (float)avg_ns / NS_PER_US, (float)stat_time->max / NS_PER_US,
           (float)stat_time->min / NS_PER_US);
    mt_stat_u64_init(stat_time);
  }
  if (s->stat_max_notify_frame_us > 8) {
    notice("RX_VIDEO_SESSION(%d,%d): notify frame max %uus\n", m_idx, idx,
           s->stat_max_notify_frame_us);
  }
  s->stat_max_notify_frame_us = 0;
}

/* logs the session's stats of the period since the last call, then snaps them */
static void rv_stat(struct st_rx_video_sessions_mgr* mgr,
                    struct st_rx_video_session_impl* s) {
  int m_idx = mgr->idx;
  uint64_t cur_time_ns = mt_get_monotonic_time();
  double time_sec = (double)(cur_time_ns - s->stat_last_time) / NS_PER_S;
  int frames_received = rte_atomic32_read(&s->stat_frames_received);
  struct st20_rx_user_stats* us = &s->port_user_stats;
  struct st20_rx_user_stats* snap = &s->stat_snapshot;

  rte_atomic32_set(&s->stat_frames_received, 0);
  rv_stat_log_rate(s, m_idx, time_sec, frames_received);
  s->stat_last_time = cur_time_ns;

  /* Back-pressure detector: stat_pkts_pool_empty isolates the consumer
   * back-pressure cause (rv_frames_get() pool exhaustion) from the wider
   * stat_pkts_no_slot which also bumps on past-ts and DMA-busy paths. */
  uint64_t d_slot_get_frame_fail =
      us->stat_slot_get_frame_fail - snap->stat_slot_get_frame_fail;
  uint64_t d_pool_empty = s->stat_pkts_pool_empty - s->stat_pkts_pool_empty_snap;
  bool backpressure = (d_pool_empty > 0);
  rv_stat_log_drops(s, m_idx, backpressure);
  rv_stat_log_ports(s, m_idx);
  rv_stat_log_hdr_drops(s, m_idx);
  rv_stat_log_dma(s, m_idx);
  rv_stat_log_paths(s, m_idx);
  rv_stat_log_frames(s, m_idx, backpressure, d_slot_get_frame_fail, d_pool_empty);
  rv_stat_log_features(s, m_idx);
  memcpy(snap, us, sizeof(*snap));
  rv_stat_log_time(s, m_idx);

  for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
    struct mt_rx_pcap* pcap = &s->pcap[s_port];
    if (pcap->pcap) {
      MT_USDT_ST20_RX_PCAP_DUMP(m_idx, s->idx, s_port, pcap->file_name,
                                pcap->dumped_pkts);
    }
  }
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

static int rv_detach(struct mtl_main_impl* impl, struct st_rx_video_sessions_mgr* mgr,
                     struct st_rx_video_session_impl* s) {
  if (!mgr || !s) return -EINVAL;
  s->attached = false;
  rv_slots_charge_pending(s);
  rv_stat(mgr, s);
  rv_uinit(impl, s);
  return 0;
}

static int rv_update_src(struct st_rx_video_sessions_mgr* mgr,
                         struct st_rx_video_session_impl* s,
                         struct st_rx_source_info* src) {
  int ret = -EIO;
  int idx = s->idx, num_port = s->ops.num_port;
  struct st20_rx_ops* ops = &s->ops;
  struct mtl_main_impl* impl = mgr->parent;

  rv_uinit_rtcp(s);
  rv_uinit_mcast(impl, s);
  rv_uinit_hw(s);

  /* update ip and port */
  for (int i = 0; i < num_port; i++) {
    memcpy(ops->ip_addr[i], src->ip_addr[i], MTL_IP_ADDR_LEN);
    memcpy(ops->mcast_sip_addr[i], src->mcast_sip_addr[i], MTL_IP_ADDR_LEN);
    ops->udp_port[i] = src->udp_port[i];
    s->st20_dst_port[i] = (ops->udp_port[i]) ? (ops->udp_port[i]) : (10000 + idx * 2);
  }

  ret = rv_init_hw(impl, s);
  if (ret < 0) {
    err("%s(%d), init hw fail %d\n", __func__, idx, ret);
    rv_uinit_hw(s);
    return ret;
  }

  ret = rv_init_mcast(impl, s);
  if (ret < 0) {
    err("%s(%d), init mcast fail %d\n", __func__, idx, ret);
    rv_uinit_hw(s);
    return ret;
  }

  if (ops->flags & ST20_RX_FLAG_ENABLE_RTCP) {
    ret = rv_init_rtcp(impl, mgr, s);
    if (ret < 0) {
      rv_uinit_mcast(impl, s);
      rv_uinit_hw(s);
      err("%s(%d), init rtcp fail %d\n", __func__, idx, ret);
      return ret;
    }
  }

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
  rv_detach(mgr->parent, mgr, s);
  mgr->sessions[idx] = NULL;
  mt_rte_free(s);
  return 0;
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

  rv_mgr_free_session(mgr, s, idx);

  rx_video_session_put(mgr, idx);

  return 0;
}

static int rv_mgr_update(struct st_rx_video_sessions_mgr* mgr) {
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

static int rv_sessions_stat(void* priv) {
  struct st_rx_video_sessions_mgr* mgr = priv;
  struct st_rx_video_session_impl* s;

  if (!mgr) return -EINVAL;

  for (int j = 0; j < mgr->max_idx; j++) {
    s = rx_video_session_get_timeout(mgr, j, ST_SESSION_STAT_TIMEOUT_US);
    if (!s) continue;
    rv_stat(mgr, s);
    rx_video_session_put(mgr, j);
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

/* detaches the session and gives its quota back to the scheduler */
static void rv_api_free(struct mtl_sch_impl* sch, struct st_rx_video_session_impl* s,
                        int quota_mbs) {
  int sch_idx = sch->idx, idx = s->idx;
  int ret;

  mt_pthread_mutex_lock(&sch->rx_video_mgr_mutex);
  ret = rv_mgr_detach(&sch->rx_video_mgr, s);
  mt_pthread_mutex_unlock(&sch->rx_video_mgr_mutex);
  if (ret < 0)
    err("%s(%d,%d), st_rx_video_sessions_mgr_detach fail\n", __func__, sch_idx, idx);

  ret = mt_sch_put(sch, quota_mbs);
  if (ret < 0) err("%s(%d,%d), mt_sch_put fail\n", __func__, sch_idx, idx);

  /* update mgr status */
  mt_pthread_mutex_lock(&sch->rx_video_mgr_mutex);
  rv_mgr_update(&sch->rx_video_mgr);
  mt_pthread_mutex_unlock(&sch->rx_video_mgr_mutex);
}

static int rv_api_put_framebuff(struct st_rx_video_session_impl* s, void* framebuff) {
  for (int i = 0; i < s->st20_frames_cnt; i++) {
    struct st_frame_trans* st20_frame = &s->st20_frames[i];

    if (st20_frame->addr == framebuff) {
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
    ret = mt_sch_add_quota(sch, extra_quota_mbs);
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
  s->st20_handle = s_impl;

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

/* its scheduler thread holds the lock in the session's callbacks: try it only there */
static int rv_stats_lock(struct st_rx_video_sessions_mgr* mgr, int idx) {
  if (!mt_sch_on_own_thread(mt_sch_instance(mgr->parent, mgr->idx))) {
    rte_spinlock_lock(&mgr->mutex[idx]);
    return 0;
  }
  return rte_spinlock_trylock(&mgr->mutex[idx]) ? 0 : -EBUSY;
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
  rv_api_free(sch, s_impl->impl, s_impl->quota_mbs);
  mt_rte_free(s_impl);
  rte_atomic32_dec(&impl->st20_rx_sessions_cnt);
  notice("%s, succ on sch %d session %d\n", __func__, sch_idx, idx);
  return 0;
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

int st20_rx_put_framebuff(st20_rx_handle handle, void* framebuff) {
  struct st_rx_video_session_handle_impl* s_impl = handle;
  int ret;

  MT_HANDLE_GUARD(s_impl, MT_HANDLE_RX_VIDEO, -EIO);
  ret = rv_api_put_framebuff(s_impl->impl, framebuff);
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
  s->st22_handle = s_impl;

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
