/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* ST 2110-30: samples from and to a file. */

#include "session_app.h"

static int session_st30p_config(struct st_app_session* s, st_json_context_t* json) {
  bool tx = st_app_session_is_tx(s);
  st_json_st30p_session_t* j =
      tx ? &json->tx_st30p_sessions[s->idx] : &json->rx_st30p_sessions[s->idx];
  const st_json_audio_info_t* info = &j->info;
  struct mtl_session_audio* a = &s->cfg.audio;
  const struct st_app_refusal list[] = {
      {j->enable_rtcp, "\"enable_rtcp\"", "only video sends lost packets again"},
  };
  int ret = st_app_session_refuse(s->name, list, ARRAY_SIZE(list));
  if (ret < 0) return ret;

  s->base = &j->base;
  if (info->audio_format == ST30_FMT_PCM8) a->fmt = MTL_AUDIO_PCM8;
  if (info->audio_format == ST30_FMT_PCM16) a->fmt = MTL_AUDIO_PCM16;
  if (info->audio_format == ST30_FMT_PCM24) a->fmt = MTL_AUDIO_PCM24;
  if (info->audio_format == ST31_FMT_AM824) a->fmt = MTL_AUDIO_AM824;
  a->channels = info->audio_channel;
  a->sample_rate = st30_get_sample_rate(info->audio_sampling);
  a->packet_samples = st30_get_sample_num(info->audio_ptime, info->audio_sampling);
  s->media_time = j->user_pacing;
  s->drop_when_late = j->drop_when_late;
  if (tx)
    s->source_url = info->audio_url;
  else
    s->file_url = info->audio_url;
  return 0;
}

const struct st_app_session_type st_app_session_st30p = {
    .name = "st30p",
    .media = MTL_SESSION_AUDIO,
    .config = session_st30p_config,
    .fill = st_app_session_read_file,
    .take = st_app_session_write_file,
};
