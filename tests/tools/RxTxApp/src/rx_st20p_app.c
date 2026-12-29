/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "rx_st20p_app.h"

/* A new file on tmpfs gets its pages during the write, and that is too slow for the
 * rate of 2160p119 or 4320p. Take the pages before the stream starts. */
static void app_rx_st20p_reserve_file(struct st_app_rx_st20p_session* s) {
#ifdef FALLOC_FL_KEEP_SIZE /* Linux only */
  uint64_t size = s->ctx->rx_max_file_size;
  uint64_t frames = (uint64_t)(s->ctx->test_time_s * s->expect_fps);

  if (!s->st20p_destination_file || !size || !frames) return;
  if (size > frames * s->st20p_frame_size) size = frames * s->st20p_frame_size;
  if (fallocate(fileno(s->st20p_destination_file), FALLOC_FL_KEEP_SIZE, 0, (off_t)size) <
      0)
    warn("%s(%d), no space reserved for %s: %s\n", __func__, s->idx,
         s->st20p_destination_url, strerror(errno));
#else
  MTL_MAY_UNUSED(s);
#endif
}

static void app_rx_st20p_consume_frame(struct st_app_rx_st20p_session* s,
                                       struct st_frame* frame) {
  struct st_display* d = s->display;
  int idx = s->idx;

  /* a file that starts with a second field pairs the fields of different frames */
  bool lone_field = frame->interlaced && frame->second_field && !s->rx_file_bytes_written;

  if (s->st20p_destination_file && !s->rx_file_size_limit_reached && !lone_field) {
    /* check if writing this frame would exceed the file size limit */
    uint64_t max_size = s->ctx->rx_max_file_size;
    if (max_size > 0 && (s->rx_file_bytes_written + s->st20p_frame_size) > max_size) {
      info("%s(%d), rx_max_file_size limit reached: %" PRIu64
           " bytes written, limit %" PRIu64 "\n",
           __func__, idx, s->rx_file_bytes_written, max_size);
      s->rx_file_size_limit_reached = true;
    } else {
      if (!fwrite(frame->addr[0], 1, s->st20p_frame_size, s->st20p_destination_file)) {
        err("%s(%d), failed to write frame to file %s\n", __func__, idx,
            s->st20p_destination_url);
      } else {
        s->rx_file_bytes_written += s->st20p_frame_size;
      }
    }
  }

  if (s->num_port > 1) {
    dbg("%s(%d): pkts_total %u, pkts per port P %u R %u\n", __func__, idx,
        frame->pkts_total, frame->pkts_recv[MTL_SESSION_PORT_P],
        frame->pkts_recv[MTL_SESSION_PORT_R]);
    if (s->stat_frame_total_received % 60 == 0 &&
        frame->pkts_recv[MTL_SESSION_PORT_P] < (frame->pkts_total / 2))
      dbg("%s(%d): P port only receive %u pkts while total pkts is %u\n", __func__, idx,
          frame->pkts_recv[MTL_SESSION_PORT_P], frame->pkts_total);
    if (s->stat_frame_total_received % 60 &&
        frame->pkts_recv[MTL_SESSION_PORT_R] < (frame->pkts_total / 2))
      dbg("%s(%d): R port only receive %u pkts while total pkts is %u\n", __func__, idx,
          frame->pkts_recv[MTL_SESSION_PORT_R], frame->pkts_total);
  }

  if (frame->interlaced) {
    dbg("%s(%d), %s field\n", __func__, s->idx, frame->second_field ? "second" : "first");
  }

  if (d && d->front_frame) {
    if (st_pthread_mutex_trylock(&d->display_frame_mutex) == 0) {
      if (frame->fmt == ST_FRAME_FMT_YUV422RFC4175PG2BE10) {
        st20_rfc4175_422be10_to_422le8(frame->addr[0], d->front_frame, s->width,
                                       s->height);
      } else if (frame->fmt == ST_FRAME_FMT_UYVY) {
        mtl_memcpy(d->front_frame, frame->addr[0], d->front_frame_size);
      } else {
        st_pthread_mutex_unlock(&d->display_frame_mutex);
        return;
      }
      st_pthread_mutex_unlock(&d->display_frame_mutex);
      st_pthread_mutex_lock(&d->display_wake_mutex);
      st_pthread_cond_signal(&d->display_wake_cond);
      st_pthread_mutex_unlock(&d->display_wake_mutex);
    }
  }
}

