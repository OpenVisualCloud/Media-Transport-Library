/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* The frames of a header split session: their slots, their memory and the rx queue that
 * writes them. The packet path is in st_rx_video_handle.c. */

#include "../mt_gpu.h"
#include "../mt_log.h"
#include "st_rx_video_priv.h"

int rv_hdr_split_uinit(struct st_rx_video_session_impl* s) {
  struct mt_hdr_split_slots* slots = s->hdr_split_info.slots;

  if (!slots) return 0;
  /* the pool of the rx queue still points at the slots and the frames */
  if (s->hdr_split_info.slots_kept) {
    err("%s(%d), the rx queue keeps the slots, frames not freed\n", __func__, s->idx);
    return -EADDRINUSE;
  }
  mt_gpu_scatter_free(s->hdr_split_info.gpu_scatter);
  s->hdr_split_info.gpu_scatter = NULL;
  if (s->hdr_split_info.gpu_map_size) {
    if (s->hdr_split_info.gpu_iova != MTL_BAD_IOVA)
      mtl_dma_unmap(rv_get_impl(s), slots->frames, s->hdr_split_info.gpu_iova,
                    s->hdr_split_info.gpu_map_size);
    mtl_gpu_free(s->ops.gpu_context, slots->frames);
    s->hdr_split_info.gpu_map_size = 0;
  } else if (slots->frames && !s->ops.ext_frames) {
    mt_rte_free(slots->frames);
  }
  if (slots->data_offs) mt_rte_free(slots->data_offs);
  mt_rte_free(slots);
  s->hdr_split_info.slots = NULL;
  return 0;
}

bool rv_hdr_split_st2110(struct mtl_main_impl* impl) {
  return mt_get_user_params(impl)->hdr_split_mode == MTL_HDR_SPLIT_ST2110;
}

/* the pixel bytes per packet that tv_init_pkt() of the TX session picks */
static int rv_hdr_split_pkt_len(struct mtl_main_impl* impl,
                                struct st_rx_video_session_impl* s) {
  struct st20_rx_ops* ops = &s->ops;
  struct st20_pgroup* pg = &s->st20_pg;

  switch (ops->packing) {
    case ST20_PACKING_BPM:
      if (ST_VIDEO_BPM_SIZE % pg->size) return -EINVAL;
      return ST_VIDEO_BPM_SIZE;
    case ST20_PACKING_GPM: {
      uint32_t max_len = impl->pkt_udp_suggest_max_size -
                         (uint32_t)sizeof(struct st20_rfc4175_rtp_hdr) -
                         (uint32_t)sizeof(struct st20_rfc4175_extra_rtp_hdr);
      uint32_t align = pg->size * 2;
      return (int)(max_len / align * align);
    }
    case ST20_PACKING_GPM_SL: {
      uint32_t bytes_in_pkt =
          ST_PKT_MAX_ETHER_BYTES - (uint32_t)sizeof(struct st_rfc4175_video_hdr);
      uint32_t pkts_in_line = ((uint32_t)s->st20_bytes_in_line / bytes_in_pkt) + 1;
      uint32_t pixels_in_pkt = (ops->width + pkts_in_line - 1) / pkts_in_line;
      uint32_t pkt_len = (pixels_in_pkt + pg->coverage - 1) / pg->coverage * pg->size;
      /* a shorter last packet in each line breaks the slot of every next packet */
      if (((uint32_t)s->st20_bytes_in_line % pkt_len) && !rv_hdr_split_st2110(impl))
        return -EINVAL;
      return (int)pkt_len;
    }
    default:
      return -EINVAL;
  }
}

/* the app or a session slot holds the frame */
bool rv_hdr_split_frame_busy(void* priv, uint32_t frame) {
  struct st_rx_video_session_impl* s = priv;
  struct mt_hdr_split_slots* slots = s->hdr_split_info.slots;
  void* addr = (uint8_t*)slots->frames + frame * slots->frame_stride;

  if (!s->st20_frames) return false;
  for (int i = 0; i < s->st20_frames_cnt; i++) {
    if ((s->st20_frames[i].addr == addr) && rte_atomic32_read(&s->st20_frames[i].refcnt))
      return true;
  }
  return false;
}

