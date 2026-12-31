/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include <rte_random.h>

#include "st_rx_video_priv.h"
/* the streaming frame copy and the fences that order it, see rv_frame_memcpy */
#if defined(__SSE2__) && defined(MTL_HAS_RX_VIDEO_NT_STORE)
#define ST_RX_VIDEO_NT_STORE
#include <emmintrin.h>
#endif

#include "../mt_log.h"
#include "../mt_pcap.h"
#include "../mt_ptp.h"
#include "../mt_rtcp.h"
#include "../mt_stat.h"
#include "pipeline/st_media_status.h"
#include "st_rx_timing_parser.h"

static __rte_always_inline void rv_slot_add_frame_size(struct st_rx_video_slot_impl* slot,
                                                       size_t size) {
  slot->frame_recv_size += size;
}

static __rte_always_inline void rv_slot_pkt_lcore_add_frame_size(
    struct st_rx_video_slot_impl* slot, size_t size) {
  slot->pkt_lcore_frame_recv_size += size;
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
void rv_slots_charge_pending(struct st_rx_video_session_impl* s) {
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
  if (s->restart_newest != -1 && mt_seq32_greater(slot->tmstamp, s->restart_newest))
    s->restart_newest = slot->tmstamp;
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
    rv_frame_ready(s, slot, s->ops.num_port);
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

/* exact if the last packet, the one with the marker, arrived. Without it the frame
 * has at least one packet more than the highest that arrived, and mostly as many as the
 * frame of the last marker, as an st22 stream has a constant bit rate. */
static int rv_st22_frame_miss_pkts(struct st_rx_video_session_impl* s,
                                   struct st_rx_video_slot_impl* slot) {
  uint32_t pkts = (uint32_t)(RTE_MAX(slot->last_pkt_idx[MTL_SESSION_PORT_P],
                                     slot->last_pkt_idx[MTL_SESSION_PORT_R]) +
                             1);

  if (!slot->st22_marker_got) pkts = RTE_MAX(pkts + 1, s->st20_frame_pkts);
  return (int)(pkts - slot->pkts_received);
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

int rv_slice_dma_drop_mbuf(void* priv, struct rte_mbuf* mbuf) {
  struct st_rx_video_session_impl* s = priv;
  rv_slot_add_slice(s, s->dma_slot, st_rx_mbuf_get_offset(mbuf),
                    st_rx_mbuf_get_len(mbuf));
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

/* the slot of the frame of tmstamp; when slot->frame is NULL its frame went to the app,
 * or with no pkts_received never got a buffer */
static __rte_always_inline struct st_rx_video_slot_impl* rv_slots_find(
    struct st_rx_video_session_impl* s, uint32_t tmstamp) {
  for (int i = 0; i < s->slot_max; i++) {
    struct st_rx_video_slot_impl* slot = &s->slots[i];

    /* likely: every packet of a frame but its first */
    if (likely(tmstamp == slot->tmstamp)) return slot;
  }
  return NULL;
}

/* for a pkt too old to be late, behind the newest slot by that much: true when its sender
 * started again, that is, its port's stream is 1.5 to 3 frames past the pkt kept before
 * and no port sent a new or a late pkt in between */
static bool rv_slots_restart(struct st_rx_video_session_impl* s,
                             enum mtl_session_port s_port, uint32_t tmstamp,
                             uint32_t behind, uint32_t bound) {
  uint64_t slot_pkts = s->port_user_stats.common.stat_pkts_received +
                       s->port_user_stats.common.stat_pkts_redundant;
  uint32_t moved = tmstamp - s->restart_tmstamp[s_port];

  if (slot_pkts != s->restart_slot_pkts[s_port] || moved > bound) {
    s->restart_tmstamp[s_port] = tmstamp;
    s->restart_slot_pkts[s_port] = slot_pkts;
    return false;
  }
  if (moved <= bound / 2) return false;

  /* the same frame comes here again while the dma is busy */
  if (s->restart_newest != tmstamp)
    warn("%s(%d,%d), the sender started again: timestamp %u after %u\n", __func__, s->idx,
         s_port, tmstamp, tmstamp + behind);
  s->restart_end = tmstamp + behind;
  s->restart_newest = tmstamp;
  return true;
}

/* true for a pkt to drop, one of a frame that is over: behind every slot, or since a
 * restart far behind the newest frame or late from the stream before it. Unless its
 * sender started again or, if just late, each port hit the redundant error threshold. */
static bool rv_slots_in_past(struct st_rx_video_session_impl* s,
                             enum mtl_session_port s_port, uint32_t tmstamp) {
  /* from ops.fps: frame_time_sampling keeps the fps of the create after a detection */
  uint32_t bound = ST_RX_VIDEO_RESTART_FRAMES * ST10_VIDEO_SAMPLING_RATE_90K /
                   st_frame_rate(s->ops.fps);
  /* the longer of two paths may deliver a pkt this late */
  uint32_t late =
      s->ops.num_port > 1 ? RTE_MAX(bound, ST_RX_VIDEO_PATH_DIFF_TICKS) : bound;
  uint32_t behind = 0; /* the newest slot */
  bool past = true;

  for (int i = 0; i < s->slot_max; i++) {
    struct st_rx_video_slot_impl* slot = &s->slots[i];

    if (slot->tmstamp == -1 || mt_seq32_greater(tmstamp, slot->tmstamp))
      past = false;
    else
      behind = RTE_MAX(behind, (uint32_t)slot->tmstamp - tmstamp);
  }

  if (s->restart_newest != -1) {
    uint32_t newest = (uint32_t)s->restart_newest;

    if (tmstamp - newest > bound && s->restart_end - tmstamp <= late) {
      past = true;
      behind = 0;
    } else if (!mt_seq32_greater(tmstamp, newest) && newest - tmstamp > bound) {
      /* the stream left at a restart may come back: without this, each of the two finds
       * its own last slot older than its next frame, and they alternate for good */
      past = true;
      behind = newest - tmstamp;
    }
  }
  if (past && behind > late) return !rv_slots_restart(s, s_port, tmstamp, behind, bound);

  /* new or late: the stream goes on. slot_pkts misses those dropped here or as the dma
   * is busy. */
  for (int i = 0; i < s->ops.num_port; i++) s->restart_slot_pkts[i] = UINT64_MAX;
  if (!past) return false;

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
  slot->last_pkt_idx[MTL_SESSION_PORT_P] = -1;
  slot->last_pkt_idx[MTL_SESSION_PORT_R] = -1;
  slot->st22_marker_got = false;

  if (s->enable_timing_parser) {
    for (int s_port = 0; s_port < s->ops.num_port; s_port++) {
      struct st_rv_tp_slot* tp_slot = &s->tp->slots[slot->idx][s_port];
      rv_tp_slot_init(tp_slot);
    }
  }
}

/* ends all frames, as the next pkt is of another source: with the same timestamp it would
 * go into the open frame. A pkt lcore uses the slots without the lock: leave them. */
void rv_slots_end(struct st_rx_video_session_impl* s) {
  if (s->has_pkt_lcore) return;
  if (s->dma_dev && !mt_dma_empty(s->dma_dev)) {
    s->dma_flush_failed = false;
    if (!rv_dma_flush(s, 0)) return;
  }

  for (int i = 0; i < s->slot_max; i++) {
    struct st_rx_video_slot_impl* slot = &s->slots[i];

    rv_slot_close(s, slot);
    rv_slot_charge_pending(s, slot);
    rv_slot_reset(s, slot, 0);
    slot->tmstamp = -1;
  }
  s->dma_slot = NULL;
  s->restart_newest = -1;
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

  slot->pool_empty = !frame_info;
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
  if (rv_slots_in_past(s, s_port, tmstamp)) return NULL;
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
  slot->last_pkt_idx[MTL_SESSION_PORT_P] = -1;
  slot->last_pkt_idx[MTL_SESSION_PORT_R] = -1;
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

static __rte_always_inline int rv_pkt_check_rtp(struct st_rx_video_session_impl* s,
                                                enum mtl_session_port s_port,
                                                uint8_t payload_type,
                                                const struct st_rfc3550_rtp_hdr* rtp) {
  struct st20_rx_ops* ops = &s->ops;
  MTL_MAY_UNUSED(s_port);

  if (st_is_other_payload_type(payload_type, ops->payload_type)) {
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
    if (!slot->pkts_received) { /* no buffer was free for it, the frame is lost */
      s->redundant_error_cnt[s_port] = 0;
      if (slot->pool_empty) s->stat_pkts_pool_empty++;
      s->port_user_stats.stat_pkts_no_slot++;
      return -EIO;
    }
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

/* for mtl_session.h; with two cores nobody counts packets */
static __rte_always_inline void rv_pkt_note_media(struct st_rx_video_session_impl* s,
                                                  const struct rv_pkt* pkt, uint32_t seq,
                                                  int bits) {
  if (s->media && !s->has_pkt_lcore)
    st_rx_media_packet(s->media, pkt->s_port, seq, bits, pkt->tmstamp, pkt->rtp->marker,
                       0);
}

static __rte_always_inline int rv_st20_pkt_find_slot(struct st_rx_video_session_impl* s,
                                                     struct rv_pkt* pkt) {
  rv_pkt_note_media(s, pkt, pkt->seq_id_u32, 32);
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
  rv_pkt_note_media(s, pkt, pkt->seq_id, 16);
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

/* the last packet of the frame came: its index tells how many the frame has */
static __rte_always_inline void rv_st22_marker_got(struct st_rx_video_session_impl* s,
                                                   struct rv_pkt* pkt) {
  pkt->slot->st22_marker_got = true;
  s->st20_frame_pkts = (uint32_t)pkt->slot->last_pkt_idx[pkt->s_port] + 1;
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
    /* a stream that is joined in the middle of a frame: the size of the boxes, which are
     * not in the frame, is in its first pkt */
    if (!slot->st22_box_hdr_length && !(s->st22_ops_flags & ST22_RX_FLAG_DISABLE_BOXES))
      s->misfits_seen++; /* so rv_count_misfit() does not count it */
    if (pkt->rtp->marker) rv_st22_marker_got(s, pkt);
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
    rv_st22_marker_got(s, pkt);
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

/* drops a pkt whose payload is not the length its header declares, as st20 does */
static __rte_always_inline int rv_hdr_split_pkt_check_payload(
    struct st_rx_video_session_impl* s, struct rv_pkt* pkt) {
  size_t payload_length = pkt->line1_length;
  size_t pkt_payload_len = pkt->mbuf->pkt_len - sizeof(struct st_rfc4175_video_hdr);
  if (pkt->extra_rtp) {
    payload_length += __builtin_bswap16(pkt->extra_rtp->row_length);
    pkt_payload_len -= sizeof(*pkt->extra_rtp);
  }
  if (pkt_payload_len != payload_length) {
    s->port_user_stats.stat_pkts_wrong_len_dropped++;
    return -EIO;
  }
  pkt->payload_length = payload_length;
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
  size_t payload_length = pkt->payload_length;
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

static const struct rv_kind_ops rv_st22_ops = {
    .parse = rv_st22_pkt_parse,
    .check_hdr = rv_st22_pkt_check_hdr,
    .find_slot = rv_st22_pkt_find_slot,
    .find_idx = rv_st22_pkt_find_idx,
    .place = rv_st22_pkt_place,
    .account = rv_st22_pkt_account,
    .frame_end = rv_st22_frame_end,
};

static const struct rv_kind_ops rv_rtp_ops = {
    .parse = rv_rtp_pkt_parse,
    .check_hdr = rv_rtp_pkt_check_hdr,
    .find_slot = rv_rtp_pkt_find_slot,
    .find_idx = rv_rtp_pkt_find_idx,
    .place = rv_rtp_pkt_place,
    .account = rv_rtp_pkt_notify,
};

static const struct rv_kind_ops rv_hdr_split_ops = {
    .parse = rv_hdr_split_pkt_parse,
    .check_hdr = rv_hdr_split_pkt_check_hdr,
    .find_slot = rv_hdr_split_pkt_find_slot,
    .check_payload = rv_hdr_split_pkt_check_payload,
    .find_idx = rv_hdr_split_pkt_find_idx,
    .place = rv_hdr_split_pkt_place,
    .account = rv_hdr_split_pkt_account,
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

static __rte_always_inline int rv_st22_pkt(struct st_rx_video_session_impl* s,
                                           struct rte_mbuf* mbuf,
                                           enum mtl_session_port s_port,
                                           bool slot_owner) {
  return rv_handle_pkt(s, mbuf, s_port, slot_owner, &rv_st22_ops);
}

static __rte_always_inline int rv_rtp_pkt(struct st_rx_video_session_impl* s,
                                          struct rte_mbuf* mbuf,
                                          enum mtl_session_port s_port, bool slot_owner) {
  return rv_handle_pkt(s, mbuf, s_port, slot_owner, &rv_rtp_ops);
}

static __rte_always_inline int rv_hdr_split_pkt(struct st_rx_video_session_impl* s,
                                                struct rte_mbuf* mbuf,
                                                enum mtl_session_port s_port,
                                                bool slot_owner) {
  return rv_handle_pkt(s, mbuf, s_port, slot_owner, &rv_hdr_split_ops);
}

static int rv_handle_st20_pkt(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                              enum mtl_session_port s_port, bool slot_owner) {
  return rv_st20_pkt(s, mbuf, s_port, slot_owner);
}

static int rv_handle_st22_pkt(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                              enum mtl_session_port s_port, bool slot_owner) {
  return rv_st22_pkt(s, mbuf, s_port, slot_owner);
}

static int rv_handle_rtp_pkt(struct st_rx_video_session_impl* s, struct rte_mbuf* mbuf,
                             enum mtl_session_port s_port, bool slot_owner) {
  return rv_rtp_pkt(s, mbuf, s_port, slot_owner);
}

static int rv_handle_hdr_split_pkt(struct st_rx_video_session_impl* s,
                                   struct rte_mbuf* mbuf, enum mtl_session_port s_port,
                                   bool slot_owner) {
  return rv_hdr_split_pkt(s, mbuf, s_port, slot_owner);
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

static __rte_always_inline void rv_detect_pkt_shape(struct st_rx_video_detector* detector,
                                                    bool continuation,
                                                    uint32_t payload_length) {
  /* detect continuous bit */
  if (continuation) detector->single_line = false;
  /* detect bpm */
  if (payload_length % 180 != 0) detector->bpm = false;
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
    ret = rv_detect_frame(s, s_port, rv_rtp_seq_id(rtp), tmstamp, line1_number);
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

/* a pkt was refused: was it for a counter of what does not fit? */
static void rv_count_misfit(struct st_rx_video_session_impl* s,
                            enum mtl_session_port s_port) {
  const struct st20_rx_user_stats* u = &s->port_user_stats;
  uint64_t all = u->common.stat_pkts_wrong_pt_dropped +
                 u->common.stat_pkts_wrong_ssrc_dropped +
                 u->stat_pkts_wrong_interlace_dropped + u->stat_pkts_offset_dropped +
                 u->stat_pkts_wrong_len_dropped + u->stat_pkts_wrong_kmod_dropped +
                 u->stat_pkts_idx_oo_bitmap + u->stat_pkts_multi_segments_received;

  if (all != s->misfits_seen) s->misfits[s_port]++;
  s->misfits_seen = all;
}

static __rte_always_inline void rv_burst_account(struct st_rx_video_session_impl* s,
                                                 enum mtl_session_port s_port,
                                                 struct rte_mbuf** mbuf, uint16_t i,
                                                 int handler_ret) {
  if (handler_ret < 0) {
    s->port_user_stats.common.port[s_port].err_packets++;
    rv_count_misfit(s, s_port);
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

/* selects the session's burst variant, at attach and on every detect status change */
void rv_select_handle_burst(struct st_rx_video_session_impl* s) {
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

/* handles the packets the tasklet passes on the pkt ring, as the slot owner */
int rv_pkt_lcore_func(void* args) {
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

#ifdef ST_HAS_DPDK_HDR_SPLIT
/* run within the context of receiver lcore */
int rv_hdr_split_mbuf_cb(void* priv, struct rte_eth_hdrs_mbuf* mbuf) {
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

static int rv_dump_pcap(struct st_rx_video_session_impl* s, struct rte_mbuf** mbufs,
                        uint16_t nb, enum mtl_session_port s_port) {
  enum mtl_port port = mt_port_logic2phy(s->port_maps, s_port);
  struct mt_rx_pcap* pcap = &s->pcap[s_port];
  uint16_t dump = mt_pcap_dump(s->impl, port, pcap->pcap, mbufs, nb);
  pcap->dumped_pkts += dump;
  pcap->dropped_pkts += nb - dump;
  return 0;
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

int rvs_tasklet_handler(void* priv) {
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
