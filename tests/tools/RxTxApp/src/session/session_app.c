/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session_app.h"

#include "../player.h"

#define SESSION_WAIT_NS MTL_MS(1000)
/* --auto_stop: this long without a frame is the end of the stream */
#define SESSION_AUTO_STOP_NS (3 * (uint64_t)NS_PER_S)
/* from the start of the threads to the media time of the first frames */
#define SESSION_LEAD_NS MTL_MS(100)
/* more late frames are an error, if the JSON file does not ask to drop them */
#define SESSION_LATE_PERCENT (5)

/* the statistics come from a thread of MTL */
static pthread_mutex_t session_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- options ---- */

int st_app_session_refuse(const char* who, const struct st_app_refusal* list,
                          size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!list[i].set) continue;
    err("%s: --session_api does not support %s: %s\n", who, list[i].option, list[i].why);
    return -ENOTSUP;
  }
  return 0;
}

static int session_check_options(const struct st_app_context* ctx) {
  const st_json_context_t* json = ctx->json_ctx;
  const char* no_field = "mtl_session.h has no field for it";
  const char* old_only = "it is for a JSON group that has no new version";
  const struct st_app_refusal list[] = {
      {!json, "a run without --config_file", "the sessions come from the JSON file"},
      {ctx->has_tx_dst_mac[MTL_PORT_P], "--p_tx_dst_mac", no_field},
      {ctx->has_tx_dst_mac[MTL_PORT_R], "--r_tx_dst_mac", no_field},
      {ctx->tx_start_vrx, "--start_vrx", no_field},
      {ctx->tx_pad_interval, "--pad_interval", no_field},
      {ctx->tx_static_pad, "--static_pad", no_field},
      {ctx->tx_ts_delta_us, "--ts_delta_us", no_field},
      {ctx->tx_no_bulk, "--no_bulk", no_field},
      {ctx->tx_exact_user_pacing, "--exact_pacing",
       "a frame leaves at a frame start, not at each ns"},
      {ctx->tx_pacing_type == ST21_PACING_LINEAR, "--shaping linear",
       "MTL has narrow and wide"},
      {ctx->force_tx_video_numa >= 0, "--force_tx_video_numa", no_field},
      {ctx->force_rx_video_numa >= 0, "--force_rx_video_numa", no_field},
      {ctx->force_tx_audio_numa >= 0, "--force_tx_audio_numa", no_field},
      {ctx->force_rx_audio_numa >= 0, "--force_rx_audio_numa", no_field},
      {ctx->tx_audio_dedicate_queue, "--audio_dedicate_queue", no_field},
      {ctx->tx_anc_dedicate_queue, "--anc_dedicate_queue", no_field},
      {ctx->rx_burst_size, "--rx_burst_size", no_field},
      {ctx->enable_hdr_split, "--hdr_split", no_field},
      {ctx->rx_video_multi_thread, "--rx_video_multi_thread", no_field},
      {ctx->rx_pkt_convert, "--rx_pkt_convert", no_field},
      {ctx->pcapng_max_pkts, "--pcapng_dump", "mtl_session.h has no call for it"},
      {ctx->enable_timing_parser, "--rx_timing_parser",
       "MTL gives the values of each frame, but does not log the statistics"},
      {ctx->video_sha_check, "--video_sha_check",
       "a frame has no user data to send the SHA with"},
      {ctx->tx_st20p_fused, "--tx_st20p_fused", "there is no call to convert a block"},
      {ctx->tx_st20p_source_sibling_node, "--tx_st20p_source_sibling_node",
       "it is only in the old st20p sender"},
      {ctx->enable_timing_parser_meta, "--rx_timing_parser_meta", old_only},
      {ctx->rx_video_file_frames, "--rx_video_file_frames", old_only},
      {ctx->rx_audio_dump_time_s, "--rx_audio_dump_time_s", old_only},
      {ctx->tx_audio_build_pacing, "--audio_build_pacing", old_only},
      {ctx->tx_audio_fifo_size, "--audio_fifo_size", old_only},
      {ctx->tx_audio_rl_accuracy_us, "--audio_rl_accuracy", old_only},
      {ctx->tx_audio_rl_offset_us, "--audio_rl_offset", old_only},
      {ctx->tx_audio_pacing_way, "--audio_tx_pacing", old_only},
      {ctx->tx_video_rtp_ring_size, "--tx_video_rtp_ring_size", old_only},
      {ctx->rx_video_rtp_ring_size, "--rx_video_rtp_ring_size", old_only},
      {ctx->tx_audio_rtp_ring_size, "--tx_audio_rtp_ring_size", old_only},
      {ctx->rx_audio_rtp_ring_size, "--rx_audio_rtp_ring_size", old_only},
      {ctx->tx_anc_rtp_ring_size, "--tx_anc_rtp_ring_size", old_only},
      {ctx->app_bind_lcore, "--app_bind_lcore", old_only},
      {ctx->tx_st22_session_cnt || ctx->rx_st22_session_cnt,
       "--tx/rx_st22_sessions_count", old_only},
      {ctx->tx_video_session_cnt || ctx->rx_video_session_cnt, "the JSON group video",
       "use st20p"},
      {ctx->tx_audio_session_cnt || ctx->rx_audio_session_cnt, "the JSON group audio",
       "use st30p"},
      {ctx->rx_st20r_session_cnt, "the JSON group st20r", "use st20p"},
  };

  return st_app_session_refuse("RxTxApp", list, ARRAY_SIZE(list));
}