static void* app_rx_st20p_frame_thread(void* arg) {
  struct st_app_rx_st20p_session* s = arg;
  struct st_frame* frame;
  uint8_t shas[SHA256_DIGEST_LENGTH];
  int idx = s->idx;

  info("%s(%d), start\n", __func__, s->idx);
  while (!s->st20p_app_thread_stop) {
    frame = st20p_rx_get_frame(s->handle);
    if (!frame) { /* no ready frame */
      warn("%s(%d), get frame time out\n", __func__, s->idx);
      /* track consecutive timeouts for auto_stop */
      if (s->ctx && s->ctx->auto_stop && s->rx_started) {
        s->rx_timeout_cnt++;
        if (s->rx_timeout_cnt >= 3) { /* 3 consecutive timeouts */
          info("%s(%d), auto_stop: rx timeout after receiving started\n", __func__, idx);
          s->rx_timeout_after_start = true;
          break;
        }
      }
      continue;
    }

    /* reset timeout counter on successful frame receive */
    s->rx_timeout_cnt = 0;
    /* mark as started for auto_stop */
    if (!s->rx_started) {
      s->rx_started = true;
      info("%s(%d), rx started\n", __func__, idx);
    }

    s->stat_frame_received++;
    if (s->measure_latency) {
      uint64_t latency_ns;
      uint64_t ptp_ns = mtl_ptp_read_time(s->st);
      uint32_t sampling_rate = 90 * 1000;

      if (frame->tfmt == ST10_TIMESTAMP_FMT_MEDIA_CLK) {
        uint32_t latency_media_clk =
            st10_tai_to_media_clk(ptp_ns, sampling_rate) - frame->timestamp;
        latency_ns = st10_media_clk_to_ns(latency_media_clk, sampling_rate);
      } else {
        latency_ns = ptp_ns - frame->timestamp;
      }
      dbg("%s, latency_us %" PRIu64 "\n", __func__, latency_ns / 1000);
      s->stat_latency_us_sum += latency_ns / 1000;
    }

    app_rx_st20p_consume_frame(s, frame);
    if (s->sha_check) {
      if (frame->user_meta_size != sizeof(shas)) {
        err("%s(%d), invalid user meta size %" PRId64 "\n", __func__, idx,
            frame->user_meta_size);
      } else {
        st_sha256((unsigned char*)frame->addr[0], st_frame_plane_size(frame, 0), shas);
        if (memcmp(shas, frame->user_meta, sizeof(shas))) {
          err("%s(%d), sha check fail for frame %p\n", __func__, idx, frame->addr);
          st_sha_dump("user meta sha:", frame->user_meta);
          st_sha_dump("frame sha:", shas);
        }
      }
    }
    s->stat_frame_total_received++;
    if (!s->stat_frame_first_rx_time)
      s->stat_frame_first_rx_time = st_app_get_monotonic_time();
    s->stat_frame_last_rx_time = st_app_get_monotonic_time();
    st20p_rx_put_frame(s->handle, frame);
  }
  info("%s(%d), stop\n", __func__, s->idx);

  return NULL;
}

static int app_rx_st20p_init_frame_thread(struct st_app_rx_st20p_session* s) {
  int ret, idx = s->idx;

  ret = pthread_create(&s->st20p_app_thread, NULL, app_rx_st20p_frame_thread, s);
  if (ret) { /* a positive errno */
    err("%s(%d), st20p_app_thread create fail %d\n", __func__, idx, ret);
    s->st20p_app_thread = 0;
    return -EIO;
  }

  char thread_name[32];
  snprintf(thread_name, sizeof(thread_name), "rx_st20p_%d", idx);
  mtl_thread_setname(s->st20p_app_thread, thread_name);

  return 0;
}

