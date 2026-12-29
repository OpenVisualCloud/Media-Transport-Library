/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "tx_st20p_app.h"

#ifndef WINDOWSENV
#include <linux/mempolicy.h>
#include <sys/syscall.h>
#endif

/* source lines per st20p_tx_convert_block(), so a block stays in L2 */
#define ST_APP_ST20P_BLOCK_LINES (8)

static void app_tx_st20p_display_frame(struct st_app_tx_st20p_session* s,
                                       struct st_frame* frame) {
  struct st_display* d = s->display;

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

static int app_tx_st20p_notify_event(void* priv, enum st_event event, void* args) {
  struct st_app_tx_st20p_session* s = priv;
  if (event == ST_EVENT_VSYNC) {
    struct st10_vsync_meta* meta = args;
    info("%s(%d), epoch %" PRIu64 "\n", __func__, s->idx, meta->epoch);
  } else if (event == ST_EVENT_FATAL_ERROR) {
    err("%s(%d), ST_EVENT_FATAL_ERROR\n", __func__, s->idx);
    /* add a exist routine */
  } else if (event == ST_EVENT_RECOVERY_ERROR) {
    info("%s(%d), ST_EVENT_RECOVERY_ERROR\n", __func__, s->idx);
  }
  return 0;
}

/* stands in for a decoder: each block is copied from the file frame into a small buffer
 * and converted from there straight into the wire frame */
static int app_tx_st20p_fused_frame(struct st_app_tx_st20p_session* s,
                                    struct st_frame* frame, const uint8_t* src) {
  struct st_frame block = s->st20p_src_block;
  uint8_t planes = st_frame_fmt_planes(block.fmt);
  uint32_t height = s->height;
  int ret;

  for (uint32_t line = 0; line < height; line += ST_APP_ST20P_BLOCK_LINES) {
    block.height = ST_MIN(height - line, ST_APP_ST20P_BLOCK_LINES);
    for (uint8_t plane = 0; plane < planes; plane++) {
      block.addr[plane] = s->st20p_block_buf + s->st20p_block_plane_offset[plane];
      mtl_memcpy(block.addr[plane],
                 src + s->st20p_src_plane_offset[plane] + block.linesize[plane] * line,
                 block.linesize[plane] * block.height);
    }
    ret = st20p_tx_convert_block(s->handle, frame, &block, line, block.height);
    if (ret < 0) {
      if (!s->st20p_convert_fail_cnt)
        err("%s(%d), convert block at line %u fail %d\n", __func__, s->idx, line, ret);
      s->st20p_convert_fail_cnt++;
      return ret;
    }
  }
  return 0;
}

static int app_tx_st20p_build_frame(struct st_app_tx_st20p_session* s,
                                    struct st_frame* frame, size_t frame_size) {
  uint8_t* src = s->st20p_frame_cursor;
  int ret = 0;

  if (s->fused) {
    ret = app_tx_st20p_fused_frame(s, frame, src);
  } else if (!s->ctx->tx_copy_once || !s->st20p_frames_copied) {
    mtl_memcpy(frame->addr[0], src, frame_size);
  }
  /* point to next frame */
  s->st20p_frame_cursor += frame_size;
  if (s->st20p_frame_cursor + frame_size > s->st20p_source_end) {
    s->st20p_frame_cursor = s->st20p_source_begin;
    s->st20p_frames_copied = true;
    /* mark file as complete for auto_stop feature */
    if (s->ctx->auto_stop && !s->tx_file_complete) {
      info("%s(%d), tx file complete\n", __func__, s->idx);
      s->tx_file_complete = true;
    }
  }

  if (!ret) app_tx_st20p_display_frame(s, frame);
  return ret;
}

static void* app_tx_st20p_frame_thread(void* arg) {
  struct st_app_tx_st20p_session* s = arg;
  st20p_tx_handle handle = s->handle;
  int idx = s->idx;
  struct st_frame* frame;
  uint8_t shas[SHA256_DIGEST_LENGTH];
  double frame_time;

  frame_time = s->expect_fps ? (NS_PER_S / s->expect_fps) : 0;

  info("%s(%d), start\n", __func__, idx);
  while (!s->st20p_app_thread_stop) {
    /* for auto_stop: stop sending after file is complete */
    if (s->ctx->auto_stop && s->tx_file_complete) {
      info("%s(%d), auto_stop: file complete, stopping tx\n", __func__, idx);
      break;
    }

    frame = st20p_tx_get_frame(handle);
    if (!frame) { /* no ready frame */
      warn("%s(%d), get frame time out\n", __func__, s->idx);
      continue;
    }
    if (app_tx_st20p_build_frame(s, frame, s->st20p_frame_size) < 0) {
      st20p_tx_put_frame_abort(handle, frame);
      continue;
    }
    if (s->sha_check) {
      st_sha256((unsigned char*)frame->addr[0], st_frame_plane_size(frame, 0), shas);
      frame->user_meta = shas;
      frame->user_meta_size = sizeof(shas);
    }

    if (s->user_time) {
      bool restart_base_time = !s->local_tai_base_time;
      frame->timestamp = st_app_user_time(s->ctx, s->user_time, s->frame_num, frame_time,
                                          restart_base_time);
      frame->tfmt = ST10_TIMESTAMP_FMT_TAI;
      s->frame_num++;
      s->local_tai_base_time = s->user_time->base_tai_time;
    }

    st20p_tx_put_frame(handle, frame);
  }
  info("%s(%d), stop\n", __func__, idx);

  return NULL;
}

/* size bytes of anonymous memory that prefers NUMA node node, so that a short node falls
 * back to the others; NULL if the process may not use the node */
static uint8_t* app_tx_st20p_node_malloc(size_t size, int node) {
#ifdef WINDOWSENV
  MTL_MAY_UNUSED(size);
  MTL_MAY_UNUSED(node);
  return NULL;
#else
  const int long_bits = (int)(sizeof(unsigned long) * 8);
  unsigned long mask[256 / (sizeof(unsigned long) * 8)] = {0}; /* nodes 0 to 255 */
  if (node < 0 || node >= (int)(sizeof(mask) * 8)) return NULL;
  void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (MAP_FAILED == p) return NULL;
  mask[node / long_bits] = 1UL << (node % long_bits);
  (void)madvise(p, size, MADV_HUGEPAGE);
  /* the kernel reads maxnode - 1 bits */
  if (syscall(SYS_mbind, p, size, MPOL_PREFERRED, mask, sizeof(mask) * 8 + 1, 0)) {
    munmap(p, size);
    return NULL;
  }
  return p;
#endif
}

#define ST_APP_MAX_NODES (256)

#ifndef WINDOWSENV
/* marks the nodes of a sysfs node list such as "0-3,5" */
static void app_tx_st20p_node_list(const char* list, bool* nodes) {
  while (*list && *list != '\n') {
    char* end;
    long from = strtol(list, &end, 10), to = from;
    if (end == list) return;
    if (*end == '-') to = strtol(end + 1, &end, 10);
    for (long n = from; n <= to && n >= 0 && n < ST_APP_MAX_NODES; n++) nodes[n] = true;
    list = *end == ',' ? end + 1 : end;
  }
}

static bool app_tx_st20p_read_line(const char* path, const char* key, char* buf,
                                   size_t size) {
  FILE* f = fopen(path, "r");
  bool found = false;
  if (!f) return false;
  while (!found && fgets(buf, (int)size, f))
    found = !key || !strncmp(buf, key, strlen(key));
  (void)fclose(f);
  return found;
}
#endif

/* The online node nearest to node by the kernel's distances, other than node and in the
 * process's mems; of equals the lowest. With SNC2 that is the node paired with node's,
 * without SNC usually the other socket's. -1 for none. */
static int app_tx_st20p_nearest_node(int node) {
#ifdef WINDOWSENV
  MTL_MAY_UNUSED(node);
  return -1;
#else
  bool online[ST_APP_MAX_NODES] = {false}, allowed[ST_APP_MAX_NODES] = {false};
  char buf[1024], path[64];
  int best = -1, best_dist = 0;

  if (!app_tx_st20p_read_line("/sys/devices/system/node/online", NULL, buf, sizeof(buf)))
    return -1;
  app_tx_st20p_node_list(buf, online);
  if (!app_tx_st20p_read_line("/proc/self/status", "Mems_allowed_list:", buf,
                              sizeof(buf)))
    return -1;
  app_tx_st20p_node_list(buf + strlen("Mems_allowed_list:") +
                             strspn(buf + strlen("Mems_allowed_list:"), " \t"),
                         allowed);
  (void)snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/distance", node);
  if (!app_tx_st20p_read_line(path, NULL, buf, sizeof(buf))) return -1;
  /* the distances to the online nodes, in node order */
  char* cur = buf;
  for (int n = 0; n < ST_APP_MAX_NODES; n++) {
    if (!online[n]) continue;
    char* end;
    long dist = strtol(cur, &end, 10);
    if (end == cur) break;
    cur = end;
    if (n == node || !allowed[n]) continue;
    if (best < 0 || dist < best_dist) {
      best = n;
      best_dist = (int)dist;
    }
  }
  return best;
#endif
}

/* the nearest other node to the node of port, -1 with a warning if none */
static int app_tx_st20p_sibling_node(struct st_app_context* ctx, int idx,
                                     const char* port) {
  int node = -1, sibling = -1;
  for (int i = 0; i < ctx->para.num_ports; i++) {
    if (strncmp(ctx->para.port[i], port, MTL_PORT_MAX_LEN)) continue;
    node = mtl_get_numa_id(ctx->st, (enum mtl_port)i);
    break;
  }
  if (node >= 0) sibling = app_tx_st20p_nearest_node(node);
  if (sibling < 0)
    warn("%s(%d), no other node near port %s's node %d, the source stays on hugepages\n",
         __func__, idx, port, node);
  return sibling;
}

static int app_tx_st20p_open_source(struct st_app_tx_st20p_session* s) {
  int fd;
  struct stat i;

  fd = st_open(s->st20p_source_url, O_RDONLY);
  if (fd < 0) {
    err("%s, open fail '%s'\n", __func__, s->st20p_source_url);
    return -EIO;
  }

  if (fstat(fd, &i) < 0) {
    err("%s, fstat %s fail\n", __func__, s->st20p_source_url);
    close(fd);
    return -EIO;
  }
  if (i.st_size < s->st20p_frame_size) {
    err("%s, %s file size small then a frame %d\n", __func__, s->st20p_source_url,
        s->st20p_frame_size);
    close(fd);
    return -EIO;
  }

  uint8_t* m = mmap(NULL, i.st_size, PROT_READ, MAP_SHARED, fd, 0);
  if (MAP_FAILED == m) {
    err("%s, mmap fail '%s'\n", __func__, s->st20p_source_url);
    close(fd);
    return -EIO;
  }

  s->st20p_source_begin = NULL;
  if (s->st20p_source_node >= 0) {
    s->st20p_source_begin = app_tx_st20p_node_malloc(i.st_size, s->st20p_source_node);
    if (s->st20p_source_begin) {
      info("%s(%d), source prefers node %d\n", __func__, s->idx, s->st20p_source_node);
    } else {
      warn("%s(%d), source on node %d fail, on hugepages\n", __func__, s->idx,
           s->st20p_source_node);
      s->st20p_source_node = -1;
    }
  }
  if (!s->st20p_source_begin)
    s->st20p_source_begin = mtl_hp_malloc(s->st, i.st_size, MTL_PORT_P);
  if (!s->st20p_source_begin) {
    warn("%s, source malloc on hugepage fail\n", __func__);
    s->st20p_source_begin = m;
    s->st20p_frame_cursor = m;
    s->st20p_source_end = m + i.st_size;
    s->st20p_source_fd = fd;
  } else {
    s->st20p_frame_cursor = s->st20p_source_begin;
    mtl_memcpy(s->st20p_source_begin, m, i.st_size);
    s->st20p_source_end = s->st20p_source_begin + i.st_size;
    close(fd);
  }

  return 0;
}

static int app_tx_st20p_start_source(struct st_app_tx_st20p_session* s) {
  int ret = -EINVAL;
  int idx = s->idx;

  ret = pthread_create(&s->st20p_app_thread, NULL, app_tx_st20p_frame_thread, s);
  if (ret) { /* a positive errno */
    err("%s(%d), thread create fail err = %d\n", __func__, idx, ret);
    s->st20p_app_thread = 0;
    return -ret;
  }
  s->st20p_app_thread_stop = false;

  char thread_name[32];
  snprintf(thread_name, sizeof(thread_name), "tx_st20p_%d", idx);
  mtl_thread_setname(s->st20p_app_thread, thread_name);

  return 0;
}

static void app_tx_st20p_stop_source(struct st_app_tx_st20p_session* s) {
  s->st20p_app_thread_stop = true;
  if (s->st20p_app_thread) {
    info("%s(%d), wait app thread stop\n", __func__, s->idx);
    if (s->handle) st20p_tx_wake_block(s->handle);
    pthread_join(s->st20p_app_thread, NULL);
    s->st20p_app_thread = 0;
  }
}

static int app_tx_st20p_close_source(struct st_app_tx_st20p_session* s) {
  if (s->st20p_block_buf) {
    st_app_free(s->st20p_block_buf);
    s->st20p_block_buf = NULL;
  }
  if (s->st20p_source_fd < 0 && s->st20p_source_begin) {
    if (s->st20p_source_node >= 0)
      munmap(s->st20p_source_begin, s->st20p_source_end - s->st20p_source_begin);
    else
      mtl_hp_free(s->st, s->st20p_source_begin);
    s->st20p_source_begin = NULL;
  }
  if (s->st20p_source_fd >= 0) {
    munmap(s->st20p_source_begin, s->st20p_source_end - s->st20p_source_begin);
    close(s->st20p_source_fd);
    s->st20p_source_fd = -1;
  }

  return 0;
}

static int app_tx_st20p_handle_free(struct st_app_tx_st20p_session* s) {
  int ret;
  int idx = s->idx;

  if (s->handle) {
    ret = st20p_tx_free(s->handle);
    if (ret < 0) err("%s(%d), st20p_tx_free fail %d\n", __func__, idx, ret);
    s->handle = NULL;
  }

  return 0;
}

static int app_tx_st20p_uinit(struct st_app_tx_st20p_session* s) {
  app_tx_st20p_stop_source(s);
  app_tx_st20p_handle_free(s);
  app_tx_st20p_close_source(s);

  st_app_uinit_display(s->display);
  if (s->display) {
    st_app_free(s->display);
  }

  return 0;
}

static int app_tx_st20p_io_stat(struct st_app_tx_st20p_session* s) {
  int idx = s->idx;
  uint64_t cur_time = st_app_get_monotonic_time();
  double time_sec = (double)(cur_time - s->last_stat_time_ns) / NS_PER_S;
  double tx_rate_m, fps;
  int ret;
  struct st20_tx_user_stats stats;

  if (!s->handle) return 0;

  for (uint8_t port = 0; port < s->num_port; port++) {
    ret = st20p_tx_get_session_stats(s->handle, &stats);
    if (ret < 0) return ret;
    tx_rate_m = (double)stats.common.port[port].bytes * 8 / time_sec / MTL_STAT_M_UNIT;
    fps = (double)stats.common.port[port].frames / time_sec;

    info("%s(%d,%u), tx %f Mb/s fps %f\n", __func__, idx, port, tx_rate_m, fps);
  }
  if (s->st20p_convert_fail_cnt)
    err("%s(%d), convert block fail frames %" PRIu64 "\n", __func__, idx,
        s->st20p_convert_fail_cnt);
  st20p_tx_reset_session_stats(s->handle);

  s->last_stat_time_ns = cur_time;
  return 0;
}

/* the file frame is yuv422p10le, or v210 at a width st20p_tx_convert_block() takes */
static int app_tx_st20p_init_fused(struct st_app_tx_st20p_session* s,
                                   struct st20p_tx_ops* ops) {
  struct st_frame* block = &s->st20p_src_block;
  enum st_frame_fmt fmt = ops->input_fmt;
  uint32_t width_align = fmt == ST_FRAME_FMT_V210 ? 48 : 2;
  size_t src_offset = 0, block_offset = 0;

  if (ops->transport_fmt != ST20_FMT_YUV_422_10BIT) {
    err("%s(%d), fused needs the YUV_422_10bit transport format\n", __func__, s->idx);
    return -EINVAL;
  }
  if ((fmt != ST_FRAME_FMT_YUV422PLANAR10LE && fmt != ST_FRAME_FMT_V210) ||
      ops->width % width_align) {
    err("%s(%d), no fused file format %s at width %u\n", __func__, s->idx,
        st_frame_fmt_name(fmt), ops->width);
    return -EINVAL;
  }

  memset(block, 0, sizeof(*block));
  block->fmt = fmt;
  block->width = ops->width;
  for (uint8_t plane = 0; plane < st_frame_fmt_planes(fmt); plane++) {
    block->linesize[plane] = st_frame_least_linesize(fmt, ops->width, plane);
    s->st20p_src_plane_offset[plane] = src_offset;
    s->st20p_block_plane_offset[plane] = block_offset;
    src_offset += block->linesize[plane] * s->height;
    block_offset += block->linesize[plane] * ST_APP_ST20P_BLOCK_LINES;
  }
  s->st20p_block_buf = st_app_zmalloc(block_offset);
  if (!s->st20p_block_buf) return -ENOMEM;
  return 0;
}

static int app_tx_st20p_init(struct st_app_context* ctx, st_json_st20p_session_t* st20p,
                             struct st_app_tx_st20p_session* s) {
  int idx = s->idx, ret;
  struct st20p_tx_ops ops;
  char name[32];
  st20p_tx_handle handle;
  memset(&ops, 0, sizeof(ops));

  s->ctx = ctx;
  s->last_stat_time_ns = st_app_get_monotonic_time();
  s->sha_check = ctx->video_sha_check;

  snprintf(name, 32, "app_tx_st20p_%d", idx);
  ops.name = name;
  ops.priv = s;
  ops.port.num_port = st20p ? st20p->base.num_inf : ctx->para.num_ports;
  memcpy(ops.port.dip_addr[MTL_SESSION_PORT_P],
         st20p ? st_json_ip(ctx, &st20p->base, MTL_SESSION_PORT_P)
               : ctx->tx_dip_addr[MTL_PORT_P],
         MTL_IP_ADDR_LEN);
  snprintf(
      ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
      st20p ? st20p->base.inf[MTL_SESSION_PORT_P]->name : ctx->para.port[MTL_PORT_P]);
  ops.port.udp_port[MTL_SESSION_PORT_P] = st20p ? st20p->base.udp_port : (10000 + s->idx);
  if (ctx->has_tx_dst_mac[MTL_PORT_P]) {
    memcpy(&ops.tx_dst_mac[MTL_SESSION_PORT_P][0], ctx->tx_dst_mac[MTL_PORT_P],
           MTL_MAC_ADDR_LEN);
    ops.flags |= ST20P_TX_FLAG_USER_P_MAC;
  }
  if (ops.port.num_port > 1) {
    memcpy(ops.port.dip_addr[MTL_SESSION_PORT_R],
           st20p ? st_json_ip(ctx, &st20p->base, MTL_SESSION_PORT_R)
                 : ctx->tx_dip_addr[MTL_PORT_R],
           MTL_IP_ADDR_LEN);
    snprintf(
        ops.port.port[MTL_SESSION_PORT_R], MTL_PORT_MAX_LEN, "%s",
        st20p ? st20p->base.inf[MTL_SESSION_PORT_R]->name : ctx->para.port[MTL_PORT_R]);
    ops.port.udp_port[MTL_SESSION_PORT_R] =
        st20p ? st20p->base.udp_port : (10000 + s->idx);
    if (ctx->has_tx_dst_mac[MTL_PORT_R]) {
      memcpy(&ops.tx_dst_mac[MTL_SESSION_PORT_R][0], ctx->tx_dst_mac[MTL_PORT_R],
             MTL_MAC_ADDR_LEN);
      ops.flags |= ST20P_TX_FLAG_USER_R_MAC;
    }
  }
  ops.port.payload_type = st20p ? st20p->base.payload_type : ST_APP_PAYLOAD_TYPE_VIDEO;
  ops.width = st20p ? st20p->info.width : 1920;
  ops.height = st20p ? st20p->info.height : 1080;
  ops.fps = st20p ? st20p->info.fps : ST_FPS_P59_94;
  ops.interlaced = st20p ? st20p->info.interlaced : false;
  ops.input_fmt = st20p ? st20p->info.format : ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  ops.transport_pacing = st20p ? st20p->info.transport_pacing : ST21_PACING_NARROW;
  if (ctx->tx_pacing_type) /* override if args has pacing defined */
    ops.transport_pacing = ctx->tx_pacing_type;
  ops.transport_packing = st20p ? st20p->info.transport_packing : ST20_PACKING_BPM;
  ops.transport_fmt = st20p ? st20p->info.transport_format : ST20_FMT_YUV_422_10BIT;
  ops.device = st20p ? st20p->info.device : ST_PLUGIN_DEVICE_AUTO;
  ops.framebuff_cnt = ctx->tx_video_fb_cnt ? ctx->tx_video_fb_cnt : 2;
  ops.flags |= ST20P_TX_FLAG_BLOCK_GET;
  ops.start_vrx = ctx->tx_start_vrx;
  ops.pad_interval = ctx->tx_pad_interval;
  ops.rtp_timestamp_delta_us = ctx->tx_ts_delta_us;
  ops.notify_event = app_tx_st20p_notify_event;
  if (ctx->tx_static_pad) ops.flags |= ST20P_TX_FLAG_ENABLE_STATIC_PAD_P;
  if (st20p && st20p->enable_rtcp) ops.flags |= ST20P_TX_FLAG_ENABLE_RTCP;

  if (st20p && (st20p->user_timestamp || st20p->user_pacing)) {
    if (st20p->user_pacing) {
      ops.flags |= ST20P_TX_FLAG_USER_PACING;
    }
    if (st20p->user_timestamp) {
      ops.flags |= ST20P_TX_FLAG_USER_TIMESTAMP;
    }
    /* use global user time */
    s->user_time = &ctx->user_time;
    s->frame_num = 0;
    s->local_tai_base_time = 0;
  }

  if (st20p && st20p->exact_user_pacing) {
    /* should be active only with user_pacing */
    ops.flags |= ST20P_TX_FLAG_EXACT_USER_PACING;
  }

  if (st20p && st20p->drop_when_late) ops.flags |= ST20P_TX_FLAG_DROP_WHEN_LATE;

  if (ctx->tx_exact_user_pacing) ops.flags |= ST20P_TX_FLAG_EXACT_USER_PACING;
  if (ctx->tx_ts_epoch) ops.flags |= ST20P_TX_FLAG_RTP_TIMESTAMP_EPOCH;
  if (ctx->tx_no_bulk) ops.flags |= ST20P_TX_FLAG_DISABLE_BULK;
  if (ctx->force_tx_video_numa >= 0) {
    ops.flags |= ST20P_TX_FLAG_FORCE_NUMA;
    ops.socket_id = ctx->force_tx_video_numa;
  }

  s->width = ops.width;
  s->height = ops.height;
  if (ops.interlaced) {
    s->height >>= 1;
  }
  s->num_port = ops.port.num_port;
  memcpy(s->st20p_source_url, st20p ? st20p->info.st20p_url : ctx->tx_st20p_url,
         ST_APP_URL_MAX_LEN);
  s->st = ctx->st;
  s->expect_fps = st_frame_rate(ops.fps);

  s->framebuff_cnt = ops.framebuff_cnt;
  s->st20p_source_fd = -1;
  s->st20p_source_node =
      ctx->tx_st20p_source_sibling_node
          ? app_tx_st20p_sibling_node(ctx, idx, ops.port.port[MTL_SESSION_PORT_P])
          : -1;

  s->fused = ctx->tx_st20p_fused || (st20p && st20p->fused);
  if (s->fused) {
    ret = app_tx_st20p_init_fused(s, &ops);
    if (ret < 0) {
      app_tx_st20p_uinit(s);
      return ret;
    }
    ops.input_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10; /* MTL converts nothing */
  }

  handle = st20p_tx_create(ctx->st, &ops);
  if (!handle) {
    err("%s(%d), st20p_tx_create fail\n", __func__, idx);
    app_tx_st20p_uinit(s);
    return -EIO;
  }
  s->handle = handle;
  if (s->fused)
    s->st20p_frame_size =
        (int)st_frame_size(s->st20p_src_block.fmt, ops.width, ops.height, ops.interlaced);
  else
    s->st20p_frame_size = (int)st20p_tx_frame_size(handle);

  ret = app_tx_st20p_open_source(s);
  if (ret < 0) {
    err("%s(%d), app_tx_st20p_open_source fail %d\n", __func__, idx, ret);
    app_tx_st20p_uinit(s);
    return ret;
  }
  ret = app_tx_st20p_start_source(s);
  if (ret < 0) {
    err("%s(%d), app_tx_st20p_start_source fail %d\n", __func__, idx, ret);
    app_tx_st20p_uinit(s);
    return ret;
  }

  if ((st20p && st20p->display) || ctx->tx_display) {
    struct st_display* d = st_app_zmalloc(sizeof(struct st_display));
    ret = st_app_init_display(d, name, s->width, s->height, ctx->ttf_file);
    if (ret < 0) {
      err("%s(%d), st_app_init_display fail %d\n", __func__, idx, ret);
      app_tx_st20p_uinit(s);
      return -EIO;
    }
    s->display = d;
  }

  return 0;
}

int st_app_tx_st20p_sessions_init(struct st_app_context* ctx) {
  int ret, i;
  struct st_app_tx_st20p_session* s;
  ctx->tx_st20p_sessions = (struct st_app_tx_st20p_session*)st_app_zmalloc(
      sizeof(struct st_app_tx_st20p_session) * ctx->tx_st20p_session_cnt);
  if (!ctx->tx_st20p_sessions) return -ENOMEM;
  for (i = 0; i < ctx->tx_st20p_session_cnt; i++) {
    s = &ctx->tx_st20p_sessions[i];
    s->idx = i;
    if (ctx->json_ctx && ctx->json_ctx->tx_st20p_sessions[i].standby) {
      s->standby = true;
      continue;
    }
    ret = app_tx_st20p_init(
        ctx, ctx->json_ctx ? &ctx->json_ctx->tx_st20p_sessions[i] : NULL, s);
    if (ret < 0) {
      err("%s(%d), app_tx_st20p_init fail %d\n", __func__, i, ret);
      return ret;
    }
  }

  return 0;
}

int st_app_tx_st20p_sessions_stop(struct st_app_context* ctx) {
  struct st_app_tx_st20p_session* s;
  if (!ctx->tx_st20p_sessions) return 0;
  for (int i = 0; i < ctx->tx_st20p_session_cnt; i++) {
    s = &ctx->tx_st20p_sessions[i];
    if (s->standby) continue;
    app_tx_st20p_stop_source(s);
  }

  return 0;
}

int st_app_tx_st20p_sessions_uinit(struct st_app_context* ctx) {
  int i;
  struct st_app_tx_st20p_session* s;
  if (!ctx->tx_st20p_sessions) return 0;
  for (i = 0; i < ctx->tx_st20p_session_cnt; i++) {
    s = &ctx->tx_st20p_sessions[i];
    if (s->standby) continue;
    app_tx_st20p_uinit(s);
  }
  st_app_free(ctx->tx_st20p_sessions);

  return 0;
}

int st_app_tx_st20p_io_stat(struct st_app_context* ctx) {
  int i, ret = 0;
  struct st_app_tx_st20p_session* s;
  if (!ctx->tx_st20p_sessions) return 0;

  for (i = 0; i < ctx->tx_st20p_session_cnt; i++) {
    s = &ctx->tx_st20p_sessions[i];
    if (s->standby) continue;
    ret += app_tx_st20p_io_stat(s);
  }

  return ret;
}

bool st_app_tx_st20p_sessions_all_complete(struct st_app_context* ctx) {
  struct st_app_tx_st20p_session* s;
  if (!ctx->tx_st20p_sessions || ctx->tx_st20p_session_cnt == 0) return true;

  for (int i = 0; i < ctx->tx_st20p_session_cnt; i++) {
    s = &ctx->tx_st20p_sessions[i];
    if (s->standby) continue;
    if (!s->tx_file_complete) return false;
  }
  return true;
}

int st_app_tx_st20p_session_start(struct st_app_context* ctx) {
  struct st_app_tx_st20p_session* s = NULL;
  int i, ret;

  for (i = 0; i < ctx->tx_st20p_session_cnt; i++) {
    s = &ctx->tx_st20p_sessions[i];
    if (s->standby) break;
  }
  if (i >= ctx->tx_st20p_session_cnt) return -ENOENT;

  memset(s, 0, sizeof(*s)); /* a stopped session leaves its counters */
  s->standby = true;        /* for the stat thread, until the session is complete */
  s->idx = i;
  ret = app_tx_st20p_init(ctx, &ctx->json_ctx->tx_st20p_sessions[i], s);
  if (ret < 0) return ret;
  s->standby = false;
  return i;
}

int st_app_tx_st20p_session_stop(struct st_app_context* ctx) {
  for (int i = ctx->tx_st20p_session_cnt - 1; i >= 0; i--) {
    struct st_app_tx_st20p_session* s = &ctx->tx_st20p_sessions[i];
    if (s->standby || !ctx->json_ctx->tx_st20p_sessions[i].standby) continue;
    s->standby = true;
    app_tx_st20p_uinit(s);
    return i;
  }
  return -ENOENT;
}