static int session_config(struct st_app_context* ctx, struct st_app_session* s,
                          const struct st_app_session_type* type, bool tx, int idx) {
  s->ctx = ctx;
  s->type = type;
  s->idx = idx;
  snprintf(s->name, sizeof(s->name), "app_%s_%s_%d", tx ? "tx" : "rx", type->name, idx);
  s->cfg.size = sizeof(s->cfg);
  s->cfg.dir = tx ? MTL_SESSION_TX : MTL_SESSION_RX;
  s->cfg.name = s->name;
  int ret = type->config(s, ctx->json_ctx);
  if (ret < 0) return ret;
  s->cfg.payload_type = s->base->payload_type;
  return 0;
}

int st_app_sessions_config(struct st_app_context* ctx) {
  int ret = session_check_options(ctx);
  if (ret < 0) return ret;

  const st_json_context_t* json = ctx->json_ctx;
  /* the counts of ctx come from the JSON file, or after it from the command line */
  const struct {
    const struct st_app_session_type* type;
    int tx, tx_json;
    int rx, rx_json;
  } groups[] = {
      {&st_app_session_st20p, ctx->tx_st20p_session_cnt, json->tx_st20p_session_cnt,
       ctx->rx_st20p_session_cnt, json->rx_st20p_session_cnt},
      {&st_app_session_st22p, ctx->tx_st22p_session_cnt, json->tx_st22p_session_cnt,
       ctx->rx_st22p_session_cnt, json->rx_st22p_session_cnt},
      {&st_app_session_st30p, ctx->tx_st30p_session_cnt, json->tx_st30p_session_cnt,
       ctx->rx_st30p_session_cnt, json->rx_st30p_session_cnt},
      {&st_app_session_st40p, ctx->tx_st40p_session_cnt, json->tx_st40p_session_cnt,
       ctx->rx_st40p_session_cnt, json->rx_st40p_session_cnt},
      {&st_app_session_ancillary, ctx->tx_anc_session_cnt, json->tx_anc_session_cnt,
       ctx->rx_anc_session_cnt, json->rx_anc_session_cnt},
  };
  int total = 0;
  for (size_t g = 0; g < ARRAY_SIZE(groups); g++) {
    const struct st_app_refusal list[] = {
        {groups[g].tx < 0 || groups[g].tx > groups[g].tx_json || groups[g].rx < 0 ||
             groups[g].rx > groups[g].rx_json,
         "a --*_sessions_count above that of the JSON file",
         "each session comes from there"},
    };
    ret = st_app_session_refuse(groups[g].type->name, list, ARRAY_SIZE(list));
    if (ret < 0) return ret;
    total += groups[g].tx + groups[g].rx;
  }
  ctx->sessions = calloc(total ? total : 1, sizeof(*ctx->sessions));
  if (!ctx->sessions) return -ENOMEM;

  for (size_t g = 0; g < ARRAY_SIZE(groups); g++) {
    for (int i = 0; i < groups[g].tx + groups[g].rx; i++) {
      bool tx = i < groups[g].tx;
      struct st_app_session* s = &ctx->sessions[ctx->session_cnt++];
      ret = session_config(ctx, s, groups[g].type, tx, tx ? i : i - groups[g].tx);
      if (ret < 0) return ret;
    }
  }

  /* nothing is left for the old sessions */
  ctx->tx_st20p_session_cnt = ctx->rx_st20p_session_cnt = 0;
  ctx->tx_st22p_session_cnt = ctx->rx_st22p_session_cnt = 0;
  ctx->tx_st30p_session_cnt = ctx->rx_st30p_session_cnt = 0;
  ctx->tx_st40p_session_cnt = ctx->rx_st40p_session_cnt = 0;
  ctx->tx_anc_session_cnt = ctx->rx_anc_session_cnt = 0;
  return 0;
}