static int app_rx_st20p_uinit(struct st_app_rx_st20p_session* s) {
  int ret, idx = s->idx;

  s->st20p_app_thread_stop = true;
  if (s->st20p_app_thread_stop) {
    /* wake up the thread */
    info("%s(%d), wait app thread stop\n", __func__, idx);
    if (s->handle) st20p_rx_wake_block(s->handle);
    if (s->st20p_app_thread) pthread_join(s->st20p_app_thread, NULL);
  }

  /* after the thread, which writes to it */
  st_app_uinit_display(s->display);
  if (s->display) {
    st_app_free(s->display);
    s->display = NULL;
  }

  if (s->handle) {
    ret = st20p_rx_free(s->handle);
    if (ret < 0) err("%s(%d), st20_rx_free fail %d\n", __func__, idx, ret);
    s->handle = NULL;
  }

  if (s->st20p_destination_file) {
    /* give the reserved space that has no frame back */
    if (fflush(s->st20p_destination_file) ||
        ftruncate(fileno(s->st20p_destination_file), (off_t)s->rx_file_bytes_written) < 0)
      warn("%s(%d), flush or truncate fail: %s\n", __func__, idx, strerror(errno));
    fclose(s->st20p_destination_file);
    s->st20p_destination_file = NULL;
  }

  return 0;
}

static int app_rx_st20p_io_stat(struct st_app_rx_st20p_session* s) {
  int idx = s->idx;
  uint64_t cur_time = st_app_get_monotonic_time();
  double time_sec = (double)(cur_time - s->last_stat_time_ns) / NS_PER_S;
  double tx_rate_m, fps;
  int ret;
  struct st20_rx_user_stats stats;

  if (!s->handle) return 0;

  for (uint8_t port = 0; port < s->num_port; port++) {
    ret = st20p_rx_get_session_stats(s->handle, &stats);

    if (ret < 0) return ret;
    tx_rate_m = (double)stats.common.port[port].bytes * 8 / time_sec / MTL_STAT_M_UNIT;
    fps = (double)stats.common.port[port].frames / time_sec;

    info("%s(%d,%u), rx %f Mb/s fps %f\n", __func__, idx, port, tx_rate_m, fps);
  }
  st20p_rx_reset_session_stats(s->handle);

  s->last_stat_time_ns = cur_time;
  return 0;
}