/* The NIC puts split_len bytes of packet k in the header mbuf: the headers and the first
 * pixels. data_offs[k] is where the rest of its pixels lies in the frame. */
static int rv_hdr_split_init_contiguous(struct st_rx_video_session_impl* s,
                                        uint32_t nic_buf_len, int soc_id) {
  struct st_rx_video_hdr_split_info* hs = &s->hdr_split_info;
  struct mt_hdr_split_slots* slots = hs->slots;
  bool single_line = s->ops.packing == ST20_PACKING_GPM_SL;
  uint32_t line = s->st20_bytes_in_line;

  if (s->ops.linesize > line) {
    err("%s(%d), no line padding with hdr split\n", __func__, s->idx);
    return -EINVAL;
  }
  hs->unit_size = single_line ? line : s->st20_frame_size;
  hs->unit_pkts = (hs->unit_size + hs->pkt_len - 1) / hs->pkt_len;
  hs->skew_max = ST_RX_HDR_SPLIT_SKEW_PKTS;
  slots->split_len = MT_HDR_SPLIT_ST2110_LEN;
  slots->mbufs_per_frame = s->st20_frame_size / hs->unit_size * hs->unit_pkts;
  slots->nb_slots = slots->mbufs_per_frame * s->st20_frames_cnt;
  /* the NIC can write nic_buf_len bytes at the last slot of a frame */
  slots->frame_stride =
      RTE_ALIGN(s->st20_frame_size + nic_buf_len, (size_t)RTE_PGSIZE_4K);
  /* no refill delivers no packets: with one held and one current frame it must succeed */
  if ((uint32_t)(s->st20_frames_cnt - 2) * slots->mbufs_per_frame < hs->in_use_max) {
    err("%s(%d), %d frames of %u pkts leave less than %u free slots while the app holds "
        "a frame, raise framebuff_cnt\n",
        __func__, s->idx, s->st20_frames_cnt, slots->mbufs_per_frame, hs->in_use_max);
    return -EINVAL;
  }
  slots->frame_busy = rv_hdr_split_frame_busy;
  slots->frame_busy_priv = s;
  slots->data_offs =
      mt_rte_zmalloc_socket(sizeof(*slots->data_offs) * slots->mbufs_per_frame, soc_id);
  if (!slots->data_offs) {
    err("%s(%d), data_offs malloc fail\n", __func__, s->idx);
    return -ENOMEM;
  }
  for (uint32_t k = 0; k < slots->mbufs_per_frame; k++) {
    uint32_t off = k / hs->unit_pkts * hs->unit_size + k % hs->unit_pkts * hs->pkt_len;
    uint32_t end = RTE_MIN(off + hs->pkt_len, (uint32_t)s->st20_frame_size);
    uint32_t hdr_len = sizeof(struct st_rfc4175_video_hdr);
    /* a packet with pixels of two lines has a second SRD header */
    if (!single_line && (off / line != (end - 1) / line))
      hdr_len += sizeof(struct st20_rfc4175_extra_rtp_hdr);
    slots->data_offs[k] = off + slots->split_len - hdr_len;
  }
  hs->frames_size = slots->frame_stride * s->st20_frames_cnt;
  return 0;
}