/* ---- files ---- */

static int session_open_source(struct st_app_session* s) {
  const char* url = s->source_url;
  size_t least = s->source_any_size ? 1 : s->frame_size;
  struct stat info;
  size_t done = 0;

  int fd = st_open(url, O_RDONLY);
  if (fd < 0 || fstat(fd, &info) < 0 || (size_t)info.st_size < least) {
    err("%s(%s), '%s' cannot be read, or is smaller than %zu\n", __func__, s->name, url,
        least);
    if (fd >= 0) close(fd);
    return -EIO;
  }
  s->source_size = info.st_size;
  s->source = mtl_hp_malloc(s->ctx->st, s->source_size, MTL_PORT_P);
  if (!s->source) {
    warn("%s(%s), no huge pages for the source\n", __func__, s->name);
    s->source_on_heap = true;
    s->source = st_app_malloc(s->source_size);
  }
  while (s->source && done < s->source_size) {
    ssize_t n = read(fd, s->source + done, s->source_size - done);
    if (n <= 0) break;
    done += n;
  }
  close(fd);
  if (done < s->source_size) {
    err("%s(%s), read of '%s' stopped at %zu\n", __func__, s->name, url, done);
    return -EIO;
  }
  return 0;
}

/* mtl_frame.opaque: the memory of this frame has a frame of the file */
static char session_filled;

void st_app_session_read_file(struct st_app_session* s, struct mtl_frame* f) {
  uint64_t in_file = s->source_size / s->frame_size;
  uint64_t n = s->frames;

  bool filled = f->opaque == &session_filled;
  if (!s->ctx->tx_copy_once || n < in_file || !filled)
    mtl_memcpy(f->addr[0], s->source + n % in_file * s->frame_size, s->frame_size);
  f->opaque = &session_filled;
  if (s->auto_stop && n + 1 == in_file) {
    info("%s, auto_stop: the file is sent\n", s->name);
    s->done = true;
  }
}

/* A new file on tmpfs gets its pages during the write, and that is too slow for the
 * rate of 2160p119 or 4320p. Take the pages before the stream starts. */
static void session_reserve_file(struct st_app_session* s) {
#ifdef FALLOC_FL_KEEP_SIZE /* Linux only */
  uint64_t size = (uint64_t)(s->ctx->test_time_s * s->expect_fps) * s->frame_size;

  if (size > s->file_max) size = s->file_max;
  if (!size) return;
  s->file_reserved = !fallocate(fileno(s->file), FALLOC_FL_KEEP_SIZE, 0, (off_t)size);
  if (!s->file_reserved)
    warn("%s(%s), no space reserved for %s: %s\n", __func__, s->name, s->file_url,
         strerror(errno));
#else
  MTL_MAY_UNUSED(s);
#endif
}