static int app_rx_st20p_init(struct st_app_context* ctx,
                             struct st_json_st20p_session* st20p,
                             struct st_app_rx_st20p_session* s) {
  int idx = s->idx, ret;
  struct st20p_rx_ops ops;
  char name[32];
  st20p_rx_handle handle;
  memset(&ops, 0, sizeof(ops));

  s->ctx = ctx;
  s->last_stat_time_ns = st_app_get_monotonic_time();
  s->sha_check = ctx->video_sha_check;

  snprintf(name, 32, "app_rx_st20p_%d", idx);
  ops.name = name;
  ops.priv = s;
  ops.port.num_port = st20p ? st20p->base.num_inf : ctx->para.num_ports;
  memcpy(ops.port.ip_addr[MTL_SESSION_PORT_P],
         st20p ? st_json_ip(ctx, &st20p->base, MTL_SESSION_PORT_P)
               : ctx->rx_ip_addr[MTL_PORT_P],
         MTL_IP_ADDR_LEN);
  memcpy(
      ops.port.mcast_sip_addr[MTL_SESSION_PORT_P],
      st20p ? st20p->base.mcast_src_ip[MTL_PORT_P] : ctx->rx_mcast_sip_addr[MTL_PORT_P],
      MTL_IP_ADDR_LEN);
  snprintf(
      ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
      st20p ? st20p->base.inf[MTL_SESSION_PORT_P]->name : ctx->para.port[MTL_PORT_P]);
  ops.port.udp_port[MTL_SESSION_PORT_P] = st20p ? st20p->base.udp_port : (10000 + s->idx);
  if (ops.port.num_port > 1) {
    memcpy(ops.port.ip_addr[MTL_SESSION_PORT_R],
           st20p ? st_json_ip(ctx, &st20p->base, MTL_SESSION_PORT_R)
                 : ctx->rx_ip_addr[MTL_PORT_R],
           MTL_IP_ADDR_LEN);
    memcpy(
        ops.port.mcast_sip_addr[MTL_SESSION_PORT_R],
        st20p ? st20p->base.mcast_src_ip[MTL_PORT_R] : ctx->rx_mcast_sip_addr[MTL_PORT_R],
        MTL_IP_ADDR_LEN);
    snprintf(
        ops.port.port[MTL_SESSION_PORT_R], MTL_PORT_MAX_LEN, "%s",
        st20p ? st20p->base.inf[MTL_SESSION_PORT_R]->name : ctx->para.port[MTL_PORT_R]);
    ops.port.udp_port[MTL_SESSION_PORT_R] =
        st20p ? st20p->base.udp_port : (10000 + s->idx);
  }

  if (st20p && st20p->info.st20p_url[0] != '\0') {
    memcpy(s->st20p_destination_url, st20p->info.st20p_url, ST_APP_URL_MAX_LEN);
    s->st20p_destination_file = fopen(s->st20p_destination_url, "wb");

    if (!s->st20p_destination_file) {
      err("%s(%d), failed to open destination file %s: %s\n", __func__, idx,
          s->st20p_destination_url, strerror(errno));
      app_rx_st20p_uinit(s);
      return -EIO;
    }
  }

  ops.width = st20p ? st20p->info.width : 1920;
  ops.height = st20p ? st20p->info.height : 1080;
  ops.fps = st20p ? st20p->info.fps : ST_FPS_P59_94;
  ops.interlaced = st20p ? st20p->info.interlaced : false;
  ops.output_fmt = st20p ? st20p->info.format : ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  ops.transport_fmt = st20p ? st20p->info.transport_format : ST20_FMT_YUV_422_10BIT;
  ops.port.payload_type = st20p ? st20p->base.payload_type : ST_APP_PAYLOAD_TYPE_VIDEO;
  ops.device = st20p ? st20p->info.device : ST_PLUGIN_DEVICE_AUTO;
  ops.flags |= ST20P_RX_FLAG_BLOCK_GET;
  if (ctx->rx_pkt_convert) ops.flags |= ST20P_RX_FLAG_PKT_CONVERT;
  ops.rx_burst_size = ctx->rx_burst_size;
  ops.framebuff_cnt = s->framebuff_cnt;
  /* always try to enable DMA offload */
  ops.flags |= ST20P_RX_FLAG_DMA_OFFLOAD;
  if (st20p && st20p->enable_rtcp) ops.flags |= ST20P_RX_FLAG_ENABLE_RTCP;
  if (ctx->enable_timing_parser) ops.flags |= ST20P_RX_FLAG_TIMING_PARSER_STAT;
  if (ctx->rx_video_multi_thread) ops.flags |= ST20P_RX_FLAG_USE_MULTI_THREADS;
  if (ctx->enable_hdr_split) ops.flags |= ST20P_RX_FLAG_HDR_SPLIT;
  if (ctx->force_rx_video_numa >= 0) {
    ops.flags |= ST20P_RX_FLAG_FORCE_NUMA;
    ops.socket_id = ctx->force_rx_video_numa;
  }

  s->width = ops.width;
  s->height = ops.height;
  if (ops.interlaced) {
    s->height >>= 1;
  }
  s->num_port = ops.port.num_port;

  s->pcapng_max_pkts = ctx->pcapng_max_pkts;
  s->expect_fps = st_frame_rate(ops.fps);

  if ((st20p && st20p->display) || ctx->rx_display) {
    struct st_display* d = st_app_zmalloc(sizeof(struct st_display));
    ret = st_app_init_display(d, name, s->width, s->height, ctx->ttf_file);
    if (ret < 0) {
      err("%s(%d), st_app_init_display fail %d\n", __func__, idx, ret);
      app_rx_st20p_uinit(s);
      return -EIO;
    }
    s->display = d;
  }

  s->measure_latency = st20p ? st20p->measure_latency : true;

  handle = st20p_rx_create(ctx->st, &ops);
  if (!handle) {
    err("%s(%d), st20_rx_create fail\n", __func__, idx);
    app_rx_st20p_uinit(s);
    return -EIO;
  }
  s->handle = handle;

  s->st20p_frame_size = st20p_rx_frame_size(handle);
  app_rx_st20p_reserve_file(s);

  ret = app_rx_st20p_init_frame_thread(s);
  if (ret < 0) {
    err("%s(%d), app_rx_st20p_init_thread fail %d\n", __func__, idx, ret);
    app_rx_st20p_uinit(s);
    return -EIO;
  }

  s->stat_frame_received = 0;
  s->stat_last_time = st_app_get_monotonic_time();

  return 0;
}

