/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "../mt_log.h"
#include "../mt_pcap.h"
#include "../mt_rtcp.h"
#include "../mt_stat.h"
#include "st_fmt.h"
#include "st_rx_timing_parser.h"
#include "st_rx_video_priv.h"

#ifdef MTL_GPU_DIRECT_ENABLED
#include <mtl_gpu_direct/gpu.h>
#endif /* MTL_GPU_DIRECT_ENABLED */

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

static int rv_free_dma(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  if (s->dma_dev) {
    mt_dma_free_dev(impl, s->dma_dev);
    s->dma_dev = NULL;
  }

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

int rv_stop_pcap(struct st_rx_video_session_impl* s, enum mtl_session_port s_port) {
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

int rv_start_pcap(struct st_rx_video_session_impl* s, enum mtl_session_port s_port,
                  uint32_t max_dump_packets, bool sync, struct st_pcap_dump_meta* meta) {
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

int rv_start_pcap_dump(struct st_rx_video_session_impl* s, uint32_t max_dump_packets,
                       bool sync, struct st_pcap_dump_meta* meta) {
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
    if (s->detached[i] || s->rxq[i]) continue;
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
    s->mcast_joined[i] = false;
  }

  return 0;
}

static int rv_init_mcast(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  struct st20_rx_ops* ops = &s->ops;
  int ret;
  enum mtl_port port;

  for (int i = 0; i < ops->num_port; i++) {
    if (s->detached[i] || s->mcast_joined[i] || !mt_is_multicast_ip(ops->ip_addr[i]))
      continue;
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
    if (s->detached[i] || s->rtcp_rx[i]) continue;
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
        .nacks_send_interval = (uint64_t)ops->rtcp.nack_interval_us * NS_PER_US,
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

static int rv_uinit(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  rv_stop_pcap_dump(s);
  rv_uinit_rtcp(s);
  rv_uinit_mcast(impl, s);
  rv_uinit_sw(impl, s);
  rv_uinit_hw(s);
  return 0;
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

int rv_attach(struct mtl_main_impl* impl, struct st_rx_video_sessions_mgr* mgr,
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

int rv_detach(struct mtl_main_impl* impl, struct st_rx_video_sessions_mgr* mgr,
              struct st_rx_video_session_impl* s) {
  if (!mgr || !s) return -EINVAL;
  s->attached = false;
  rv_slots_charge_pending(s);
  rv_stat(mgr, s);
  rv_uinit(impl, s);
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

/* counts a frame or field marker, works the format out at the fourth; rare: noinline */
__rte_noinline int rv_detect_frame(struct st_rx_video_session_impl* s,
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

static void rv_uinit_port(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s,
                          int i) {
  if (s->rtcp_rx[i]) {
    mt_rtcp_rx_free(s->rtcp_rx[i]);
    s->rtcp_rx[i] = NULL;
  }
  if (s->mcast_joined[i]) {
    mt_mcast_leave(impl, mt_ip_to_u32(s->ops.ip_addr[i]),
                   mt_ip_to_u32(s->ops.mcast_sip_addr[i]),
                   mt_port_logic2phy(s->port_maps, i));
    s->mcast_joined[i] = false;
  }
  if (s->rxq[i]) {
    mt_rxq_put(s->rxq[i]);
    s->rxq[i] = NULL;
  }
}

int rv_update_src(struct st_rx_video_sessions_mgr* mgr,
                  struct st_rx_video_session_impl* s, struct st_rx_source_info* src) {
  int ret = -EIO;
  int idx = s->idx, num_port = s->ops.num_port;
  struct st20_rx_ops* ops = &s->ops;
  struct mtl_main_impl* impl = mgr->parent;

  /* the loss the slots deferred is charged with the detach state it was received in */
  for (int i = 0; i < num_port; i++) {
    if (src->detach[i] == s->detached[i]) continue;
    rv_slots_charge_pending(s);
    break;
  }
  /* update ip and port, a port whose source is the same keeps its queue and group */
  for (int i = 0; i < num_port; i++) {
    if (st_rx_source_info_port_same(src, i, s->detached[i], ops->ip_addr[i],
                                    ops->mcast_sip_addr[i], ops->udp_port[i]))
      continue;
    rv_uinit_port(impl, s, i);
    /* a detach restarts the guard count of every port, so the frames a lagging leg
     * has behind, which the session delivered, are not taken a second time */
    if (src->detach[i] && !s->detached[i])
      for (int j = 0; j < num_port; j++) {
        s->redundant_error_cnt[j] = 0;
        s->past_frame_cnt[j] = 0;
      }
    s->detached[i] = src->detach[i];
    memcpy(ops->ip_addr[i], src->ip_addr[i], MTL_IP_ADDR_LEN);
    memcpy(ops->mcast_sip_addr[i], src->mcast_sip_addr[i], MTL_IP_ADDR_LEN);
    ops->udp_port[i] = src->udp_port[i];
    s->st20_dst_port[i] = (ops->udp_port[i]) ? (ops->udp_port[i]) : (10000 + idx * 2);
  }

  ret = rv_init_hw(impl, s);
  if (ret < 0) {
    err("%s(%d), init hw fail %d\n", __func__, idx, ret);
    goto fail;
  }

  ret = rv_init_mcast(impl, s);
  if (ret < 0) {
    err("%s(%d), init mcast fail %d\n", __func__, idx, ret);
    goto fail;
  }

  if (ops->flags & ST20_RX_FLAG_ENABLE_RTCP) {
    ret = rv_init_rtcp(impl, mgr, s);
    if (ret < 0) {
      err("%s(%d), init rtcp fail %d\n", __func__, idx, ret);
      goto fail;
    }
  }

  return 0;

fail:
  rv_uinit_rtcp(s);
  rv_uinit_mcast(impl, s);
  rv_uinit_hw(s);
  return ret;
}

int rv_migrate_dma(struct mtl_main_impl* impl, struct st_rx_video_session_impl* s) {
  rv_free_dma(impl, s);
  rv_init_dma(impl, s);
  return 0;
}