void st_app_session_write_file(struct st_app_session* s, struct mtl_frame* f) {
  if (!s->file || s->file_full) return;
  if (s->file_max && s->file_size + f->data_size > s->file_max) {
    info("%s, rx_max_file_size limit reached: %" PRIu64 " bytes written\n", s->name,
         s->file_size);
    s->file_full = true;
    return;
  }
  if (fwrite(f->addr[0], 1, f->data_size, s->file) != f->data_size) {
    if (!s->failed) err("%s(%s), write to %s fail\n", __func__, s->name, s->file_url);
    s->failed = true;
    return;
  }
  s->file_size += f->data_size;
}

/* before the result, as the last frames can fail here */
static void session_close_file(struct st_app_session* s) {
  if (!s->file) return;
  /* give the reserved space that has no frame back */
  bool ok = !fflush(s->file) &&
            (!s->file_reserved || !ftruncate(fileno(s->file), (off_t)s->file_size));
  if (fclose(s->file) || !ok) {
    err("%s(%s), %s is not complete: %s\n", __func__, s->name, s->file_url,
        strerror(errno));
    s->failed = true;
  }
  s->file = NULL;
}

/* ---- the thread of each session ---- */

static uint64_t session_media_time(const struct st_app_session* s) {
  const struct mtl_session_config* c = &s->cfg;

  if (!s->media_time) return 0;
  if (s->sample_rate)
    return st_sample_media_time(s->sample_rate,
                                s->first + s->frames * c->audio.frame_samples);
  return st_frame_media_time(s->fps, s->first + s->frames);
}

static int session_send(struct st_app_session* s, struct mtl_frame* f) {
  uint64_t media_time = session_media_time(s);

  s->type->fill(s, f);
  if (s->cfg.video.interlaced) f->second_field = (s->first + s->frames) & 1;
  int ret = mtl_frame_submit(s->handle, f, media_time);
  while (ret == -ERANGE) { /* too early for MTL */
    if (s->stop) return 0;
    st_usleep(NS_PER_MS / NS_PER_US);
    ret = mtl_frame_submit(s->handle, f, media_time);
  }
  s->frames++;
  return ret;
}

static void session_receive(struct st_app_session* s, struct mtl_frame* f) {
  s->last_ns = st_app_get_monotonic_time();
  if (!s->first_ns) s->first_ns = s->last_ns;
  if (s->measure_latency) {
    s->latency_us +=
        (int64_t)(mtl_ptp_read_time(s->ctx->st) - f->media_time) / (int64_t)NS_PER_US;
    s->latency_frames++;
  }
  s->type->take(s, f);
}

static void* session_thread(void* arg) {
  struct st_app_session* s = arg;
  struct mtl_frame* f;

  info("%s, start\n", s->name);
  while (!s->stop && !s->done) {
    int ret = mtl_frame_acquire(s->handle, &f, SESSION_WAIT_NS);
    if (ret == -ETIMEDOUT) {
      warn("%s, get frame time out\n", s->name);
      if (s->auto_stop && s->last_ns &&
          st_app_get_monotonic_time() - s->last_ns >= SESSION_AUTO_STOP_NS)
        s->done = true;
      continue;
    }
    if (!ret && st_app_session_is_tx(s))
      ret = session_send(s, f);
    else if (!ret)
      session_receive(s, f);
    if (ret < 0) err("%s, %s\n", s->name, mtl_last_error());
    if (f && mtl_frame_release(f) < 0) {
      err("%s, %s\n", s->name, mtl_last_error());
      ret = -EIO;
    }
    if (ret < 0) {
      s->failed = true;
      break;
    }
  }
  info("%s, stop\n", s->name);
  return NULL;
}

/* ---- the life of a session ---- */