static int app_rx_st20p_stat(struct st_app_rx_st20p_session* s) {
  uint64_t cur_time_ns = st_app_get_monotonic_time();
#ifdef DEBUG
  double time_sec = (double)(cur_time_ns - s->stat_last_time) / NS_PER_S;
  double framerate = s->stat_frame_received / time_sec;
  dbg("%s(%d), fps %f, %d frame received\n", __func__, s->idx, framerate,
      s->stat_frame_received);
#endif
  if (s->measure_latency && s->stat_frame_received) {
    double latency_ms = (double)s->stat_latency_us_sum / s->stat_frame_received / 1000;
    info("%s(%d), avrage latency %fms\n", __func__, s->idx, latency_ms);
    s->stat_latency_us_sum = 0;
  }
  s->stat_frame_received = 0;
  s->stat_last_time = cur_time_ns;

  return 0;
}

static int app_rx_st20p_result(struct st_app_rx_st20p_session* s) {
  int idx = s->idx;
  uint64_t end_time_ns;
  /* for auto_stop: use last frame time to avoid counting timeout period in fps */
  if (s->rx_timeout_after_start && s->stat_frame_last_rx_time)
    end_time_ns = s->stat_frame_last_rx_time;
  else
    end_time_ns = st_app_get_monotonic_time();
  double time_sec = (double)(end_time_ns - s->stat_frame_first_rx_time) / NS_PER_S;
  double framerate = s->stat_frame_total_received / time_sec;

  if (!s->stat_frame_total_received) return -EINVAL;

  bool fps_ok = ST_APP_EXPECT_NEAR(framerate, s->expect_fps, s->expect_fps * 0.05);
  notce("%s(%d), %s, fps %f, %d frame received\n", __func__, idx,
        fps_ok ? "OK" : "FAILED", framerate, s->stat_frame_total_received);

  /* When fps is off or wire-layer reports any anomaly, fetch wire-layer counters
   * and classify the cause from already-published stats so the user can tell
   * whether frames were dropped due to packet loss, protocol drops, slow
   * consumer, etc.  All numbers come from existing counters; we only print. */
  if (s->handle) {
    struct st20_rx_user_stats wire = {0};
    if (st20p_rx_get_session_stats(s->handle, &wire) == 0) {
      bool wire_trouble = wire.common.stat_pkts_unrecovered ||
                          wire.common.stat_lost_packets || wire.stat_frames_incomplete ||
                          wire.stat_pkts_idx_dropped || wire.stat_pkts_offset_dropped ||
                          wire.stat_pkts_rtp_ring_full || wire.stat_pkts_no_slot;
      if (!fps_ok || wire_trouble) {
        const char* cause;
        if (wire.common.stat_pkts_unrecovered > 0) {
          cause = "true bilateral data loss \u2192 incomplete frames";
        } else if (wire.common.stat_pkts_wrong_pt_dropped ||
                   wire.common.stat_pkts_wrong_ssrc_dropped ||
                   wire.stat_pkts_wrong_interlace_dropped ||
                   wire.stat_pkts_wrong_len_dropped) {
          cause = "producer protocol violation (check wrong_*_dropped)";
        } else if (wire.stat_pkts_rtp_ring_full || wire.stat_pkts_no_slot) {
          cause = "receiver too slow (ring full / no slot)";
        } else if (wire.stat_pkts_idx_dropped || wire.stat_pkts_offset_dropped) {
          cause =
              "out-of-bounds pkt idx/offset \u2014 producer pacing or wire corruption";
        } else if (wire.common.stat_lost_packets > 0) {
          cause = "wire pkt loss healed by redundancy (no frame impact)";
        } else if (!fps_ok) {
          cause = "no wire anomaly \u2014 check upstream pacing or test fixture";
        } else {
          cause = "wire anomaly without classification \u2014 please file a bug";
        }
        notce("%s(%d), reconciliation: wire received=%" PRIu64 " lost=%" PRIu64
              " unrecovered=%" PRIu64 " redundant=%" PRIu64 " frames_incomplete=%" PRIu64
              " idx_dropped=%" PRIu64 " offset_dropped=%" PRIu64 " ring_full=%" PRIu64
              " no_slot=%" PRIu64 " \u21d2 %s\n",
              __func__, idx, wire.common.stat_pkts_received,
              wire.common.stat_lost_packets, wire.common.stat_pkts_unrecovered,
              wire.common.stat_pkts_redundant, wire.stat_frames_incomplete,
              wire.stat_pkts_idx_dropped, wire.stat_pkts_offset_dropped,
              wire.stat_pkts_rtp_ring_full, wire.stat_pkts_no_slot, cause);
      }
    }
  }
  return 0;
}