static int rv_hdr_split_init_gpu(struct mtl_main_impl* impl,
                                 struct st_rx_video_session_impl* s) {
  struct st_rx_video_hdr_split_info* hs = &s->hdr_split_info;
  size_t size = mtl_size_page_align(hs->frames_size, mtl_page_size(impl));

  hs->slots->frames = mtl_gpu_malloc_device(s->ops.gpu_context, size);
  if (!hs->slots->frames) {
    err("%s(%d), no GPU memory of %" PRIu64 " bytes\n", __func__, s->idx, size);
    return -ENOMEM;
  }
  hs->gpu_map_size = size;
  hs->gpu_iova = mtl_dma_map(impl, hs->slots->frames, size);
  if (hs->gpu_iova == MTL_BAD_IOVA) {
    err("%s(%d), the NIC cannot reach the GPU memory\n", __func__, s->idx);
    return -EIO;
  }
  hs->slots->frames_iova = hs->gpu_iova;
  hs->gpu_scatter = mt_gpu_scatter_create(
      s->ops.gpu_context, hs->slots->frames, hs->slots->frame_stride, s->st20_frame_size,
      s->st20_frames_cnt, hs->slots->mbufs_per_frame, hs->slots->data_offs);
  if (!hs->gpu_scatter) return -EIO;
  return 0;
}