static void session_config_legs(struct st_app_session* s) {
  static const uint8_t none[MTL_IP_ADDR_LEN];
  st_json_session_base_t* base = s->base;

  for (int i = 0; i < base->num_inf; i++) {
    struct mtl_session_leg* leg = &s->cfg.leg[i];
    inet_ntop(AF_INET, st_json_ip(s->ctx, base, i), leg->ip, sizeof(leg->ip));
    leg->udp_port = base->udp_port;
    snprintf(leg->port, sizeof(leg->port), "%s", base->inf[i]->name);
    if (!st_app_session_is_tx(s) && memcmp(base->mcast_src_ip[i], none, sizeof(none)))
      inet_ntop(AF_INET, base->mcast_src_ip[i], leg->source_ip, sizeof(leg->source_ip));
  }
}

static int session_create(struct st_app_session* s) {
  const struct mtl_session_video* v = &s->cfg.video;
  struct mtl_session_info info;

  session_config_legs(s);
  if (mtl_session_create(s->ctx->st, &s->cfg, &s->handle) < 0 ||
      mtl_session_get_info(s->handle, &info, sizeof(info)) < 0) {
    err("%s(%s), %s\n", __func__, s->name, mtl_last_error());
    return -EIO;
  }
  s->frame_size = info.buffer_size;
  if (s->source_url && session_open_source(s) < 0) return -EIO;
  if (s->file_url && s->file_url[0]) {
    s->file = st_fopen(s->file_url, "wb");
    if (!s->file) {
      err("%s(%s), open %s: %s\n", __func__, s->name, s->file_url, strerror(errno));
      return -EIO;
    }
    if (s->file_max) session_reserve_file(s);
  }
  if (!s->show) return 0;

  s->display = st_app_zmalloc(sizeof(*s->display));
  if (!s->display) return -ENOMEM;
  return st_app_init_display(s->display, s->name, (int)v->width,
                             (int)(v->interlaced ? v->height / 2 : v->height),
                             s->ctx->ttf_file);
}

int st_app_sessions_create(struct st_app_context* ctx) {
  for (int i = 0; i < ctx->session_cnt; i++) {
    int ret = session_create(&ctx->sessions[i]);
    if (ret < 0) return ret;
  }
  return 0;
}

static void session_set_first(struct st_app_session* s, uint64_t start) {
  if (s->sample_rate) {
    s->first = st_sample_index_at(s->sample_rate, start);
    return;
  }
  s->first = st_frame_index_at(s->fps, start);
  if (s->cfg.video.interlaced || s->cfg.anc.interlaced)
    s->first += s->first & 1; /* a first field */
}

int st_app_sessions_start(struct st_app_context* ctx) {
  uint64_t start =
      mtl_ptp_read_time(ctx->st) + SESSION_LEAD_NS + ctx->user_time.user_time_offset;

  for (int i = 0; i < ctx->session_cnt; i++) {
    struct st_app_session* s = &ctx->sessions[i];
    if (s->media_time) session_set_first(s, start);
    int ret = pthread_create(&s->thread, NULL, session_thread, s);
    if (ret) {
      err("%s(%s), thread create fail %d\n", __func__, s->name, ret);
      return -ret;
    }
    s->running = true;
    mtl_thread_setname(s->thread, s->name + strlen("app_"));
  }
  return 0;
}

bool st_app_sessions_all_done(struct st_app_context* ctx) {
  for (int i = 0; i < ctx->session_cnt; i++)
    if (ctx->sessions[i].auto_stop && !ctx->sessions[i].done) return false;
  return true;
}

void st_app_sessions_stop(struct st_app_context* ctx) {
  uint64_t now = st_app_get_monotonic_time();

  for (int i = 0; i < ctx->session_cnt; i++) ctx->sessions[i].stop = true;
  for (int i = 0; i < ctx->session_cnt; i++) {
    struct st_app_session* s = &ctx->sessions[i];
    if (!s->running) continue;
    pthread_join(s->thread, NULL);
    s->running = false;
    /* the time that --auto_stop waited is not in the rate */
    s->end_ns = s->done ? s->last_ns : now;
    session_close_file(s);
  }
}