static int app_rx_st20p_pcap(struct st_app_rx_st20p_session* s) {
  if (s->pcapng_max_pkts)
    st20p_rx_pcapng_dump(s->handle, s->pcapng_max_pkts, false, NULL);
  return 0;
}

int st_app_rx_st20p_sessions_init(struct st_app_context* ctx) {
  int ret = 0, i = 0;
  struct st_app_rx_st20p_session* s;
  int fb_cnt = ctx->rx_video_fb_cnt;
  if (fb_cnt <= 0) fb_cnt = ST_APP_DEFAULT_FB_CNT;

  dbg("%s(%d), rx_st20p_session_cnt %d\n", __func__, i, ctx->rx_st20p_session_cnt);
  ctx->rx_st20p_sessions = (struct st_app_rx_st20p_session*)st_app_zmalloc(
      sizeof(struct st_app_rx_st20p_session) * ctx->rx_st20p_session_cnt);
  if (!ctx->rx_st20p_sessions) return -ENOMEM;
  for (i = 0; i < ctx->rx_st20p_session_cnt; i++) {
    s = &ctx->rx_st20p_sessions[i];
    s->idx = i;
    s->st = ctx->st;
    s->framebuff_cnt = fb_cnt;
    if (ctx->json_ctx && ctx->json_ctx->rx_st20p_sessions[i].standby) {
      s->standby = true;
      continue;
    }

    ret = app_rx_st20p_init(
        ctx, ctx->json_ctx ? &ctx->json_ctx->rx_st20p_sessions[i] : NULL, s);
    if (ret < 0) {
      err("%s(%d), app_rx_st20p_init fail %d\n", __func__, i, ret);
      return ret;
    }
  }

  return 0;
}

