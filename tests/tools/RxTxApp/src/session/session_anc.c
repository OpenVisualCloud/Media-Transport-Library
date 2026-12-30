/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* ST 2110-40: one ANC packet in each frame. The JSON groups st40p and ancillary. */

#include "session_app.h"

#define SESSION_ANC_TX_SIZE (255) /* the most of one ANC packet */
#define SESSION_ANC_RX_SIZE (2048)

static void session_anc_fill(struct st_app_session* s, struct mtl_frame* f,
                             uint16_t line) {
  size_t size = SESSION_ANC_TX_SIZE;
  uint8_t* data = f->addr[0];

  if (s->source) {
    if (size > s->source_size - s->anc_offset) size = s->source_size - s->anc_offset;
    mtl_memcpy(data, s->source + s->anc_offset, size);
    s->anc_offset = (s->anc_offset + size) % s->source_size;
  } else {
    for (size_t i = 0; i < size; i++) data[i] = (uint8_t)(s->frames + i);
  }
  f->anc_meta[0] = (struct st40_meta){
      .line_number = line, .did = 0x43, .sdid = 0x02, .udw_size = size};
  f->anc_meta_num = 1;
  f->data_size = size;
}

static void session_st40p_fill(struct st_app_session* s, struct mtl_frame* f) {
  session_anc_fill(s, f, 10 + s->frames % 100);
}

static void session_ancillary_fill(struct st_app_session* s, struct mtl_frame* f) {
  session_anc_fill(s, f, 10);
}

static void session_anc_take(struct st_app_session* s, struct mtl_frame* f) {
  if (f->cause == MTL_CAUSE_PACKET_LOSS) s->lost_frames++;
  /* each frame of the sender has a packet */
  if (f->cause != MTL_CAUSE_UNKNOWN && f->anc_meta_num) return;
  s->invalid_frames++;
  s->failed = true;
}

static void session_st40p_result(const struct st_app_session* s,
                                 const struct mtl_session_status* t, char* text,
                                 size_t size) {
  snprintf(text, size,
           " frames received, seq_discont %u, seq_lost %" PRIu64 ", %u invalid pkt",
           s->lost_frames, t->pkts_unrecovered, s->invalid_frames);
}

static void session_ancillary_result(const struct st_app_session* s,
                                     const struct mtl_session_status* t, char* text,
                                     size_t size) {
  MTL_MAY_UNUSED(t);
  snprintf(text, size, " frame received, %u invalid pkt", s->invalid_frames);
}

static void session_anc_config(struct st_app_session* s, enum st_fps fps,
                               bool interlaced) {
  bool tx = st_app_session_is_tx(s);

  s->cfg.media = MTL_SESSION_ANC;
  s->cfg.anc.fps = fps;
  s->cfg.anc.interlaced = interlaced;
  s->cfg.anc.max_size = tx ? SESSION_ANC_TX_SIZE : SESSION_ANC_RX_SIZE;
  /* the result counts them too */
  if (!tx) s->cfg.flags = MTL_SESSION_FLAG_INCOMPLETE;
  s->fps = fps;
  s->source_any_size = true;
}

static int session_st40p_config(struct st_app_session* s, st_json_context_t* json) {
  bool tx = st_app_session_is_tx(s);
  st_json_st40p_session_t* j =
      tx ? &json->tx_st40p_sessions[s->idx] : &json->rx_st40p_sessions[s->idx];
  const char* url = j->info.st40p_url;
  const struct st_app_refusal list[] = {
      {j->exact_user_pacing, "\"exact_user_pacing\"",
       "a frame leaves at a frame start, not at each ns"},
      {j->enable_rtcp, "\"enable_rtcp\"", "only video sends lost packets again"},
  };
  int ret = st_app_session_refuse(s->name, list, ARRAY_SIZE(list));
  if (ret < 0) return ret;

  s->base = &j->base;
  session_anc_config(s, j->info.fps, j->info.interlaced);
  s->expect_fps = st_frame_rate(s->fps);
  if (!tx) return 0;
  s->media_time = j->user_pacing || j->user_timestamp || s->ctx->tx_ts_epoch;
  s->drop_when_late = j->drop_when_late;
  if (j->user_timestamp && !j->user_pacing) s->cfg.delay_ns = MTL_DELAY_ANY;
  if (!url[0]) return 0;
  struct stat info;
  if (stat(url, &info) == 0 && info.st_size)
    s->source_url = url;
  else
    warn("%s(%s), no data in '%s', use synthetic ANC data instead\n", __func__, s->name,
         url);
  return 0;
}

static int session_ancillary_config(struct st_app_session* s, st_json_context_t* json) {
  bool tx = st_app_session_is_tx(s);
  st_json_ancillary_session_t* j =
      tx ? &json->tx_anc_sessions[s->idx] : &json->rx_anc_sessions[s->idx];
  const st_json_ancillary_info_t* info = &j->info;
  const struct st_app_refusal list[] = {
      {info->fast_metadata, "\"fast_metadata\"", "mtl_session.h has no ST 2110-41"},
      {tx && (info->type == ST40_TYPE_RTP_LEVEL || strstr(info->anc_url, ".pcap")),
       "ancillary of \"type\" rtp or from a pcap file", "MTL makes the packets"},
      {j->user_pacing || j->exact_user_pacing, "\"user_pacing\" of ancillary",
       "use st40p: the old session sets the flag, but no time"},
      {j->enable_rtcp, "\"enable_rtcp\"", "only video sends lost packets again"},
  };
  int ret = st_app_session_refuse(s->name, list, ARRAY_SIZE(list));
  if (ret < 0) return ret;

  s->base = &j->base;
  session_anc_config(s, info->anc_fps, info->interlaced);
  if (tx) s->source_url = info->anc_url;
  return 0;
}

const struct st_app_session_type st_app_session_st40p = {
    .name = "st40p",
    .config = session_st40p_config,
    .fill = session_st40p_fill,
    .take = session_anc_take,
    .result = session_st40p_result,
};

const struct st_app_session_type st_app_session_ancillary = {
    .name = "anc",
    .config = session_ancillary_config,
    .fill = session_ancillary_fill,
    .take = session_anc_take,
    .result = session_ancillary_result,
};