void st_app_sessions_free(struct st_app_context* ctx) {
  st_app_sessions_stop(ctx);
  pthread_mutex_lock(&session_lock);
  for (int i = 0; i < ctx->session_cnt; i++) {
    struct st_app_session* s = &ctx->sessions[i];
    /* MTL has stopped: the frames that it still has do not come back */
    if (s->handle && mtl_session_free(s->handle, 0) == -EBUSY)
      err("%s(%s), %s\n", __func__, s->name, mtl_last_error());
    if (s->source_on_heap)
      st_app_free(s->source);
    else if (s->source)
      mtl_hp_free(ctx->st, s->source);
    session_close_file(s);
    if (s->display) st_app_uinit_display(s->display);
    st_app_free(s->display);
  }
  st_app_free(ctx->sessions);
  ctx->sessions = NULL;
  ctx->session_cnt = 0;
  pthread_mutex_unlock(&session_lock);
}

/* ---- statistics ---- */

static void session_io_stat(struct st_app_session* s, double seconds) {
  const char* dir = st_app_session_is_tx(s) ? "tx" : "rx";
  struct mtl_session_status t;

  if (mtl_session_get_status(s->handle, &t, sizeof(t)) < 0) return;
  double fps = (double)(t.frames_ok + t.frames_damaged - s->last.frames_ok -
                        s->last.frames_damaged) /
               seconds;
  for (uint32_t i = 0; i < t.num_leg; i++) {
    if (t.leg[i].bytes == MTL_NOT_COUNTED) continue;
    info("app_%s_%s_io_stat(%d,%u), %s %f Mb/s fps %f\n", dir, s->type->name, s->idx, i,
         dir,
         (double)(t.leg[i].bytes - s->last.leg[i].bytes) * 8 / seconds / MTL_STAT_M_UNIT,
         fps);
  }
  s->last = t;
}

void st_app_sessions_stat(struct st_app_context* ctx) {
  double seconds =
      (double)(st_app_get_monotonic_time() - ctx->last_stat_time_ns) / NS_PER_S;

  pthread_mutex_lock(&session_lock);
  for (int i = 0; i < ctx->session_cnt; i++) {
    struct st_app_session* s = &ctx->sessions[i];
    if (!s->handle) continue;
    if (ctx->mtl_log_stream) session_io_stat(s, seconds);
    uint64_t frames = atomic_exchange(&s->latency_frames, 0);
    int64_t us = atomic_exchange(&s->latency_us, 0);
    if (frames)
      info("app_rx_%s_stat(%d), avrage latency %fms\n", s->type->name, s->idx,
           (double)us / (double)frames / 1000);
  }
  pthread_mutex_unlock(&session_lock);
}

/* ---- the result ---- */

static bool session_fps_ok(const struct st_app_session* s, double fps) {
  if (s->expect_fps) return ST_APP_EXPECT_NEAR(fps, s->expect_fps, s->expect_fps * 0.05);
  for (enum st_fps i = 0; i < ST_FPS_MAX; i++) {
    double expect = st_frame_rate(i);
    if (ST_APP_EXPECT_NEAR(fps, expect, expect * 0.05)) return true;
  }
  return false;
}

static uint64_t session_counted(uint64_t number) {
  return number == MTL_NOT_COUNTED ? 0 : number;
}