int st_app_rx_st20p_sessions_uinit(struct st_app_context* ctx) {
  int i;
  struct st_app_rx_st20p_session* s;
  if (!ctx->rx_st20p_sessions) return 0;
  for (i = 0; i < ctx->rx_st20p_session_cnt; i++) {
    s = &ctx->rx_st20p_sessions[i];
    if (s->standby) continue;
    app_rx_st20p_uinit(s);
  }
  st_app_free(ctx->rx_st20p_sessions);

  return 0;
}

int st_app_rx_st20p_sessions_stat(struct st_app_context* ctx) {
  int i;
  struct st_app_rx_st20p_session* s;
  if (!ctx->rx_st20p_sessions) return 0;

  for (i = 0; i < ctx->rx_st20p_session_cnt; i++) {
    s = &ctx->rx_st20p_sessions[i];
    if (s->standby) continue;
    app_rx_st20p_stat(s);
  }

  return 0;
}

int st_app_rx_st20p_sessions_result(struct st_app_context* ctx) {
  int i, ret = 0;
  struct st_app_rx_st20p_session* s;

  if (!ctx->rx_st20p_sessions) return 0;

  for (i = 0; i < ctx->rx_st20p_session_cnt; i++) {
    s = &ctx->rx_st20p_sessions[i];
    if (s->standby) continue;
    ret += app_rx_st20p_result(s);
  }

  return ret;
}

int st_app_rx_st20p_sessions_pcap(struct st_app_context* ctx) {
  int i;
  struct st_app_rx_st20p_session* s;

  if (!ctx->rx_st20p_sessions) return 0;

  for (i = 0; i < ctx->rx_st20p_session_cnt; i++) {
    s = &ctx->rx_st20p_sessions[i];
    if (s->standby) continue;
    app_rx_st20p_pcap(s);
  }

  return 0;
}

int st_app_rx_st20p_io_stat(struct st_app_context* ctx) {
  int i, ret = 0;
  struct st_app_rx_st20p_session* s;
  if (!ctx->rx_st20p_sessions) return 0;

  for (i = 0; i < ctx->rx_st20p_session_cnt; i++) {
    s = &ctx->rx_st20p_sessions[i];
    if (s->standby) continue;
    ret += app_rx_st20p_io_stat(s);
  }

  return ret;
}

bool st_app_rx_st20p_sessions_all_timeout(struct st_app_context* ctx) {
  struct st_app_rx_st20p_session* s;
  if (!ctx->rx_st20p_sessions || ctx->rx_st20p_session_cnt == 0) return true;

  for (int i = 0; i < ctx->rx_st20p_session_cnt; i++) {
    s = &ctx->rx_st20p_sessions[i];
    if (s->standby) continue;
    if (!s->rx_timeout_after_start) return false;
  }
  return true;
}

int st_app_rx_st20p_session_start(struct st_app_context* ctx) {
  struct st_app_rx_st20p_session* s = NULL;
  int i, ret;

  for (i = 0; i < ctx->rx_st20p_session_cnt; i++) {
    s = &ctx->rx_st20p_sessions[i];
    if (s->standby) break;
  }
  if (i >= ctx->rx_st20p_session_cnt) return -ENOENT;

  int fb_cnt = s->framebuff_cnt;
  memset(s, 0, sizeof(*s)); /* a stopped session leaves its counters */
  s->standby = true;        /* for the stat thread, until the session is complete */
  s->idx = i;
  s->st = ctx->st;
  s->framebuff_cnt = fb_cnt;
  ret = app_rx_st20p_init(ctx, &ctx->json_ctx->rx_st20p_sessions[i], s);
  if (ret < 0) return ret;
  s->standby = false;
  return i;
}

int st_app_rx_st20p_session_stop(struct st_app_context* ctx) {
  for (int i = ctx->rx_st20p_session_cnt - 1; i >= 0; i--) {
    struct st_app_rx_st20p_session* s = &ctx->rx_st20p_sessions[i];
    if (s->standby || !ctx->json_ctx->rx_st20p_sessions[i].standby) continue;
    s->standby = true;
    app_rx_st20p_uinit(s);
    return i;
  }
  return -ENOENT;
}