int rv_hdr_split_init(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  struct st_rx_video_hdr_split_info* hs = &s->hdr_split_info;
  struct mt_hdr_split_slots* slots;
  enum mtl_port port = mt_port_logic2phy(s->port_maps, MTL_SESSION_PORT_P);
  struct mt_interface* inf = mt_if(impl, port);
  /* the NIC writes the frames */
  int soc_id = mt_socket_id(impl, port);
  uint32_t in_use_max = mt_hdr_split_in_use_max(
      inf->nb_rx_desc, inf->dev_info.default_rxconf.rx_free_thresh);
  uint32_t nic_buf_len = mt_if_hdr_split_nic_buf_len(inf);
  int idx = s->idx;
  int pkt_len = rv_hdr_split_pkt_len(impl, s);

  /* any other rx path hands the session packets the NIC did not split */
  if (!mt_if_has_hdr_split(impl, port) || !nic_buf_len || mt_has_srss(impl, port) ||
      mt_user_shared_rxq(impl, port) || mt_has_cni_rx(impl, port) ||
      (s->ops.flags & ST20_RX_FLAG_DATA_PATH_ONLY)) {
    err("%s(%d), no dedicated hdr split rx queue on port %d\n", __func__, idx, port);
    return -EINVAL;
  }
  if (pkt_len <= 0) {
    err("%s(%d), packing %d has no fixed pkt len for this format\n", __func__, idx,
        s->ops.packing);
    return -EINVAL;
  }
  hs->pkt_len = pkt_len;
  hs->slot_size = sizeof(struct st20_rfc4175_rtp_hdr) +
                  sizeof(struct st20_rfc4175_extra_rtp_hdr) + pkt_len;
  if (nic_buf_len < hs->slot_size) {
    err("%s(%d), slot %u exceeds the nic buffer %u\n", __func__, idx, hs->slot_size,
        nic_buf_len);
    return -EINVAL;
  }
  if (s->ops.query_ext_frame) {
    err("%s(%d), hdr split does not support query_ext_frame\n", __func__, idx);
    return -EINVAL;
  }
  if (rv_framebuffer_in_gpu_direct_vram(s) &&
      (!rv_hdr_split_st2110(impl) || s->ops.ext_frames)) {
    err("%s(%d), hdr split to GPU memory needs MTL_HDR_SPLIT_ST2110 and no ext frames\n",
        __func__, idx);
    return -EINVAL;
  }
  hs->in_use_max = in_use_max + s->rx_burst_size;
  uint32_t mbufs_per_frame = (s->st20_frame_size + pkt_len - 1) / pkt_len;
  /* the PMD and one burst hold slots, which must be free when the slots wrap */
  if ((uint32_t)s->st20_frames_cnt * mbufs_per_frame <= in_use_max + s->rx_burst_size) {
    err("%s(%d), %u frames of %u pkts must exceed %u PMD mbufs and a burst of %u\n",
        __func__, idx, s->st20_frames_cnt, mbufs_per_frame, in_use_max, s->rx_burst_size);
    return -EINVAL;
  }

  /* the pool of the rx queue points at it, it lives as long as the frames */
  slots = mt_rte_zmalloc_socket(sizeof(*slots), soc_id);
  if (!slots) {
    err("%s(%d), slots malloc fail\n", __func__, idx);
    return -ENOMEM;
  }
  hs->slots = slots;
  slots->stride = mt_hdr_split_stride(hs->slot_size, nic_buf_len);
  slots->mbufs_per_frame = mbufs_per_frame;
  /* extra mbufs since frame may not start from zero pos */
  slots->nb_slots = mbufs_per_frame * s->st20_frames_cnt + mbufs_per_frame - 1;
  hs->frames_size = (size_t)slots->nb_slots * slots->stride;
  if (rv_hdr_split_st2110(impl)) {
    int ret = rv_hdr_split_init_contiguous(s, nic_buf_len, soc_id);
    if (ret < 0) {
      rv_hdr_split_uinit(s);
      return ret;
    }
  }

  size_t malloc_size = hs->frames_size;
  if (s->ops.ext_frames) {
    struct st20_ext_frame* ext_frame = &s->ops.ext_frames[MTL_SESSION_PORT_P];
    if (!ext_frame->buf_addr || !ext_frame->buf_iova) {
      err("%s(%d), no addr or iova for ext frames\n", __func__, idx);
      rv_hdr_split_uinit(s);
      return -EIO;
    }
    if (ext_frame->buf_len < malloc_size) {
      err("%s(%d), ext frames size too small, need %" PRIu64 " but only %" PRIu64 "\n",
          __func__, idx, malloc_size, ext_frame->buf_len);
      rv_hdr_split_uinit(s);
      return -EIO;
    }
    slots->frames = ext_frame->buf_addr;
    slots->frames_iova = ext_frame->buf_iova;
  } else if (rv_framebuffer_in_gpu_direct_vram(s)) {
    int ret = rv_hdr_split_init_gpu(impl, s);
    if (ret < 0) {
      rv_hdr_split_uinit(s);
      return ret;
    }
  } else {
    slots->frames = mt_rte_zmalloc_socket(malloc_size, soc_id);
    if (!slots->frames) {
      err("%s(%d), frames malloc fail, %u slots\n", __func__, idx, slots->nb_slots);
      rv_hdr_split_uinit(s);
      return -ENOMEM;
    }
    slots->frames_iova = rte_malloc_virt2iova(slots->frames);
  }
  info("%s(%d), frames (%p-%p), %u slots, pkt_len %u slot %u stride %u, iova %" PRIx64
       "\n",
       __func__, idx, slots->frames, (uint8_t*)slots->frames + hs->frames_size,
       slots->nb_slots, hs->pkt_len, hs->slot_size, slots->stride, slots->frames_iova);
  return 0;
}

/* The pool of an rx queue points at the slots until the process exits, the session does
 * not live that long. */
void rv_hdr_split_keep_slots(struct st_rx_video_session_impl* s) {
  s->hdr_split_info.slots_kept = true;
  s->hdr_split_info.slots->frame_busy = NULL;
}

bool rv_hdr_split_bound(struct st_rx_video_session_impl* s, struct mt_interface* inf) {
  for (uint16_t q = 0; q < inf->nb_rx_q; q++) {
    struct mt_hdr_split_pool* hp = inf->rx_queues[q].hdr_split;
    if (hp && (hp->slots == s->hdr_split_info.slots)) return true;
  }
  return false;
}

/* the slots of the frames nobody holds, which a new rx queue can take */
uint32_t rv_hdr_split_free_slots(struct st_rx_video_session_impl* s) {
  uint32_t slots = 0;

  for (int i = 0; i < s->st20_frames_cnt; i++)
    if (!rv_hdr_split_frame_busy(s, i)) slots += s->hdr_split_info.slots->mbufs_per_frame;
  return slots;
}