/* What the status says about frames and packets that are missing. -1: not counted */
static void session_log_losses(const struct st_app_session* s, bool ok,
                               const struct mtl_session_status* t) {
  uint64_t lost = t->frames_damaged;
  uint64_t missing = session_counted(t->pkts_unrecovered);

  for (int i = 0; i < MTL_CAUSE_SLOTS; i++) lost += session_counted(t->frames_lost[i]);
  for (uint32_t i = 0; i < t->num_leg; i++)
    missing += session_counted(t->leg[i].pkts_missing);
  bool trouble = !ok || lost || missing;
  if (trouble)
    notce("app_rx_%s_result(%d), losses: frames damaged %" PRId64 " no buffer %" PRId64
          " packet loss %" PRId64 " codec %" PRId64 " unknown %" PRId64
          ", packets unrecovered %" PRId64 " no buffer %" PRId64 "\n",
          s->type->name, s->idx, t->frames_damaged, t->frames_lost[MTL_CAUSE_NO_BUFFER],
          t->frames_lost[MTL_CAUSE_PACKET_LOSS], t->frames_lost[MTL_CAUSE_CODEC],
          t->frames_lost[MTL_CAUSE_UNKNOWN], t->pkts_unrecovered, t->pkts_no_buffer);
  /* two legs always: nothing else tells that one of AUDIO or ANC is dead */
  for (uint32_t i = 0; i < t->num_leg && (trouble || t->num_leg > 1); i++)
    notce("app_rx_%s_result(%d), leg %u: packets %" PRId64 " missing %" PRId64 "\n",
          s->type->name, s->idx, i, t->leg[i].pkts, t->leg[i].pkts_missing);
}

static int session_tx_result(const struct st_app_session* s,
                             const struct mtl_session_status* t) {
  uint64_t late = t->frames_lost[MTL_CAUSE_LATE];
  const char* why = NULL;

  notce("app_tx_%s_frames(%d), sent %" PRIu64 " late %" PRIu64 " same time %" PRIu64
        " codec %" PRIu64 " not taken %" PRIu64 "\n",
        s->type->name, s->idx, t->frames_ok, late, t->frames_lost[MTL_CAUSE_SAME_TIME],
        t->frames_lost[MTL_CAUSE_CODEC], t->frames_lost[MTL_CAUSE_UNKNOWN]);
  /* the receiver cannot see these, as the rate of the other frames is right */
  if (s->failed)
    why = "the session stopped";
  else if (t->frames_lost[MTL_CAUSE_SAME_TIME] || t->frames_lost[MTL_CAUSE_CODEC] ||
           t->frames_lost[MTL_CAUSE_UNKNOWN])
    why = "frames with the same time, a codec error, or not taken";
  else if (!t->frames_ok)
    why = "no frame was sent";
  else if (!s->drop_when_late &&
           late * 100 > (t->frames_ok + late) * SESSION_LATE_PERCENT)
    why = "too many late frames without \"drop_when_late\"";
  if (!why) return 0;
  err("app_tx_%s_frames(%d), FAILED: %s\n", s->type->name, s->idx, why);
  return -EIO;
}

static int session_result(struct st_app_session* s) {
  struct mtl_session_status t;
  char text[128] = " frame received";

  if (mtl_session_get_status(s->handle, &t, sizeof(t)) < 0) {
    err("%s(%s), %s\n", __func__, s->name, mtl_last_error());
    return -EIO;
  }
  if (st_app_session_is_tx(s)) return session_tx_result(s, &t);

  uint64_t frames = t.frames_ok + t.frames_damaged;
  double seconds = (double)(s->end_ns - s->first_ns) / NS_PER_S;
  /* if the time ends at the last frame, it has one interval less than frames */
  uint64_t intervals = s->done && frames ? frames - 1 : frames;
  double fps = seconds > 0 ? (double)intervals / seconds : 0;
  bool ok = frames && !s->failed && session_fps_ok(s, fps);
  if (s->type->result) s->type->result(s, &t, text, sizeof(text));
  notce("app_rx_%s_result(%d), %s, fps %f, %" PRIu64 "%s\n", s->type->name, s->idx,
        ok ? "OK" : "FAILED", fps, frames, text);
  session_log_losses(s, ok, &t);
  if (!frames) return -EINVAL;
  /* as the old sessions: a wrong rate alone is an error of the app only in ancillary */
  return s->failed || (!ok && !s->expect_fps) ? -EIO : 0;
}

int st_app_sessions_result(struct st_app_context* ctx) {
  int ret = 0;

  for (int i = 0; i < ctx->session_cnt; i++) ret += session_result(&ctx->sessions[i]);
  return ret;
}
