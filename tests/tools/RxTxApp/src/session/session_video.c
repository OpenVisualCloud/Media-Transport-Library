/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* ST 2110-20 and -22: pictures from and to a file. */

#include "session_app.h"

static void session_show(struct st_app_session* s, const struct mtl_frame* f) {
  struct st_display* d = s->display;
  const struct mtl_session_video* v = &s->cfg.video;

  if (!d || !d->front_frame || st_pthread_mutex_trylock(&d->display_frame_mutex)) return;
  bool known = true;
  if (v->frame_fmt == ST_FRAME_FMT_YUV422RFC4175PG2BE10)
    st20_rfc4175_422be10_to_422le8(f->addr[0], d->front_frame, v->width, f->lines[0]);
  else if (v->frame_fmt == ST_FRAME_FMT_UYVY)
    mtl_memcpy(d->front_frame, f->addr[0], d->front_frame_size);
  else
    known = false;
  st_pthread_mutex_unlock(&d->display_frame_mutex);
  if (!known) return;
  st_pthread_mutex_lock(&d->display_wake_mutex);
  st_pthread_cond_signal(&d->display_wake_cond);
  st_pthread_mutex_unlock(&d->display_wake_mutex);
}

static void session_video_fill(struct st_app_session* s, struct mtl_frame* f) {
  st_app_session_read_file(s, f);
  session_show(s, f);
}

static void session_video_take(struct st_app_session* s, struct mtl_frame* f) {
  /* a file that starts with a second field pairs the fields of different frames */
  if (!f->second_field || s->file_size) st_app_session_write_file(s, f);
  session_show(s, f);
}

/* what st20p and st22p do in the same way; the picture is in s->cfg.video */
static void session_video_config(struct st_app_session* s, st_json_session_base_t* base,
                                 enum st_fps fps, bool enable_rtcp, bool display,
                                 bool measure_latency) {
  const struct st_app_context* ctx = s->ctx;

  s->base = base;
  if (enable_rtcp) s->cfg.flags |= MTL_SESSION_FLAG_RETRANSMIT;
  s->cfg.video.fps = st_app_session_rate(fps);
  if (st_app_session_is_tx(s)) {
    s->show = display || ctx->tx_display;
    s->cfg.frame_count = 2;
    return;
  }
  s->show = display || ctx->rx_display;
  s->cfg.frame_count = ctx->rx_video_fb_cnt > 0 ? ctx->rx_video_fb_cnt : 0;
  s->measure_latency = measure_latency;
}

static int session_st20p_config(struct st_app_session* s, st_json_context_t* json) {
  const struct st_app_context* ctx = s->ctx;
  bool tx = st_app_session_is_tx(s);
  st_json_st20p_session_t* j =
      tx ? &json->tx_st20p_sessions[s->idx] : &json->rx_st20p_sessions[s->idx];
  const st_json_st20p_info_t* info = &j->info;
  struct mtl_session_video* v = &s->cfg.video;
  const struct st_app_refusal list[] = {
      {j->exact_user_pacing, "\"exact_user_pacing\"",
       "a frame leaves at a frame start, not at each ns"},
      {j->standby, "\"standby_replicas\"", "all sessions start at once"},
      {j->fused, "\"fused\"", "there is no call to convert a block"},
      {info->device != ST_PLUGIN_DEVICE_AUTO, "a \"device\" other than AUTO",
       "MTL chooses the plugin"},
      {tx && info->transport_pacing == ST21_PACING_LINEAR, "\"pacing\": \"linear\"",
       "MTL has narrow and wide"},
  };
  int ret = st_app_session_refuse(s->name, list, ARRAY_SIZE(list));
  if (ret < 0) return ret;

  v->width = info->width;
  v->height = info->height;
  v->interlaced = info->interlaced;
  v->frame_fmt = info->format;
  v->wire_fmt = info->transport_format;
  session_video_config(s, &j->base, info->fps, j->enable_rtcp, j->display,
                       j->measure_latency);
  s->auto_stop = ctx->auto_stop;
  if (!tx) {
    s->file_url = info->st20p_url;
    s->file_max = ctx->rx_max_file_size;
    return 0;
  }

  if (ctx->tx_video_fb_cnt) s->cfg.frame_count = ctx->tx_video_fb_cnt;
  s->source_url = info->st20p_url;
  v->pacing = ctx->tx_pacing_type ? ctx->tx_pacing_type : info->transport_pacing;
  v->packing = info->transport_packing;
  s->media_time = j->user_pacing || j->user_timestamp;
  s->drop_when_late = j->drop_when_late;
  if (s->media_time && !j->user_pacing) s->cfg.delay_ns = MTL_DELAY_ANY;
  return 0;
}

const struct st_app_session_type st_app_session_st20p = {
    .name = "st20p",
    .media = MTL_SESSION_VIDEO,
    .config = session_st20p_config,
    .fill = session_video_fill,
    .take = session_video_take,
};

static int session_st22p_config(struct st_app_session* s, st_json_context_t* json) {
  bool tx = st_app_session_is_tx(s);
  st_json_st22p_session_t* j =
      tx ? &json->tx_st22p_sessions[s->idx] : &json->rx_st22p_sessions[s->idx];
  const st_json_st22p_info_t* info = &j->info;
  struct mtl_session_video* v = &s->cfg.video;
  struct mtl_session_codec* k = &s->cfg.codec;
  const struct st_app_refusal list[] = {
      {info->device != ST_PLUGIN_DEVICE_AUTO, "a \"device\" other than AUTO",
       "MTL chooses the plugin"},
      {info->pack_type != ST22_PACK_CODESTREAM, "a \"pack_type\" other than codestream",
       "mtl_session.h has no field for it"},
      {st_frame_fmt_is_codestream(info->format) &&
           (info->quality || info->codec_thread_count),
       "\"quality\" or \"codec_thread_count\" with a codestream file",
       "they are for a codec plugin"},
  };
  int ret = st_app_session_refuse(s->name, list, ARRAY_SIZE(list));
  if (ret < 0) return ret;

  v->width = info->width;
  v->height = info->height;
  v->interlaced = info->interlaced;
  v->frame_fmt = info->format;
  k->codec = info->codec;
  k->threads = info->codec_thread_count;
  /* RX with a codec plugin: the default */
  if (tx || st_frame_fmt_is_codestream(v->frame_fmt)) {
    k->codestream_size = (size_t)v->width * v->height * 3 / 8;
    if (v->interlaced) k->codestream_size /= 2; /* of each field */
  }
  session_video_config(s, &j->base, info->fps, j->enable_rtcp, j->display,
                       j->measure_latency);
  if (tx) {
    k->quality = info->quality;
    s->source_url = info->st22p_url;
  }
  return 0;
}

const struct st_app_session_type st_app_session_st22p = {
    .name = "st22p",
    .media = MTL_SESSION_COMPRESSED,
    .config = session_st22p_config,
    .fill = session_video_fill,
    .take = session_video_take,
};
